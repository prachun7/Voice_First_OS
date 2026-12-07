// Speech recognition engine abstraction.
//
// Engines differ in what "confidence" means, so each engine reports a raw
// score plus its own calibrated confidence in [0,1]; rejection thresholds are
// configured per engine (docs/models.md#confidence).
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "voiceos/config.hpp"

namespace voiceos {

enum class EngineHealth { Uninitialized, Ready, Degraded, Failed };
const char* to_string(EngineHealth h);

struct AsrResult {
  std::string text;          // lower-case, normalized whitespace
  bool is_final = false;
  float confidence = -1.0f;  // calibrated [0,1]; -1 = engine provides none
  float raw_score = 0.0f;    // engine-specific (e.g. mean token log-prob)
  std::string engine;
  int64_t t_final_ns = 0;
};

class SpeechRecognizer {
 public:
  virtual ~SpeechRecognizer() = default;
  // Loads models. Returns false and sets error() on failure (never throws).
  virtual bool init() = 0;
  // Feeds 16 kHz mono float samples. Must not block on anything but compute.
  virtual void accept(const float* samples, size_t n) = 0;
  // Runs as much decoding as the buffered audio allows.
  virtual void decode() = 0;
  // Partial hypothesis for the current utterance (may be empty).
  virtual AsrResult partial() = 0;
  // True when the engine's endpoint detector has fired.
  virtual bool endpoint() = 0;
  // Returns the utterance that just ended at an endpoint and starts the next
  // one on the SAME stream, preserving encoder context (no warm-up needed).
  virtual AsrResult take_endpoint() = 0;
  // Signals end of input (end of file, energy endpoint, max-duration cut),
  // decodes the tail and returns the result. Call reset() before reuse.
  virtual AsrResult finalize() = 0;
  // Discards buffered audio and hypothesis (stale audio after recovery) and
  // starts a fresh, warmed-up stream.
  virtual void reset() = 0;
  virtual EngineHealth health() const = 0;
  virtual std::string name() const = 0;
  virtual std::string error() const = 0;
  virtual void shutdown() = 0;
};

// Primary: sherpa-onnx streaming Zipformer transducer.
std::unique_ptr<SpeechRecognizer> make_sherpa_streaming(const AsrConfig& c);
// Fallback: sherpa-onnx keyword spotter restricted to the essential command list.
std::unique_ptr<SpeechRecognizer> make_sherpa_command_spotter(const AsrConfig& c,
                                                              const std::string& keywords_file);
// Factory by engine name ("sherpa-streaming", "sherpa-command-spotter").
std::unique_ptr<SpeechRecognizer> make_recognizer(const std::string& engine, const AsrConfig& c,
                                                  const std::string& keywords_file);

// Wake-word detector (sherpa-onnx keyword spotter).
class WakeWordDetector {
 public:
  virtual ~WakeWordDetector() = default;
  virtual bool init() = 0;
  // Returns the detected phrase (lower-case) or empty.
  virtual std::string accept(const float* samples, size_t n) = 0;
  virtual void reset() = 0;
  virtual std::string error() const = 0;
};
std::unique_ptr<WakeWordDetector> make_wakeword(const WakeConfig& c, int num_threads);

// Voice activity detection (Silero via sherpa-onnx, with an energy fallback).
class VoiceActivityDetector {
 public:
  virtual ~VoiceActivityDetector() = default;
  virtual bool init() = 0;
  virtual void accept(const float* samples, size_t n) = 0;
  virtual bool speech() const = 0;   // currently inside speech
  virtual void reset() = 0;
  virtual std::string name() const = 0;
};
std::unique_ptr<VoiceActivityDetector> make_silero_vad(const std::string& model_path);
std::unique_ptr<VoiceActivityDetector> make_energy_vad(float threshold_dbfs);

std::string sherpa_version();

// Absolute paths of the model files an engine will load (for integrity checks).
std::vector<std::string> model_files_for(const std::string& model_dir, bool int8);

// Text utilities shared by ASR, bootstrap and evaluation.
std::string normalize_transcript(const std::string& s);
std::vector<std::string> split_words(const std::string& s);
struct ErrorCounts { size_t sub = 0, del = 0, ins = 0, ref_words = 0; };
ErrorCounts word_errors(const std::string& ref, const std::string& hyp);
ErrorCounts char_errors(const std::string& ref, const std::string& hyp);
double wer(const ErrorCounts& e);  // (S + D + I) / N

}  // namespace voiceos
