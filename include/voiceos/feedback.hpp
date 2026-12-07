// Spoken and visual feedback. TTS is eSpeak NG (offline). Output goes to the
// ALSA default playback device when one exists; terminal/visual feedback is
// always produced so the system remains usable without TTS.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace voiceos {

class Feedback {
 public:
  Feedback(bool tts_enabled, std::string voice, int rate);
  ~Feedback();
  bool tts_available() const { return tts_ok_; }
  // Synthesizes and plays `text`. Blocks until playback finished (half-duplex).
  // Returns the spoken duration in ms (0 if TTS unavailable).
  int speak(const std::string& text);
  // Synthesis only (for tests / benchmarks). Returns 16-bit mono samples.
  std::vector<int16_t> synthesize(const std::string& text, int* sample_rate);
  // True while audio is being played; the capture path discards frames then
  // (plus a short tail) so the system cannot hear and obey itself.
  bool speaking(int64_t now_ns) const;
  void set_wav_sink(const std::string& dir) { wav_dir_ = dir; }

 private:
  bool tts_ok_ = false;
  int rate_hz_ = 0;
  std::string wav_dir_;
  std::atomic<int64_t> speaking_until_ns_{0};
};

}  // namespace voiceos
