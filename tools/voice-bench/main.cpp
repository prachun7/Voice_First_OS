// voice-bench: reproducible measurements. Every number it prints comes from
// running the real components on the given inputs; nothing is estimated.
//
//   voice-bench speaker --config C --list TSV [--synthetic-manifest M.jsonl --synthetic-dir D]
//   voice-bench intent  --config C --manifest M.jsonl --dir D [--split test] [--limit N] [--threads N] [--fp32]
//   voice-bench asr     --config C --manifest M.jsonl --dir D [--threads N] [--fp32] [--limit N]
//   voice-bench micro   --config C [--iterations N] [--dispatcher SOCKET]
//   voice-bench false-activation --config C --wav F [--wav F ...]
//
// Output: one JSON document on stdout (plots: benchmarks/plot_results.py).
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <sys/resource.h>

#include "voiceos/asr.hpp"
#include "voiceos/audio.hpp"
#include "voiceos/common.hpp"
#include "voiceos/config.hpp"
#include "voiceos/intent.hpp"
#include "voiceos/ipc.hpp"
#include "voiceos/policy.hpp"
#include "voiceos/ring_buffer.hpp"
#include "voiceos/speaker.hpp"

using namespace voiceos;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

json percentiles(std::vector<double> v) {
  if (v.empty()) return json::object();
  std::sort(v.begin(), v.end());
  auto q = [&](double p) { return v[std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size() - 1) + 0.5))]; };
  double sum = 0;
  for (double x : v) sum += x;
  return {{"n", v.size()}, {"mean", sum / static_cast<double>(v.size())}, {"p50", q(0.5)}, {"p95", q(0.95)},
          {"p99", q(0.99)}, {"max", v.back()}, {"min", v.front()}};
}

std::string expand_vars(std::string s) {
  for (size_t p; (p = s.find("${")) != std::string::npos;) {
    size_t e = s.find('}', p);
    const char* v = std::getenv(s.substr(p + 2, e - p - 2).c_str());
    s.replace(p, e - p + 1, v ? v : "");
  }
  return s;
}

std::string transcribe(SpeechRecognizer& asr, const std::vector<float>& x, double* compute_ms) {
  const int64_t t0 = mono_ns();
  asr.reset();
  std::string text;
  for (size_t i = 0; i < x.size(); i += 320) {
    asr.accept(x.data() + i, std::min<size_t>(320, x.size() - i));
    asr.decode();
    if (asr.endpoint()) {
      auto r = asr.take_endpoint();
      if (!r.text.empty()) text += (text.empty() ? "" : " ") + r.text;
    }
  }
  auto r = asr.finalize();
  if (!r.text.empty()) text += (text.empty() ? "" : " ") + r.text;
  if (compute_ms) *compute_ms = ns_to_ms(mono_ns() - t0);
  return text;
}

// ---------------------------------------------------------------- speaker
struct Trial { float score; bool target; };

json det(const std::vector<Trial>& trials) {
  // Sweeps thresholds over the observed scores; returns EER and operating points.
  std::vector<float> th;
  for (auto& t : trials) th.push_back(t.score);
  std::sort(th.begin(), th.end());
  size_t nt = 0, nn = 0;
  for (auto& t : trials) (t.target ? nt : nn)++;
  if (!nt || !nn) return {{"error", "need both target and non-target trials"}, {"targets", nt}, {"nontargets", nn}};
  double best_gap = 2, eer = 1, eer_th = 0;
  double th_far1 = 1.0, frr_at_far1 = 1;
  json curve = json::array();
  for (float t : th) {
    size_t fa = 0, fr = 0;
    for (auto& x : trials) {
      if (x.target && x.score < t) ++fr;
      if (!x.target && x.score >= t) ++fa;
    }
    const double far = static_cast<double>(fa) / static_cast<double>(nn), frr = static_cast<double>(fr) / static_cast<double>(nt);
    curve.push_back({{"threshold", t}, {"far", far}, {"frr", frr}});
    if (std::abs(far - frr) < best_gap) { best_gap = std::abs(far - frr); eer = (far + frr) / 2; eer_th = t; }
    if (far <= 0.01 && t < th_far1) { th_far1 = t; frr_at_far1 = frr; }
  }
  return {{"targets", nt}, {"nontargets", nn}, {"eer", eer}, {"eer_threshold", eer_th},
          {"threshold_far_le_1pct", th_far1}, {"frr_at_far_le_1pct", frr_at_far1}, {"curve", curve}};
}

json apply_threshold(const std::vector<Trial>& trials, float t) {
  size_t fa = 0, fr = 0, nt = 0, nn = 0;
  for (auto& x : trials) {
    if (x.target) { ++nt; if (x.score < t) ++fr; }
    else { ++nn; if (x.score >= t) ++fa; }
  }
  return {{"threshold", t}, {"targets", nt}, {"nontargets", nn},
          {"far", nn ? static_cast<double>(fa) / static_cast<double>(nn) : -1.0},
          {"frr", nt ? static_cast<double>(fr) / static_cast<double>(nt) : -1.0},
          {"false_accepts", fa}, {"false_rejects", fr}};
}

int cmd_speaker(const VoiceOSConfig& cfg, const std::string& list, const std::string& syn_manifest,
                const std::string& syn_dir) {
  SpeakerEmbedder emb(cfg.speaker);
  if (!emb.init()) { std::fprintf(stderr, "%s\n", emb.error().c_str()); return 1; }
  struct Item { std::string spk, split; Embedding e; };
  std::vector<Item> items;
  std::ifstream in(list);
  std::vector<double> embed_ms;
  for (std::string line; std::getline(in, line);) {
    if (line.empty() || line[0] == '#') continue;
    std::stringstream ss(line);
    std::string spk, wav, split;
    std::getline(ss, spk, '\t');
    std::getline(ss, wav, '\t');
    std::getline(ss, split, '\t');
    auto x = read_wav_16k_mono(expand_vars(wav));
    const int64_t t0 = mono_ns();
    auto e = emb.embed(x.data(), x.size());
    embed_ms.push_back(ns_to_ms(mono_ns() - t0));
    if (e) items.push_back({spk, split, *e});
  }
  auto trials_for = [&](const std::string& split) {
    std::vector<Trial> t;
    for (size_t i = 0; i < items.size(); ++i)
      for (size_t j = i + 1; j < items.size(); ++j)
        if (items[i].split == split && items[j].split == split)
          t.push_back({cosine_similarity(items[i].e, items[j].e), items[i].spk == items[j].spk});
    return t;
  };
  auto dev = trials_for("dev"), ev = trials_for("eval");
  json r = {{"model", cfg.speaker.model}, {"embedding_dim", emb.dim()}, {"utterances", items.size()},
            {"embed_ms", percentiles(embed_ms)}};
  std::set<std::string> dspk, espk;
  for (auto& it : items) (it.split == "dev" ? dspk : espk).insert(it.spk);
  r["dev_speakers"] = dspk;
  r["eval_speakers"] = espk;
  json d = det(dev);
  r["dev"] = d;
  if (d.contains("eer_threshold")) {
    r["eval_at_dev_eer_threshold"] = apply_threshold(ev, d["eer_threshold"].get<float>());
    r["eval_at_dev_far1_threshold"] = apply_threshold(ev, d["threshold_far_le_1pct"].get<float>());
  }
  r["eval_trials"] = json::array();
  for (auto& t : ev) r["eval_trials"].push_back({{"score", t.score}, {"target", t.target}});
  if (!syn_manifest.empty()) {
    // Synthetic population: reported separately, never mixed with human results.
    std::map<std::string, std::vector<Embedding>> by;
    std::ifstream m(syn_manifest);
    int n = 0;
    for (std::string line; std::getline(m, line);) {
      auto j = json::parse(line);
      if (j["condition"] != "clean" || j["speed"].get<double>() != 0.9) continue;
      if (++n % 3) continue;  // subsample for runtime
      auto x = read_wav_16k_mono(syn_dir + "/" + j["wav"].get<std::string>());
      if (auto e = emb.embed(x.data(), x.size())) by[j["speaker"]].push_back(*e);
    }
    std::vector<Trial> st;
    std::vector<std::pair<std::string, Embedding*>> flat;
    for (auto& [s, v] : by) for (auto& e : v) flat.push_back({s, &e});
    for (size_t i = 0; i < flat.size(); ++i)
      for (size_t j = i + 1; j < flat.size(); ++j)
        st.push_back({cosine_similarity(*flat[i].second, *flat[j].second), flat[i].first == flat[j].first});
    json sd = det(st);
    sd.erase("curve");
    r["synthetic_piper"] = sd;
    // Spoofing-style check: synthetic utterances scored against human dev speakers.
    if (d.contains("eer_threshold")) {
      std::vector<Trial> cross;
      for (auto& it : items) if (it.split == "dev") for (auto& f : flat) cross.push_back({cosine_similarity(it.e, *f.second), false});
      r["synthetic_vs_human_at_dev_eer_threshold"] = apply_threshold(cross, d["eer_threshold"].get<float>());
    }
  }
  std::printf("%s\n", r.dump(2).c_str());
  return 0;
}

// ---------------------------------------------------------------- intent / asr
int cmd_intent(VoiceOSConfig cfg, const std::string& manifest, const std::string& dir, const std::string& split,
               int limit, bool asr_only) {
  auto asr = make_recognizer(cfg.asr.engine, cfg.asr, cfg.config_dir + "/keywords/fallback-commands.txt");
  const int64_t l0 = mono_ns();
  if (!asr || !asr->init()) { std::fprintf(stderr, "ASR init failed\n"); return 1; }
  const double load_ms = ns_to_ms(mono_ns() - l0);
  auto reg = IntentRegistry::load(cfg.commands_path, cfg.policy.launch_allowlist);
  struct Agg { size_t n = 0, cmd_ok = 0, intent_ok = 0, args_ok = 0, false_cmd = 0; ErrorCounts w, c; double audio_s = 0, compute_s = 0; };
  std::map<std::string, Agg> by_cond;
  std::vector<double> parse_us;
  std::ifstream in(manifest);
  json errors = json::array();
  int count = 0;
  bool cold = true;
  double first_utt_ms = 0;
  for (std::string line; std::getline(in, line);) {
    auto j = json::parse(line);
    if (!split.empty() && j.value("split", "") != split) continue;
    if (limit > 0 && count >= limit) break;
    ++count;
    auto x = read_wav_16k_mono(dir + "/" + j["wav"].get<std::string>());
    double ms = 0;
    std::string hyp = transcribe(*asr, x, &ms);
    if (cold) { first_utt_ms = ms; cold = false; }
    const std::string ref = j["text"];
    Agg& a = by_cond[j.value("condition", "clean")];
    ++a.n;
    a.audio_s += static_cast<double>(x.size()) / 16000.0;
    a.compute_s += ms / 1000.0;
    auto we = word_errors(ref, hyp), ce = char_errors(ref, hyp);
    a.w.sub += we.sub; a.w.del += we.del; a.w.ins += we.ins; a.w.ref_words += we.ref_words;
    a.c.sub += ce.sub; a.c.del += ce.del; a.c.ins += ce.ins; a.c.ref_words += ce.ref_words;
    if (normalize_transcript(ref) == normalize_transcript(hyp)) ++a.cmd_ok;
    if (asr_only) continue;
    ParseResult gold = reg.parse(ref);
    const int64_t p0 = mono_ns();
    ParseResult got = reg.parse(hyp);
    parse_us.push_back(ns_to_us(mono_ns() - p0));
    const bool gi = gold.status == ParseStatus::Ok, hi = got.status == ParseStatus::Ok;
    if (gi && hi && gold.command->intent == got.command->intent) {
      ++a.intent_ok;
      if (gold.command->arguments == got.command->arguments) ++a.args_ok;
    } else if (hi && (!gi || gold.command->intent != got.command->intent)) {
      ++a.false_cmd;  // a different, valid command would have been executed
    }
    if (!(gi && hi && gold.command->intent == got.command->intent && gold.command->arguments == got.command->arguments) &&
        errors.size() < 40)
      errors.push_back({{"id", j["id"]}, {"ref", ref}, {"hyp", hyp}, {"parse", to_string(got.status)},
                        {"intent", hi ? got.command->intent : ""}});
  }
  json r = {{"engine", asr->name()}, {"model", cfg.asr.model_dir}, {"int8", cfg.asr.int8},
            {"threads", cfg.asr.num_threads}, {"load_ms", load_ms}, {"first_utterance_ms_cold", first_utt_ms},
            {"utterances", count}, {"split", split}};
  for (auto& [cond, a] : by_cond) {
    json c = {{"n", a.n}, {"wer", wer(a.w)}, {"cer", wer(a.c)}, {"exact_transcript_rate", static_cast<double>(a.cmd_ok) / static_cast<double>(a.n)},
              {"rtf", a.compute_s / a.audio_s}, {"S", a.w.sub}, {"D", a.w.del}, {"I", a.w.ins}, {"N", a.w.ref_words}};
    if (!asr_only) {
      c["intent_accuracy"] = static_cast<double>(a.intent_ok) / static_cast<double>(a.n);
      c["argument_accuracy"] = static_cast<double>(a.args_ok) / static_cast<double>(a.n);
      c["wrong_command_rate"] = static_cast<double>(a.false_cmd) / static_cast<double>(a.n);
    }
    r["conditions"][cond] = c;
  }
  if (!asr_only) {
    r["parse_us"] = percentiles(parse_us);
    r["errors_sample"] = errors;
  }
  std::printf("%s\n", r.dump(2).c_str());
  return 0;
}

int cmd_false_activation(const VoiceOSConfig& cfg, const std::vector<std::string>& wavs) {
  auto asr = make_recognizer(cfg.asr.engine, cfg.asr, "");
  if (!asr || !asr->init()) return 1;
  auto reg = IntentRegistry::load(cfg.commands_path, cfg.policy.launch_allowlist);
  auto wake = make_wakeword(cfg.wake, 1);
  bool wake_ok = wake->init();
  size_t utts = 0, cmds = 0, wakes = 0;
  double total_s = 0;
  json hits = json::array();
  for (auto& w : wavs) {
    auto x = read_wav_16k_mono(w);
    total_s += static_cast<double>(x.size()) / 16000.0;
    // Continuous-mode exposure: every endpointed segment is a command candidate.
    asr->reset();
    std::vector<std::string> segs;
    for (size_t i = 0; i < x.size(); i += 320) {
      asr->accept(x.data() + i, std::min<size_t>(320, x.size() - i));
      asr->decode();
      if (asr->endpoint()) { auto r = asr->take_endpoint(); if (!r.text.empty()) segs.push_back(r.text); }
      if (wake_ok && !wake->accept(x.data() + i, std::min<size_t>(320, x.size() - i)).empty()) ++wakes;
    }
    auto r = asr->finalize();
    if (!r.text.empty()) segs.push_back(r.text);
    for (auto& s : segs) {
      ++utts;
      auto p = reg.parse(s);
      if (p.status == ParseStatus::Ok) { ++cmds; hits.push_back({{"file", w}, {"text", s}, {"intent", p.command->intent}}); }
    }
    if (wake_ok) wake->reset();
  }
  std::printf("%s\n", json{{"audio_s", total_s}, {"segments", utts}, {"segments_parsed_as_commands", cmds},
                           {"false_command_rate_per_segment", utts ? static_cast<double>(cmds) / static_cast<double>(utts) : 0.0},
                           {"wake_detections", wakes}, {"wake_engine_ok", wake_ok},
                           {"false_wakes_per_hour", total_s > 0 ? wakes * 3600.0 / total_s : 0.0}, {"hits", hits}}.dump(2).c_str());
  return 0;
}

// ---------------------------------------------------------------- micro
int cmd_micro(const VoiceOSConfig& cfg, int iters, const std::string& sock) {
  json r;
  auto reg = IntentRegistry::load(cfg.commands_path, cfg.policy.launch_allowlist);
  const std::vector<std::string> phrases = {"show memory usage", "create a directory called projects",
                                            "rename the file notes to ideas", "this is not a command at all"};
  std::vector<double> parse;
  for (int i = 0; i < iters; ++i) {
    const auto& p = phrases[static_cast<size_t>(i) % phrases.size()];
    const int64_t t0 = mono_ns();
    auto res = reg.parse(p);
    parse.push_back(ns_to_us(mono_ns() - t0));
    if (res.status == ParseStatus::Ok && res.command->request_id.empty()) std::abort();
  }
  r["intent_parse_us"] = percentiles(parse);
  PolicyEngine pol(cfg.policy);
  PolicyConfig pc = cfg.policy;
  pc.rate_limit_per_minute = 1 << 30;
  PolicyEngine pol2(pc);
  auto cmd = *reg.parse("create a directory called projects").command;
  SessionContext sc{true, true, true, true, cmd.session_generation, false};
  std::vector<double> pt;
  for (int i = 0; i < iters; ++i) {
    const int64_t t0 = mono_ns();
    auto d = pol2.evaluate(cmd, sc, t0);
    pt.push_back(ns_to_us(mono_ns() - t0));
    (void)d;
  }
  r["policy_us"] = percentiles(pt);
  // SPSC ring: push+pop of one 20 ms frame.
  FrameRing ring(512);
  AudioFrame f{};
  std::vector<double> rt;
  for (int i = 0; i < iters; ++i) {
    const int64_t t0 = mono_ns();
    ring.try_push(f);
    AudioFrame g;
    ring.try_pop(g);
    rt.push_back(static_cast<double>(mono_ns() - t0));
  }
  r["ring_push_pop_ns"] = percentiles(rt);
  // Resampler 48 kHz -> 16 kHz, 20 ms chunks.
  Resampler rs(48000, 16000);
  std::vector<float> in(960, 0.1f), out(400);
  std::vector<double> rr;
  for (int i = 0; i < iters; ++i) {
    const int64_t t0 = mono_ns();
    rs.process(in.data(), in.size(), out.data(), out.size());
    rr.push_back(ns_to_us(mono_ns() - t0));
  }
  r["resample_48k_20ms_us"] = percentiles(rr);
  if (!sock.empty()) {
    int fd = UnixSeqpacket::connect_to(sock, 1000);
    if (fd >= 0) {
      std::vector<double> ipc, disp, op;
      json resp;
      for (int i = 0; i < iters; ++i) {
        const int64_t t0 = mono_ns();
        UnixSeqpacket::send_json(fd, {{"protocol_version", 1}, {"type", "ping"}}, 1000);
        UnixSeqpacket::recv_json(fd, resp, 1000);
        ipc.push_back(ns_to_us(mono_ns() - t0));
      }
      for (int i = 0; i < std::min(iters, 2000); ++i) {
        Command c = *reg.parse("show system information").command;
        c.source = "text";
        const int64_t t0 = mono_ns();
        UnixSeqpacket::send_json(fd, {{"protocol_version", 1}, {"type", "command"}, {"command", c.to_json()}}, 1000);
        UnixSeqpacket::recv_json(fd, resp, 2000);
        const int64_t t1 = mono_ns();
        disp.push_back(ns_to_us(t1 - t0));
        if (resp.contains("t_recv_ns")) op.push_back(ns_to_us(resp["t_recv_ns"].get<int64_t>() - t0));
      }
      ::close(fd);
      r["ipc_ping_roundtrip_us"] = percentiles(ipc);
      r["dispatch_uname_roundtrip_us"] = percentiles(disp);
      r["client_send_to_dispatcher_recv_us"] = percentiles(op);
    } else {
      r["ipc_error"] = "cannot connect to " + sock;
    }
  }
  r["iterations"] = iters;
  std::printf("%s\n", r.dump(2).c_str());
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: voice-bench speaker|intent|asr|micro|false-activation ...\n");
    return 2;
  }
  const std::string mode = argv[1];
  std::string cfgdir = "config", list, manifest, dir, split, sock, syn_m, syn_d;
  std::vector<std::string> wavs;
  int limit = 0, iters = 10000, threads = 0;
  bool fp32 = false;
  for (int i = 2; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&] { if (i + 1 >= argc) std::exit(2); return std::string(argv[++i]); };
    if (a == "--config") cfgdir = next();
    else if (a == "--list") list = next();
    else if (a == "--manifest") manifest = next();
    else if (a == "--dir") dir = next();
    else if (a == "--split") split = next();
    else if (a == "--limit") limit = std::stoi(next());
    else if (a == "--iterations") iters = std::stoi(next());
    else if (a == "--dispatcher") sock = next();
    else if (a == "--threads") threads = std::stoi(next());
    else if (a == "--fp32") fp32 = true;
    else if (a == "--wav") wavs.push_back(next());
    else if (a == "--synthetic-manifest") syn_m = next();
    else if (a == "--synthetic-dir") syn_d = next();
    else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
  }
  try {
    VoiceOSConfig cfg = load_config(cfgdir);
    set_log_level("warning");
    if (threads > 0) cfg.asr.num_threads = threads;
    if (fp32) cfg.asr.int8 = false;
    if (mode == "speaker") return cmd_speaker(cfg, list, syn_m, syn_d);
    if (mode == "intent") return cmd_intent(cfg, manifest, dir, split, limit, false);
    if (mode == "asr") return cmd_intent(cfg, manifest, dir, split, limit, true);
    if (mode == "micro") return cmd_micro(cfg, iters, sock);
    if (mode == "false-activation") return cmd_false_activation(cfg, wavs);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "voice-bench: %s\n", e.what());
    return 1;
  }
  return 2;
}
