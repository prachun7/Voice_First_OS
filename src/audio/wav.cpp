// WAV file backend: deterministic audio input for tests and for VMs without a
// forwarded microphone. File I/O happens once in start(), never in the loop.
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <thread>

#include "voiceos/audio.hpp"
#include "voiceos/common.hpp"

namespace voiceos {

namespace {
template <class T>
T rd(const char* p) {
  T v;
  std::memcpy(&v, p, sizeof v);
  return v;
}
}  // namespace

WavData read_wav(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot open WAV " + path);
  std::string buf((std::istreambuf_iterator<char>(f)), {});
  if (buf.size() < 12 || buf.compare(0, 4, "RIFF") != 0 || buf.compare(8, 4, "WAVE") != 0)
    throw std::runtime_error(path + ": not a RIFF/WAVE file");
  size_t off = 12;
  uint16_t fmt = 0, ch = 0, bits = 0;
  uint32_t rate = 0;
  const char* data = nullptr;
  size_t data_len = 0;
  while (off + 8 <= buf.size()) {
    const char* hdr = buf.data() + off;
    const uint32_t len = rd<uint32_t>(hdr + 4);
    if (off + 8 + len > buf.size()) {
      // Tolerate a truncated final data chunk (common for streamed recordings).
      if (std::memcmp(hdr, "data", 4) == 0) {
        data = hdr + 8;
        data_len = buf.size() - off - 8;
        break;
      }
      throw std::runtime_error(path + ": truncated chunk");
    }
    if (std::memcmp(hdr, "fmt ", 4) == 0 && len >= 16) {
      fmt = rd<uint16_t>(hdr + 8);
      ch = rd<uint16_t>(hdr + 10);
      rate = rd<uint32_t>(hdr + 12);
      bits = rd<uint16_t>(hdr + 22);
      if (fmt == 0xFFFE && len >= 40) fmt = rd<uint16_t>(hdr + 32);  // WAVE_FORMAT_EXTENSIBLE
    } else if (std::memcmp(hdr, "data", 4) == 0) {
      data = hdr + 8;
      data_len = len;
    }
    off += 8 + len + (len & 1);
  }
  if (!data || ch == 0 || rate == 0) throw std::runtime_error(path + ": missing fmt or data chunk");
  WavData w;
  w.sample_rate = static_cast<int>(rate);
  w.channels = ch;
  if (fmt == 1 && bits == 16) {
    const size_t n = data_len / 2;
    w.samples.resize(n);
    for (size_t i = 0; i < n; ++i) w.samples[i] = rd<int16_t>(data + 2 * i) / 32768.0f;
  } else if (fmt == 1 && bits == 32) {
    const size_t n = data_len / 4;
    w.samples.resize(n);
    for (size_t i = 0; i < n; ++i) w.samples[i] = static_cast<float>(rd<int32_t>(data + 4 * i) / 2147483648.0);
  } else if (fmt == 3 && bits == 32) {
    const size_t n = data_len / 4;
    w.samples.resize(n);
    for (size_t i = 0; i < n; ++i) w.samples[i] = rd<float>(data + 4 * i);
  } else {
    throw std::runtime_error(path + ": unsupported WAV encoding (fmt=" + std::to_string(fmt) +
                             ", bits=" + std::to_string(bits) + ")");
  }
  w.samples.resize(w.samples.size() - w.samples.size() % ch);
  return w;
}

std::vector<float> read_wav_16k_mono(const std::string& path) {
  WavData w = read_wav(path);
  const size_t frames = w.samples.size() / w.channels;
  std::vector<float> mono(frames);
  for (size_t i = 0; i < frames; ++i) {
    float a = 0;
    for (int c = 0; c < w.channels; ++c) a += w.samples[i * w.channels + c];
    mono[i] = a / static_cast<float>(w.channels);
  }
  if (w.sample_rate == kModelRate) return mono;
  Resampler rs(w.sample_rate, kModelRate);
  std::vector<float> out(frames * kModelRate / w.sample_rate + 64);
  size_t n = rs.process(mono.data(), mono.size(), out.data(), out.size());
  out.resize(n);
  return out;
}

void write_wav_16k_mono(const std::string& path, const std::vector<float>& s) {
  std::ofstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("cannot write " + path);
  auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
  auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
  const auto bytes = static_cast<uint32_t>(s.size() * 2);
  f.write("RIFF", 4); u32(36 + bytes); f.write("WAVE", 4);
  f.write("fmt ", 4); u32(16); u16(1); u16(1); u32(kModelRate); u32(kModelRate * 2); u16(2); u16(16);
  f.write("data", 4); u32(bytes);
  for (float x : s) {
    const auto v = static_cast<int16_t>(std::clamp(x, -1.0f, 1.0f) * 32767.0f);
    u16(static_cast<uint16_t>(v));
  }
}

namespace {

class WavSource final : public AudioSource {
 public:
  WavSource(const AudioConfig& c, std::string path, FrameRing& ring)
      : cfg_(c), path_(std::move(path)), ring_(ring) {}
  ~WavSource() override { stop(); }

  bool start() override {
    try {
      wav_ = read_wav(path_);
    } catch (const std::exception& e) {
      logf(LogLevel::Error, "audio", "WAV backend: {}", e.what());
      return false;
    }
    stats_.hw_rate = wav_.sample_rate;
    stats_.hw_channels = wav_.channels;
    stats_.connected = true;
    run_ = true;
    th_ = std::thread([this] { loop(); });
    logf(LogLevel::Info, "audio", "WAV backend: {} ({} Hz, {} ch, {:.2f} s, realtime={})", path_,
         wav_.sample_rate, wav_.channels,
         static_cast<double>(wav_.samples.size()) / wav_.channels / wav_.sample_rate, cfg_.wav_realtime);
    return true;
  }
  void stop() override {
    run_ = false;
    if (th_.joinable()) th_.join();
  }
  std::string name() const override { return "wav:" + path_; }
  bool finished() const override { return done_.load(); }

 private:
  void loop() {
    FrameAssembler fa(cfg_, wav_.sample_rate, wav_.channels, ring_, stats_);
    const size_t chunk = static_cast<size_t>(wav_.sample_rate) * cfg_.frame_ms / 1000;
    const size_t total = wav_.samples.size() / wav_.channels;
    timespec next{};
    clock_gettime(CLOCK_MONOTONIC, &next);
    const int64_t t0 = mono_ns();
    for (size_t pos = 0; pos < total && run_; pos += chunk) {
      const size_t m = std::min(chunk, total - pos);
      const int64_t t = t0 + static_cast<int64_t>(pos * 1e9 / wav_.sample_rate);
      fa.push_f32(wav_.samples.data() + pos * wav_.channels, m, t);
      if (cfg_.wav_realtime) {
        next.tv_nsec += cfg_.frame_ms * 1'000'000L;
        while (next.tv_nsec >= 1'000'000'000L) { next.tv_nsec -= 1'000'000'000L; ++next.tv_sec; }
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, nullptr) == EINTR) {}
      } else {
        // Fast (non-real-time) replay is for offline evaluation: it waits for
        // ring space so no audio is lost. Live backends never wait.
        while (run_ && ring_.size() + 2 >= ring_.capacity()) std::this_thread::sleep_for(std::chrono::microseconds(200));
      }
    }
    while (run_ && !fa.flush_end_of_stream(mono_ns())) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    stats_.connected = false;
    done_ = true;
  }

  AudioConfig cfg_;
  std::string path_;
  FrameRing& ring_;
  WavData wav_;
  std::thread th_;
  std::atomic<bool> run_{false}, done_{false};
};

}  // namespace

std::unique_ptr<AudioSource> make_wav_source(const AudioConfig& c, const std::string& path, FrameRing& ring) {
  return std::make_unique<WavSource>(c, path, ring);
}

std::unique_ptr<AudioSource> make_audio_source(const AudioConfig& c, FrameRing& ring) {
  if (c.backend == "wav") return make_wav_source(c, c.wav_path, ring);
  if (c.backend == "pipewire") {
    AudioConfig pw = c;
    pw.device = "pipewire";  // PCM provided by the pipewire-alsa plugin
    return make_alsa_source(pw, ring);
  }
  return make_alsa_source(c, ring);
}

}  // namespace voiceos
