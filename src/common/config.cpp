#include "voiceos/config.hpp"

#include <cstdlib>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <toml++/toml.hpp>

namespace voiceos {
namespace fs = std::filesystem;

std::string expand_home(const std::string& p) {
  if (p.rfind("~/", 0) == 0) {
    const char* h = std::getenv("HOME");
    if (!h) throw std::runtime_error("HOME not set");
    return std::string(h) + p.substr(1);
  }
  return p;
}

namespace {

// Reads keys from one TOML table and remembers which ones were consumed so
// that unknown keys can be reported.
class Section {
 public:
  Section(const toml::table* t, std::string where) : t_(t), where_(std::move(where)) {}
  template <class T>
  void get(const char* key, T& out) {
    seen_.insert(key);
    if (!t_) return;
    const toml::node* n = t_->get(key);
    if (!n) return;
    if constexpr (std::is_same_v<T, bool>) {
      auto v = n->value<bool>();
      if (!v) fail(key, "expected boolean");
      out = *v;
    } else if constexpr (std::is_integral_v<T>) {
      auto v = n->value<int64_t>();
      if (!v) fail(key, "expected integer");
      out = static_cast<T>(*v);
    } else if constexpr (std::is_floating_point_v<T>) {
      auto v = n->value<double>();
      if (!v) fail(key, "expected number");
      out = static_cast<T>(*v);
    } else if constexpr (std::is_same_v<T, std::string>) {
      auto v = n->value<std::string>();
      if (!v) fail(key, "expected string");
      out = *v;
    } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
      const auto* a = n->as_array();
      if (!a) fail(key, "expected array of strings");
      out.clear();
      for (auto& e : *a) {
        auto v = e.value<std::string>();
        if (!v) fail(key, "expected array of strings");
        out.push_back(*v);
      }
    } else if constexpr (std::is_same_v<T, std::vector<int>>) {
      const auto* a = n->as_array();
      if (!a) fail(key, "expected array of integers");
      out.clear();
      for (auto& e : *a) {
        auto v = e.value<int64_t>();
        if (!v) fail(key, "expected array of integers");
        out.push_back(static_cast<int>(*v));
      }
    }
  }
  void finish() const {
    if (!t_) return;
    for (auto&& [k, v] : *t_) {
      (void)v;
      if (!seen_.count(std::string(k.str())))
        throw std::runtime_error(where_ + ": unknown key '" + std::string(k.str()) + "'");
    }
  }

 private:
  [[noreturn]] void fail(const char* key, const char* what) const {
    throw std::runtime_error(where_ + "." + key + ": " + what);
  }
  const toml::table* t_;
  std::string where_;
  std::set<std::string> seen_;
};

toml::table parse_file(const fs::path& p, bool required) {
  if (!fs::exists(p)) {
    if (required) throw std::runtime_error("missing configuration file " + p.string());
    return {};
  }
  try {
    return toml::parse_file(p.string());
  } catch (const toml::parse_error& e) {
    throw std::runtime_error(p.string() + ": " + std::string(e.description()));
  }
}

void check_tables(const toml::table& t, const std::set<std::string>& allowed, const std::string& f) {
  for (auto&& [k, v] : t) {
    (void)v;
    if (!allowed.count(std::string(k.str())))
      throw std::runtime_error(f + ": unknown table '" + std::string(k.str()) + "'");
  }
}

std::string resolve(const std::string& root, const std::string& p) {
  if (p.empty()) return p;
  std::string e = expand_home(p);
  if (fs::path(e).is_absolute()) return e;
  return (fs::path(root) / e).string();
}

}  // namespace

VoiceOSConfig load_config(const std::string& dir) {
  VoiceOSConfig c;
  c.config_dir = dir;
  fs::path d(dir);

  auto main = parse_file(d / "voiceos.toml", true);
  check_tables(main, {"general", "paths", "asr", "wake", "speaker", "bootstrap", "logging", "tts", "telemetry"},
               "voiceos.toml");
  {
    Section s(main["general"].as_table(), "voiceos.toml[general]");
    s.get("language", c.language);
    s.get("dev_mode", c.dev_mode);
    s.finish();
  }
  std::string model_root = (d / ".." / "models").lexically_normal().string();
  {
    Section s(main["paths"].as_table(), "voiceos.toml[paths]");
    s.get("model_root", model_root);
    s.get("commands", c.commands_path);
    s.finish();
  }
  if (const char* env = std::getenv("VOICEOS_MODEL_ROOT"); env && *env) model_root = env;
  c.model_root = resolve(dir, model_root);
  c.commands_path = c.commands_path.empty() ? (d / "commands.json").string() : resolve(dir, c.commands_path);
  {
    Section s(main["logging"].as_table(), "voiceos.toml[logging]");
    s.get("level", c.log_level);
    s.finish();
  }
  {
    Section s(main["tts"].as_table(), "voiceos.toml[tts]");
    s.get("enabled", c.tts);
    s.get("voice", c.tts_voice);
    s.get("rate", c.tts_rate);
    s.finish();
  }
  {
    auto& a = c.asr;
    Section s(main["asr"].as_table(), "voiceos.toml[asr]");
    s.get("engine", a.engine);
    s.get("model_dir", a.model_dir);
    s.get("int8", a.int8);
    s.get("num_threads", a.num_threads);
    s.get("provider", a.provider);
    s.get("rule1_min_trailing_silence", a.rule1_min_trailing_silence);
    s.get("rule2_min_trailing_silence", a.rule2_min_trailing_silence);
    s.get("rule3_min_utterance_length", a.rule3_min_utterance_length);
    s.get("max_utterance_s", a.max_utterance_s);
    s.get("min_confidence", a.min_confidence);
    s.get("decoding", a.decoding);
    s.get("max_active_paths", a.max_active_paths);
    s.get("hotwords_file", a.hotwords_file);
    s.get("hotwords_score", a.hotwords_score);
    s.get("energy_endpoint_ms", a.energy_endpoint_ms);
    s.get("fallback_engine", a.fallback_engine);
    s.get("fallback_model_dir", a.fallback_model_dir);
    s.finish();
    a.model_dir = resolve(c.model_root, a.model_dir);
    a.fallback_model_dir = resolve(c.model_root, a.fallback_model_dir);
    a.hotwords_file = resolve(dir, a.hotwords_file);
    if (a.decoding != "greedy_search" && a.decoding != "modified_beam_search")
      throw std::runtime_error("asr.decoding must be greedy_search or modified_beam_search");
    if (!a.hotwords_file.empty() && a.decoding != "modified_beam_search")
      throw std::runtime_error("asr.hotwords_file requires asr.decoding = modified_beam_search");
  }
  {
    auto& w = c.wake;
    Section s(main["wake"].as_table(), "voiceos.toml[wake]");
    s.get("enabled", w.enabled);
    s.get("mode", w.mode);
    s.get("phrase", w.phrase);
    s.get("model_dir", w.model_dir);
    s.get("keywords_file", w.keywords_file);
    s.get("threshold", w.threshold);
    s.get("score", w.score);
    s.get("command_window_ms", w.command_window_ms);
    s.finish();
    w.model_dir = resolve(c.model_root, w.model_dir);
    w.keywords_file = resolve(dir, w.keywords_file);
    if (w.mode != "wakeword" && w.mode != "push_to_talk" && w.mode != "continuous" && w.mode != "disabled")
      throw std::runtime_error("wake.mode must be wakeword, push_to_talk, continuous or disabled");
  }
  {
    auto& t = c.telemetry;
    Section s(main["telemetry"].as_table(), "voiceos.toml[telemetry]");
    s.get("latency_csv", t.latency_csv);
    s.get("record_audio", t.record_audio);
    s.get("log_transcripts", t.log_transcripts);
    s.get("max_csv_bytes", t.max_csv_bytes);
    s.finish();
  }
  {
    auto& sp = c.speaker;
    Section s(main["speaker"].as_table(), "voiceos.toml[speaker]");
    s.get("model", sp.model);
    s.get("num_threads", sp.num_threads);
    s.get("enrollment_utterances", sp.enrollment_utterances);
    s.get("threshold", sp.threshold);
    s.get("require_for_level1", sp.require_for_level1);
    s.get("profile_dir", sp.profile_dir);
    s.finish();
    sp.model = resolve(c.model_root, sp.model);
    sp.profile_dir = expand_home(sp.profile_dir);
    if (sp.enrollment_utterances < 3 || sp.enrollment_utterances > 20)
      throw std::runtime_error("speaker.enrollment_utterances must be in [3,20]");
  }
  {
    auto& b = c.bootstrap;
    Section s(main["bootstrap"].as_table(), "voiceos.toml[bootstrap]");
    s.get("challenge_phrases", b.challenge_phrases);
    s.get("min_transcript_similarity", b.min_transcript_similarity);
    s.get("manual_offer_after_failures", b.manual_offer_after_failures);
    s.get("require_logind_session", b.require_logind_session);
    s.finish();
  }

  auto audio = parse_file(d / "audio.toml", true);
  check_tables(audio, {"capture", "preprocess"}, "audio.toml");
  {
    auto& a = c.audio;
    Section s(audio["capture"].as_table(), "audio.toml[capture]");
    s.get("backend", a.backend);
    s.get("device", a.device);
    s.get("wav_path", a.wav_path);
    s.get("wav_realtime", a.wav_realtime);
    s.get("frame_ms", a.frame_ms);
    s.get("target_rate", a.target_rate);
    s.get("ring_frames", a.ring_frames);
    s.get("preroll_ms", a.preroll_ms);
    s.get("realtime_capture", a.realtime_capture);
    s.get("realtime_priority", a.realtime_priority);
    s.finish();
    Section p(audio["preprocess"].as_table(), "audio.toml[preprocess]");
    p.get("dc_removal", a.dc_removal);
    p.get("highpass", a.highpass);
    p.get("highpass_hz", a.highpass_hz);
    p.get("agc", a.agc);
    p.get("agc_target_dbfs", a.agc_target_dbfs);
    p.get("normalize", a.normalize);
    p.finish();
    if (a.frame_ms != 10 && a.frame_ms != 20) throw std::runtime_error("audio.frame_ms must be 10 or 20");
    if (a.target_rate != 16000) throw std::runtime_error("audio.target_rate must be 16000 for current models");
    if (a.ring_frames < 16 || (a.ring_frames & (a.ring_frames - 1)))
      throw std::runtime_error("audio.ring_frames must be a power of two >= 16");
    if (a.backend != "alsa" && a.backend != "wav" && a.backend != "pipewire")
      throw std::runtime_error("audio.backend must be alsa, wav or pipewire");
    a.wav_path = resolve(dir, a.wav_path);
  }

  auto pol = parse_file(d / "policy.toml", true);
  check_tables(pol, {"workspace", "limits", "privileged", "applications"}, "policy.toml");
  {
    auto& p = c.policy;
    Section w(pol["workspace"].as_table(), "policy.toml[workspace]");
    w.get("root", p.workspace);
    w.finish();
    Section l(pol["limits"].as_table(), "policy.toml[limits]");
    l.get("confirmation_timeout_ms", p.confirmation_timeout_ms);
    l.get("max_read_bytes", p.max_read_bytes);
    l.get("max_write_bytes", p.max_write_bytes);
    l.get("rate_limit_per_minute", p.rate_limit_per_minute);
    l.finish();
    Section pr(pol["privileged"].as_table(), "policy.toml[privileged]");
    pr.get("allow_voice_level3", p.allow_voice_level3);
    pr.finish();
    Section ap(pol["applications"].as_table(), "policy.toml[applications]");
    ap.get("allow", p.launch_allowlist);
    ap.finish();
    p.workspace = expand_home(p.workspace);
  }

  auto rec = parse_file(d / "recovery.toml", true);
  check_tables(rec, {"backoff", "watchdog"}, "recovery.toml");
  {
    auto& r = c.recovery;
    Section b(rec["backoff"].as_table(), "recovery.toml[backoff]");
    b.get("schedule_ms", r.backoff_ms);
    b.get("max_ms", r.max_backoff_ms);
    b.get("degraded_after_failures", r.degraded_after_failures);
    b.finish();
    Section w(rec["watchdog"].as_table(), "recovery.toml[watchdog]");
    w.get("asr_stall_ms", r.asr_stall_ms);
    w.get("watchdog_ms", r.watchdog_ms);
    w.finish();
    if (r.backoff_ms.empty()) throw std::runtime_error("recovery.backoff.schedule_ms must not be empty");
  }
  return c;
}

}  // namespace voiceos
