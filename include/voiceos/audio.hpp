// Audio acquisition: frames, sources (ALSA, WAV), DSP and resampling.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "voiceos/config.hpp"
#include "voiceos/ring_buffer.hpp"

namespace voiceos {

inline constexpr int kModelRate = 16000;
inline constexpr int kMaxFrameSamples = 320;  // 20 ms at 16 kHz

// One fixed-size frame of 16 kHz mono float audio. Trivially copyable so it can
// live in the preallocated SPSC ring without any allocation on the capture path.
struct AudioFrame {
  int64_t t_ns = 0;        // CLOCK_MONOTONIC time of the first sample
  uint64_t seq = 0;        // monotonically increasing frame counter
  uint32_t n = 0;          // valid samples
  uint32_t flags = 0;      // kFlagDiscontinuity, kFlagSynthetic
  std::array<float, kMaxFrameSamples> s{};
};
inline constexpr uint32_t kFlagDiscontinuity = 1u;  // frames were lost before this one
inline constexpr uint32_t kFlagEndOfStream = 2u;    // WAV backend: input finished

using FrameRing = SpscRing<AudioFrame>;

struct AudioStats {
  std::atomic<uint64_t> frames_captured{0};
  std::atomic<uint64_t> frames_dropped{0};   // ring full
  std::atomic<uint64_t> xruns{0};
  std::atomic<uint64_t> reconnects{0};
  std::atomic<uint64_t> discontinuities{0};
  std::atomic<int> hw_rate{0};
  std::atomic<int> hw_channels{0};
  std::atomic<bool> connected{false};
  std::atomic<int64_t> last_frame_ns{0};
};

struct CaptureDeviceInfo {
  std::string name;
  std::string description;
  std::vector<unsigned> rates;        // supported rates among a probe list
  unsigned min_channels = 0, max_channels = 0;
  bool usable = false;
};

// Streaming fractional resampler (windowed-sinc, 32 phases x 16 taps).
// All state is allocated in the constructor.
class Resampler {
 public:
  Resampler(int in_rate, int out_rate);
  // Consumes `n` input samples, appends output to `out` (capacity-checked by caller),
  // returns the number of samples written.
  size_t process(const float* in, size_t n, float* out, size_t out_cap) noexcept;
  void reset() noexcept;
  bool passthrough() const noexcept { return in_rate_ == out_rate_; }
  int in_rate() const noexcept { return in_rate_; }

 private:
  static constexpr int kPhases = 32;
  static constexpr int kTaps = 16;
  int in_rate_, out_rate_;
  double step_;                      // input samples per output sample
  double pos_ = 0.0;                 // fractional read position within history
  std::vector<float> table_;         // kPhases x kTaps
  std::array<float, 4096> hist_{};   // input history window
  size_t hist_len_ = 0;
};

// Optional preprocessing, all allocation-free per frame.
class Preprocessor {
 public:
  explicit Preprocessor(const AudioConfig& c);
  void process(float* x, size_t n) noexcept;
  float last_rms_dbfs() const noexcept { return rms_dbfs_; }

 private:
  bool dc_, hp_, agc_, norm_;
  float dc_prev_x_ = 0, dc_prev_y_ = 0;
  // biquad high-pass
  float b0_ = 1, b1_ = 0, b2_ = 0, a1_ = 0, a2_ = 0, z1_ = 0, z2_ = 0;
  float gain_ = 1.0f, agc_target_ = 0.1f;
  float rms_dbfs_ = -120.0f;
};

// Converts interleaved int16 / float input at any rate and channel count into
// 16 kHz mono AudioFrames and pushes them to the ring. Used by every backend.
class FrameAssembler {
 public:
  FrameAssembler(const AudioConfig& c, int in_rate, int channels, FrameRing& ring, AudioStats& st);
  void push_s16(const int16_t* interleaved, size_t frames, int64_t t_first_ns) noexcept;
  void push_f32(const float* interleaved, size_t frames, int64_t t_first_ns) noexcept;
  void mark_discontinuity() noexcept { pending_flags_ |= kFlagDiscontinuity; }
  bool flush_end_of_stream(int64_t t_ns) noexcept;

 private:
  void consume_mono(const float* mono, size_t n, int64_t t_first_ns) noexcept;
  void emit() noexcept;
  FrameRing& ring_;
  AudioStats& st_;
  Resampler rs_;
  Preprocessor pre_;
  int channels_;
  size_t frame_samples_;
  std::vector<float> mono_, resampled_;  // sized once
  AudioFrame cur_{};
  uint64_t seq_ = 0;
  uint32_t pending_flags_ = 0;
  int64_t next_t_ns_ = 0;
};

// Every backend owns its device exclusively and produces frames on its own thread.
class AudioSource {
 public:
  virtual ~AudioSource() = default;
  virtual bool start() = 0;   // spawns the capture thread
  virtual void stop() = 0;    // joins it; idempotent
  virtual std::string name() const = 0;
  virtual bool finished() const { return false; }  // WAV: input exhausted
  AudioStats& stats() { return stats_; }

 protected:
  AudioStats stats_;
};

std::unique_ptr<AudioSource> make_wav_source(const AudioConfig& c, const std::string& path, FrameRing& ring);
// Returns nullptr / empty when built without ALSA.
std::unique_ptr<AudioSource> make_alsa_source(const AudioConfig& c, FrameRing& ring);
std::vector<CaptureDeviceInfo> enumerate_capture_devices();
std::unique_ptr<AudioSource> make_audio_source(const AudioConfig& c, FrameRing& ring);

// Simple WAV reader (PCM16, PCM32, float32; any rate / channels).
struct WavData {
  int sample_rate = 0;
  int channels = 0;
  std::vector<float> samples;  // interleaved, [-1,1]
};
WavData read_wav(const std::string& path);
// Reads and converts to 16 kHz mono using the same resampler as the live path.
std::vector<float> read_wav_16k_mono(const std::string& path);
void write_wav_16k_mono(const std::string& path, const std::vector<float>& s);

}  // namespace voiceos
