// sherpa-onnx engines: streaming transducer ASR, keyword-spotter command
// recognizer (fallback), wake word, and Silero VAD. All use the C API pinned in
// models/manifest.json (sherpa-onnx v2.0.3).
#include <sherpa-onnx/c-api/c-api.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

#include "voiceos/asr.hpp"
#include "voiceos/common.hpp"

namespace voiceos {
namespace fs = std::filesystem;

const char* to_string(EngineHealth h) {
  switch (h) {
    case EngineHealth::Uninitialized: return "uninitialized";
    case EngineHealth::Ready: return "ready";
    case EngineHealth::Degraded: return "degraded";
    case EngineHealth::Failed: return "failed";
  }
  return "?";
}

std::string sherpa_version() {
  return std::string(SherpaOnnxGetVersionStr()) + " (" + SherpaOnnxGetGitSha1() + ")";
}

namespace {

std::string pick(const std::string& dir, const std::string& stem, bool int8) {
  // Finds e.g. encoder-*.int8.onnx or encoder-*.onnx inside dir.
  std::string best;
  for (auto& e : fs::directory_iterator(dir)) {
    const std::string n = e.path().filename().string();
    if (n.rfind(stem, 0) != 0 || e.path().extension() != ".onnx") continue;
    const bool is_int8 = n.find(".int8.") != std::string::npos;
    if (is_int8 == int8) return e.path().string();
    if (best.empty()) best = e.path().string();
  }
  return best;
}

// Mean token probability from the engine JSON ("ys_probs" are log-probs when present).
std::pair<float, float> confidence_from_json(const char* js) {
  if (!js) return {-1.0f, 0.0f};
  auto j = nlohmann::json::parse(js, nullptr, false);
  if (j.is_discarded() || !j.contains("ys_probs") || !j["ys_probs"].is_array() || j["ys_probs"].empty())
    return {-1.0f, 0.0f};
  double sum = 0;
  size_t n = 0;
  for (auto& v : j["ys_probs"]) {
    if (!v.is_number()) continue;
    sum += v.get<double>();
    ++n;
  }
  if (n == 0) return {-1.0f, 0.0f};
  const double mean_lp = sum / static_cast<double>(n);
  return {static_cast<float>(std::exp(mean_lp)), static_cast<float>(mean_lp)};
}

class SherpaStreaming final : public SpeechRecognizer {
 public:
  explicit SherpaStreaming(AsrConfig c) : c_(std::move(c)) {}
  ~SherpaStreaming() override { shutdown(); }

  bool init() override {
    shutdown();
    try {
      enc_ = pick(c_.model_dir, "encoder", c_.int8);
      dec_ = pick(c_.model_dir, "decoder", c_.int8);
      join_ = pick(c_.model_dir, "joiner", c_.int8);
      tokens_ = c_.model_dir + "/tokens.txt";
    } catch (const std::exception& e) {
      err_ = std::string("model directory: ") + e.what();
      health_ = EngineHealth::Failed;
      return false;
    }
    if (enc_.empty() || dec_.empty() || join_.empty() || !fs::exists(tokens_)) {
      err_ = "missing encoder/decoder/joiner/tokens in " + c_.model_dir;
      health_ = EngineHealth::Failed;
      return false;
    }
    SherpaOnnxOnlineRecognizerConfig cfg;
    std::memset(&cfg, 0, sizeof cfg);
    cfg.feat_config.sample_rate = 16000;
    cfg.feat_config.feature_dim = 80;
    cfg.model_config.transducer.encoder = enc_.c_str();
    cfg.model_config.transducer.decoder = dec_.c_str();
    cfg.model_config.transducer.joiner = join_.c_str();
    cfg.model_config.tokens = tokens_.c_str();
    cfg.model_config.num_threads = c_.num_threads;
    cfg.model_config.provider = c_.provider.c_str();
    cfg.decoding_method = c_.decoding.c_str();
    cfg.max_active_paths = c_.max_active_paths;
    if (!c_.hotwords_file.empty()) {
      // Contextual biasing towards the command vocabulary (pre-tokenized
      // phrases, see datasets/tools/text2keywords.py --hotwords).
      cfg.hotwords_file = c_.hotwords_file.c_str();
      cfg.hotwords_score = c_.hotwords_score;
    }
    cfg.enable_endpoint = 1;
    cfg.rule1_min_trailing_silence = c_.rule1_min_trailing_silence;
    cfg.rule2_min_trailing_silence = c_.rule2_min_trailing_silence;
    cfg.rule3_min_utterance_length = c_.rule3_min_utterance_length;
    rec_ = SherpaOnnxCreateOnlineRecognizer(&cfg);
    if (!rec_ && c_.provider != "cpu") {
      // Recovery level 3: GPU/accelerator unavailable -> CPU inference.
      logf(LogLevel::Warning, "asr", "provider '{}' failed; falling back to CPU", c_.provider);
      cfg.model_config.provider = "cpu";
      rec_ = SherpaOnnxCreateOnlineRecognizer(&cfg);
      if (rec_) {
        degraded_ = true;
        c_.provider = "cpu";
      }
    }
    if (!rec_) {
      err_ = "SherpaOnnxCreateOnlineRecognizer failed";
      health_ = EngineHealth::Failed;
      return false;
    }
    new_stream();
    health_ = degraded_ ? EngineHealth::Degraded : EngineHealth::Ready;
    return true;
  }

  void accept(const float* s, size_t n) override {
    if (!stream_) return;
    // Accepting audio after InputFinished() throws inside sherpa-onnx; a
    // caller that forgot reset() gets a fresh stream instead of an abort.
    if (finished_) new_stream();
    SherpaOnnxOnlineStreamAcceptWaveform(stream_, 16000, s, static_cast<int32_t>(n));
  }
  void decode() override {
    if (!stream_) return;
    while (SherpaOnnxIsOnlineStreamReady(rec_, stream_)) SherpaOnnxDecodeOnlineStream(rec_, stream_);
  }
  AsrResult partial() override { return result(false); }
  bool endpoint() override { return stream_ && SherpaOnnxOnlineStreamIsEndpoint(rec_, stream_); }
  AsrResult take_endpoint() override {
    AsrResult r = result(true);
    SherpaOnnxOnlineStreamReset(rec_, stream_);
    return r;
  }
  AsrResult finalize() override {
    if (!stream_) return {};
    // Tail padding lets the streaming encoder flush its right context.
    static const std::vector<float> pad(16000 * 3 / 10, 0.0f);
    SherpaOnnxOnlineStreamAcceptWaveform(stream_, 16000, pad.data(), static_cast<int32_t>(pad.size()));
    SherpaOnnxOnlineStreamInputFinished(stream_);
    finished_ = true;
    decode();
    // The stream is NOT recreated here: warm-up costs ~1 s of audio compute,
    // so callers reset() when they are off the latency-critical path.
    return result(true);
  }
  void reset() override {
    if (!rec_) return;
    // InputFinished cannot be undone on a stream, so a new stream is created.
    new_stream();
  }
  EngineHealth health() const override { return health_; }
  std::string name() const override { return "sherpa-streaming"; }
  std::string error() const override { return err_; }
  void shutdown() override {
    if (stream_) SherpaOnnxDestroyOnlineStream(stream_);
    if (rec_) SherpaOnnxDestroyOnlineRecognizer(rec_);
    stream_ = nullptr;
    rec_ = nullptr;
    health_ = EngineHealth::Uninitialized;
  }

 private:
  // Measured on the 20M model (docs/models.md#warm-up): a fresh stream deletes
  // roughly the first second of speech. Feeding 1 s of silence first removes
  // that deletion, so every new stream is warmed up before real audio.
  void new_stream() {
    if (stream_) SherpaOnnxDestroyOnlineStream(stream_);
    stream_ = SherpaOnnxCreateOnlineStream(rec_);
    finished_ = false;
    static const std::vector<float> warm(16000, 0.0f);
    SherpaOnnxOnlineStreamAcceptWaveform(stream_, 16000, warm.data(), static_cast<int32_t>(warm.size()));
    decode();
    SherpaOnnxOnlineStreamReset(rec_, stream_);
  }

  AsrResult result(bool final) {
    AsrResult r;
    r.engine = name();
    r.is_final = final;
    if (!stream_) return r;
    const SherpaOnnxOnlineRecognizerResult* res = SherpaOnnxGetOnlineStreamResult(rec_, stream_);
    if (res) {
      r.text = normalize_transcript(res->text ? res->text : "");
      if (final) {
        auto [conf, raw] = confidence_from_json(res->json);
        r.confidence = conf;
        r.raw_score = raw;
      }
      SherpaOnnxDestroyOnlineRecognizerResult(res);
    }
    if (final) r.t_final_ns = mono_ns();
    return r;
  }

  AsrConfig c_;
  std::string enc_, dec_, join_, tokens_, err_;
  const SherpaOnnxOnlineRecognizer* rec_ = nullptr;
  const SherpaOnnxOnlineStream* stream_ = nullptr;
  EngineHealth health_ = EngineHealth::Uninitialized;
  bool degraded_ = false;
  bool finished_ = false;
};

// ------------------------------------------------------ keyword spotter base
struct KwsHandles {
  const SherpaOnnxKeywordSpotter* kws = nullptr;
  const SherpaOnnxOnlineStream* stream = nullptr;
  std::string enc, dec, join, tokens, keywords;

  bool create(const std::string& dir, const std::string& kw_file, int threads, float threshold, float score,
              std::string& err) {
    enc = pick(dir, "encoder", true);
    dec = pick(dir, "decoder", true);
    join = pick(dir, "joiner", true);
    tokens = dir + "/tokens.txt";
    keywords = kw_file;
    if (enc.empty() || dec.empty() || join.empty() || !fs::exists(tokens) || !fs::exists(keywords)) {
      err = "missing KWS model files in " + dir + " or keywords file " + kw_file;
      return false;
    }
    SherpaOnnxKeywordSpotterConfig cfg;
    std::memset(&cfg, 0, sizeof cfg);
    cfg.feat_config.sample_rate = 16000;
    cfg.feat_config.feature_dim = 80;
    cfg.model_config.transducer.encoder = enc.c_str();
    cfg.model_config.transducer.decoder = dec.c_str();
    cfg.model_config.transducer.joiner = join.c_str();
    cfg.model_config.tokens = tokens.c_str();
    cfg.model_config.num_threads = threads;
    cfg.model_config.provider = "cpu";
    cfg.max_active_paths = 4;
    cfg.num_trailing_blanks = 1;
    cfg.keywords_score = score;
    cfg.keywords_threshold = threshold;
    cfg.keywords_file = keywords.c_str();
    kws = SherpaOnnxCreateKeywordSpotter(&cfg);
    if (!kws) {
      err = "SherpaOnnxCreateKeywordSpotter failed";
      return false;
    }
    stream = SherpaOnnxCreateKeywordStream(kws);
    return stream != nullptr;
  }
  // Returns label (e.g. "SHOW_MEMORY_USAGE") or empty.
  std::string feed(const float* s, size_t n) {
    SherpaOnnxOnlineStreamAcceptWaveform(stream, 16000, s, static_cast<int32_t>(n));
    std::string hit;
    while (SherpaOnnxIsKeywordStreamReady(kws, stream)) {
      SherpaOnnxDecodeKeywordStream(kws, stream);
      const SherpaOnnxKeywordResult* r = SherpaOnnxGetKeywordResult(kws, stream);
      if (r) {
        if (r->keyword && r->keyword[0]) {
          hit = r->keyword;
          SherpaOnnxResetKeywordStream(kws, stream);  // required after a detection
        }
        SherpaOnnxDestroyKeywordResult(r);
      }
    }
    return hit;
  }
  void reset() {
    if (stream) SherpaOnnxDestroyOnlineStream(stream);
    stream = kws ? SherpaOnnxCreateKeywordStream(kws) : nullptr;
  }
  void destroy() {
    if (stream) SherpaOnnxDestroyOnlineStream(stream);
    if (kws) SherpaOnnxDestroyKeywordSpotter(kws);
    stream = nullptr;
    kws = nullptr;
  }
};

std::string label_to_phrase(std::string l) {
  for (char& c : l) c = (c == '_') ? ' ' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return l;
}

// Restricted-vocabulary recognizer used when the primary ASR is unavailable.
// It can only ever emit one of the phrases in its keywords file, which makes
// it suitable for essential commands but not for commands with free arguments.
class SherpaCommandSpotter final : public SpeechRecognizer {
 public:
  SherpaCommandSpotter(AsrConfig c, std::string kw) : c_(std::move(c)), kwfile_(std::move(kw)) {}
  ~SherpaCommandSpotter() override { shutdown(); }
  bool init() override {
    shutdown();
    if (!h_.create(c_.fallback_model_dir.empty() ? c_.model_dir : c_.fallback_model_dir, kwfile_, c_.num_threads,
                   0.20f, 1.5f, err_)) {
      health_ = EngineHealth::Failed;
      return false;
    }
    health_ = EngineHealth::Degraded;  // by definition reduced functionality
    return true;
  }
  void accept(const float* s, size_t n) override {
    if (!h_.stream) return;
    std::string hit = h_.feed(s, n);
    if (!hit.empty() && pending_.empty()) pending_ = label_to_phrase(hit);
  }
  void decode() override {}
  AsrResult partial() override {
    AsrResult r;
    r.engine = name();
    r.text = pending_;
    return r;
  }
  bool endpoint() override { return !pending_.empty(); }
  AsrResult take_endpoint() override { return finalize(); }
  AsrResult finalize() override {
    AsrResult r;
    r.engine = name();
    r.is_final = true;
    r.text = pending_;
    r.confidence = pending_.empty() ? 0.0f : 1.0f;  // spotter emits only threshold-passing keywords
    r.t_final_ns = mono_ns();
    reset();
    return r;
  }
  void reset() override {
    pending_.clear();
    h_.reset();
  }
  EngineHealth health() const override { return health_; }
  std::string name() const override { return "sherpa-command-spotter"; }
  std::string error() const override { return err_; }
  void shutdown() override {
    h_.destroy();
    health_ = EngineHealth::Uninitialized;
  }

 private:
  AsrConfig c_;
  std::string kwfile_, err_, pending_;
  KwsHandles h_;
  EngineHealth health_ = EngineHealth::Uninitialized;
};

class SherpaWake final : public WakeWordDetector {
 public:
  SherpaWake(WakeConfig c, int threads) : c_(std::move(c)), threads_(threads) {}
  ~SherpaWake() override { h_.destroy(); }
  bool init() override { return h_.create(c_.model_dir, c_.keywords_file, threads_, c_.threshold, c_.score, err_); }
  std::string accept(const float* s, size_t n) override {
    std::string hit = h_.feed(s, n);
    return hit.empty() ? hit : label_to_phrase(hit);
  }
  void reset() override { h_.reset(); }
  std::string error() const override { return err_; }

 private:
  WakeConfig c_;
  int threads_;
  KwsHandles h_;
  std::string err_;
};

class SileroVad final : public VoiceActivityDetector {
 public:
  explicit SileroVad(std::string m) : model_(std::move(m)) {}
  ~SileroVad() override {
    if (vad_) SherpaOnnxDestroyVoiceActivityDetector(vad_);
  }
  bool init() override {
    SherpaOnnxVadModelConfig cfg;
    std::memset(&cfg, 0, sizeof cfg);
    cfg.silero_vad.model = model_.c_str();
    cfg.silero_vad.threshold = 0.5f;
    cfg.silero_vad.min_silence_duration = 0.4f;
    cfg.silero_vad.min_speech_duration = 0.15f;
    cfg.silero_vad.window_size = 512;
    cfg.silero_vad.max_speech_duration = 20.0f;
    cfg.sample_rate = 16000;
    cfg.num_threads = 1;
    cfg.provider = "cpu";
    vad_ = SherpaOnnxCreateVoiceActivityDetector(&cfg, 30.0f);
    return vad_ != nullptr;
  }
  void accept(const float* s, size_t n) override {
    SherpaOnnxVoiceActivityDetectorAcceptWaveform(vad_, s, static_cast<int32_t>(n));
    // Segments are not needed here (the ASR has its own stream); drop them so
    // the internal queue stays bounded.
    while (!SherpaOnnxVoiceActivityDetectorEmpty(vad_)) SherpaOnnxVoiceActivityDetectorPop(vad_);
  }
  bool speech() const override { return SherpaOnnxVoiceActivityDetectorDetected(vad_) != 0; }
  void reset() override { SherpaOnnxVoiceActivityDetectorReset(vad_); }
  std::string name() const override { return "silero"; }

 private:
  std::string model_;
  const SherpaOnnxVoiceActivityDetector* vad_ = nullptr;
};

class EnergyVad final : public VoiceActivityDetector {
 public:
  explicit EnergyVad(float th) : th_(th) {}
  bool init() override { return true; }
  void accept(const float* s, size_t n) override {
    double e = 0;
    for (size_t i = 0; i < n; ++i) e += static_cast<double>(s[i]) * s[i];
    const double db = 10 * std::log10(std::max(e / std::max<size_t>(n, 1), 1e-12));
    // 300 ms hangover avoids chopping between words.
    if (db > th_) hang_ = 15;
    else if (hang_ > 0) --hang_;
  }
  bool speech() const override { return hang_ > 0; }
  void reset() override { hang_ = 0; }
  std::string name() const override { return "energy"; }

 private:
  float th_;
  int hang_ = 0;
};

}  // namespace

std::vector<std::string> model_files_for(const std::string& dir, bool int8) {
  std::vector<std::string> out;
  try {
    for (const char* stem : {"encoder", "decoder", "joiner"}) {
      std::string f = pick(dir, stem, int8);
      if (!f.empty()) out.push_back(f);
    }
  } catch (const std::exception&) {
    return out;
  }
  out.push_back(dir + "/tokens.txt");
  return out;
}

std::unique_ptr<SpeechRecognizer> make_sherpa_streaming(const AsrConfig& c) {
  return std::make_unique<SherpaStreaming>(c);
}
std::unique_ptr<SpeechRecognizer> make_sherpa_command_spotter(const AsrConfig& c, const std::string& kw) {
  return std::make_unique<SherpaCommandSpotter>(c, kw);
}
std::unique_ptr<SpeechRecognizer> make_recognizer(const std::string& engine, const AsrConfig& c,
                                                  const std::string& kw) {
  if (engine == "sherpa-streaming") return make_sherpa_streaming(c);
  if (engine == "sherpa-command-spotter") return make_sherpa_command_spotter(c, kw);
  return nullptr;
}
std::unique_ptr<WakeWordDetector> make_wakeword(const WakeConfig& c, int threads) {
  return std::make_unique<SherpaWake>(c, threads);
}
std::unique_ptr<VoiceActivityDetector> make_silero_vad(const std::string& m) {
  return std::make_unique<SileroVad>(m);
}
std::unique_ptr<VoiceActivityDetector> make_energy_vad(float th) { return std::make_unique<EnergyVad>(th); }

}  // namespace voiceos
