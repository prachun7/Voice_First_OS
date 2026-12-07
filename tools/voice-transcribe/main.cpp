// voice-transcribe: Milestone 1 executable. Streams WAV files through the same
// capture path the daemon uses (WAV backend -> FrameAssembler -> SPSC ring ->
// streaming ASR) and prints partial and final transcripts. With --trans it
// computes WER/CER against a Kaldi-style transcript file ("utt-id TEXT...").
//
//   voice-transcribe --config config --wav a.wav [--wav b.wav] [--trans trans.txt]
//                    [--engine sherpa-streaming] [--fp32] [--threads N]
//                    [--realtime] [--json] [--partials]
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <thread>

#include "voiceos/asr.hpp"
#include "voiceos/audio.hpp"
#include "voiceos/common.hpp"
#include "voiceos/config.hpp"

using namespace voiceos;
namespace fs = std::filesystem;

static void usage() {
  std::fprintf(stderr,
               "usage: voice-transcribe --config DIR --wav FILE [--wav FILE...] [--trans FILE]\n"
               "       [--engine NAME] [--fp32] [--threads N] [--realtime] [--partials] [--json]\n");
}

int main(int argc, char** argv) {
  std::string cfgdir = "config", trans, engine;
  std::vector<std::string> wavs;
  bool fp32 = false, realtime = false, partials = false, json_out = false;
  int threads = -1;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&]() -> std::string {
      if (i + 1 >= argc) { usage(); std::exit(2); }
      return argv[++i];
    };
    if (a == "--config") cfgdir = next();
    else if (a == "--wav") wavs.push_back(next());
    else if (a == "--trans") trans = next();
    else if (a == "--engine") engine = next();
    else if (a == "--threads") threads = std::stoi(next());
    else if (a == "--fp32") fp32 = true;
    else if (a == "--realtime") realtime = true;
    else if (a == "--partials") partials = true;
    else if (a == "--json") json_out = true;
    else { usage(); return 2; }
  }
  if (wavs.empty()) { usage(); return 2; }

  VoiceOSConfig cfg;
  try {
    cfg = load_config(cfgdir);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "config error: %s\n", e.what());
    return 1;
  }
  set_log_level(cfg.log_level);
  if (fp32) cfg.asr.int8 = false;
  if (threads > 0) cfg.asr.num_threads = threads;
  if (engine.empty()) engine = cfg.asr.engine;

  std::map<std::string, std::string> refs;
  if (!trans.empty()) {
    std::ifstream in(trans);
    for (std::string line; std::getline(in, line);) {
      auto sp = line.find(' ');
      if (sp == std::string::npos) continue;
      refs[fs::path(line.substr(0, sp)).stem().string()] = line.substr(sp + 1);
    }
  }

  const int64_t t_load0 = mono_ns();
  auto asr = make_recognizer(engine, cfg.asr, cfg.config_dir + "/keywords/fallback-commands.txt");
  if (!asr || !asr->init()) {
    std::fprintf(stderr, "ASR init failed: %s\n", asr ? asr->error().c_str() : "unknown engine");
    return 1;
  }
  const double load_ms = ns_to_ms(mono_ns() - t_load0);
  if (!json_out)
    std::printf("engine=%s sherpa=%s model=%s int8=%d threads=%d load_ms=%.1f\n", asr->name().c_str(),
                sherpa_version().c_str(), cfg.asr.model_dir.c_str(), cfg.asr.int8, cfg.asr.num_threads, load_ms);

  ErrorCounts total_w{}, total_c{};
  double total_audio_s = 0, total_compute_s = 0;
  int exit_code = 0;

  for (const auto& path : wavs) {
    AudioConfig ac = cfg.audio;
    ac.backend = "wav";
    ac.wav_realtime = realtime;
    FrameRing ring(static_cast<size_t>(ac.ring_frames));
    auto src = make_wav_source(ac, path, ring);
    if (!src->start()) { exit_code = 1; continue; }

    std::string text;
    int64_t compute_ns = 0;
    uint64_t frames = 0;
    double first_partial_ms = -1;
    const int64_t t_start = mono_ns();
    AsrResult last;
    bool eos = false;
    while (!eos) {
      AudioFrame f;
      if (!ring.try_pop(f)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        continue;
      }
      ++frames;
      const int64_t c0 = mono_ns();
      if (f.flags & kFlagEndOfStream) {
        last = asr->finalize();
        compute_ns += mono_ns() - c0;
        asr->reset();  // next file starts on a fresh, warmed-up stream (not timed)
        if (!last.text.empty()) text += (text.empty() ? "" : " ") + last.text;
        eos = true;
        break;
      }
      asr->accept(f.s.data(), f.n);
      asr->decode();
      if (asr->endpoint()) {
        AsrResult r = asr->take_endpoint();
        if (!r.text.empty()) {
          text += (text.empty() ? "" : " ") + r.text;
          if (!json_out) std::printf("  [endpoint] %s\n", r.text.c_str());
        }
      } else if (partials) {
        AsrResult p = asr->partial();
        if (!p.text.empty()) {
          if (first_partial_ms < 0) first_partial_ms = ns_to_ms(mono_ns() - t_start);
          std::printf("  [partial] %s\n", p.text.c_str());
        }
      }
      compute_ns += mono_ns() - c0;
    }
    src->stop();
    const double audio_s = static_cast<double>(frames - 1) * cfg.audio.frame_ms / 1000.0;
    const double compute_s = static_cast<double>(compute_ns) / 1e9;
    total_audio_s += audio_s;
    total_compute_s += compute_s;
    const std::string id = fs::path(path).stem().string();
    nlohmann::json j = {{"file", path}, {"engine", asr->name()}, {"text", text},
                        {"audio_s", audio_s}, {"compute_s", compute_s},
                        {"rtf", audio_s > 0 ? compute_s / audio_s : 0.0},
                        {"frames_dropped", src->stats().frames_dropped.load()},
                        {"hw_rate", src->stats().hw_rate.load()},
                        {"confidence", last.confidence}};
    if (refs.count(id)) {
      auto we = word_errors(refs[id], text);
      auto ce = char_errors(refs[id], text);
      total_w.sub += we.sub; total_w.del += we.del; total_w.ins += we.ins; total_w.ref_words += we.ref_words;
      total_c.sub += ce.sub; total_c.del += ce.del; total_c.ins += ce.ins; total_c.ref_words += ce.ref_words;
      j["reference"] = normalize_transcript(refs[id]);
      j["wer"] = wer(we);
      j["cer"] = wer(ce);
      j["S"] = we.sub; j["D"] = we.del; j["I"] = we.ins; j["N"] = we.ref_words;
    }
    if (json_out) std::printf("%s\n", j.dump().c_str());
    else {
      std::printf("%s: %s\n", path.c_str(), text.c_str());
      std::printf("  audio=%.2fs compute=%.3fs RTF=%.3f dropped=%llu hw_rate=%d", audio_s, compute_s,
                  j["rtf"].get<double>(), static_cast<unsigned long long>(src->stats().frames_dropped.load()),
                  src->stats().hw_rate.load());
      if (j.contains("wer")) std::printf(" WER=%.3f CER=%.3f", j["wer"].get<double>(), j["cer"].get<double>());
      std::printf("\n");
    }
  }
  if (total_w.ref_words > 0) {
    nlohmann::json s = {{"summary", true}, {"files", wavs.size()}, {"wer", wer(total_w)}, {"cer", wer(total_c)},
                        {"audio_s", total_audio_s}, {"compute_s", total_compute_s},
                        {"rtf", total_compute_s / total_audio_s}, {"load_ms", load_ms}};
    std::printf("%s\n", json_out ? s.dump().c_str() : ("SUMMARY " + s.dump()).c_str());
  }
  asr->shutdown();
  return exit_code;
}
