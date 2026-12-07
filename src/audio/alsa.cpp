// ALSA capture backend.
//
// Capture thread rules: buffers are allocated before the loop, the loop does
// no file I/O, never waits on inference (it only try_push()es into the SPSC
// ring), recovers XRUNs with snd_pcm_recover(), and reopens the device with a
// bounded backoff when it disappears (USB microphone unplugged).
#include "voiceos/build_config.hpp"
#include "voiceos/audio.hpp"
#include "voiceos/common.hpp"

#if VOICEOS_WITH_ALSA
#include <alsa/asoundlib.h>
#include <pthread.h>
#include <sched.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <thread>

namespace voiceos {
namespace {

constexpr unsigned kProbeRates[] = {8000, 11025, 16000, 22050, 32000, 44100, 48000, 96000};

class AlsaSource final : public AudioSource {
 public:
  AlsaSource(const AudioConfig& c, FrameRing& ring) : cfg_(c), ring_(ring) {}
  ~AlsaSource() override { stop(); }

  bool start() override {
    run_ = true;
    th_ = std::thread([this] { loop(); });
    return true;
  }
  void stop() override {
    run_ = false;
    if (th_.joinable()) th_.join();
  }
  std::string name() const override { return "alsa:" + cfg_.device; }

 private:
  // Opens and configures the device. Returns 0 or a negative ALSA error.
  int open_device() {
    int err = snd_pcm_open(&pcm_, cfg_.device.c_str(), SND_PCM_STREAM_CAPTURE, 0);
    if (err < 0) return err;
    snd_pcm_hw_params_t* hw;
    snd_pcm_hw_params_alloca(&hw);
    if ((err = snd_pcm_hw_params_any(pcm_, hw)) < 0) return err;
    if ((err = snd_pcm_hw_params_set_access(pcm_, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0) return err;
    if ((err = snd_pcm_hw_params_set_format(pcm_, hw, SND_PCM_FORMAT_S16_LE)) < 0) return err;
    unsigned ch_min = 1;
    snd_pcm_hw_params_get_channels_min(hw, &ch_min);
    channels_ = std::max(1u, ch_min);  // fewest channels the device allows; downmixed later
    if ((err = snd_pcm_hw_params_set_channels(pcm_, hw, channels_)) < 0) return err;
    // Prefer 16 kHz natively; otherwise the device's nearest rate is resampled.
    unsigned rate = static_cast<unsigned>(cfg_.target_rate);
    int dir = 0;
    if ((err = snd_pcm_hw_params_set_rate_near(pcm_, hw, &rate, &dir)) < 0) return err;
    rate_ = rate;
    snd_pcm_uframes_t period = rate_ * static_cast<unsigned>(cfg_.frame_ms) / 1000;
    if ((err = snd_pcm_hw_params_set_period_size_near(pcm_, hw, &period, &dir)) < 0) return err;
    snd_pcm_uframes_t buffer = period * 8;
    if ((err = snd_pcm_hw_params_set_buffer_size_near(pcm_, hw, &buffer)) < 0) return err;
    if ((err = snd_pcm_hw_params(pcm_, hw)) < 0) return err;
    period_ = period;
    snd_pcm_sw_params_t* sw;
    snd_pcm_sw_params_alloca(&sw);
    snd_pcm_sw_params_current(pcm_, sw);
    snd_pcm_sw_params_set_tstamp_mode(pcm_, sw, SND_PCM_TSTAMP_ENABLE);
    snd_pcm_sw_params_set_tstamp_type(pcm_, sw, SND_PCM_TSTAMP_TYPE_MONOTONIC);
    snd_pcm_sw_params(pcm_, sw);  // timestamps are best-effort; failure is not fatal
    buf_.assign(period_ * channels_ * 4, 0);
    stats_.hw_rate = static_cast<int>(rate_);
    stats_.hw_channels = static_cast<int>(channels_);
    return snd_pcm_prepare(pcm_);
  }

  void close_device() {
    if (pcm_) {
      snd_pcm_close(pcm_);
      pcm_ = nullptr;
    }
  }

  void maybe_realtime() {
    if (!cfg_.realtime_capture) return;
    sched_param sp{};
    sp.sched_priority = cfg_.realtime_priority;
    // Only this capture thread is real-time. Inference stays SCHED_OTHER so a
    // misbehaving model cannot starve the system.
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != 0)
      logf(LogLevel::Warning, "audio", "SCHED_FIFO({}) refused: {} — continuing with SCHED_OTHER",
           cfg_.realtime_priority, std::strerror(rc));
    else
      logf(LogLevel::Info, "audio", "capture thread SCHED_FIFO priority {}", cfg_.realtime_priority);
  }

  void loop() {
    maybe_realtime();
    int backoff_ms = 250;
    while (run_) {
      int err = open_device();
      if (err < 0) {
        close_device();
        stats_.connected = false;
        logf(LogLevel::Warning, "audio", "cannot open '{}': {} (retry in {} ms)", cfg_.device,
             snd_strerror(err), backoff_ms);
        for (int waited = 0; run_ && waited < backoff_ms; waited += 50)
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        backoff_ms = std::min(backoff_ms * 2, 5000);
        continue;
      }
      backoff_ms = 250;
      stats_.connected = true;
      logf(LogLevel::Info, "audio", "capturing from '{}' at {} Hz, {} ch, period {} frames", cfg_.device,
           rate_, channels_, period_);
      FrameAssembler fa(cfg_, static_cast<int>(rate_), static_cast<int>(channels_), ring_, stats_);
      bool device_lost = false;
      while (run_ && !device_lost) {
        // Bounded wait keeps stop() responsive and detects silent stalls.
        int w = snd_pcm_wait(pcm_, 200);
        if (w == 0) continue;
        if (w < 0) {
          err = w;
        } else {
          snd_pcm_sframes_t n = snd_pcm_readi(pcm_, buf_.data(), period_);
          if (n >= 0) {
            snd_pcm_sframes_t delay = 0;
            if (snd_pcm_delay(pcm_, &delay) < 0) delay = 0;
            // Time of the first sample in this read: now minus what is still queued.
            const int64_t t = mono_ns() - static_cast<int64_t>((delay + n) * 1e9 / rate_);
            fa.push_s16(buf_.data(), static_cast<size_t>(n), t);
            continue;
          }
          err = static_cast<int>(n);
        }
        if (err == -EAGAIN || err == -EINTR) continue;
        if (err == -EPIPE || err == -ESTRPIPE) {
          stats_.xruns.fetch_add(1, std::memory_order_relaxed);
          fa.mark_discontinuity();
          if (snd_pcm_recover(pcm_, err, 1) == 0) continue;
        }
        // -ENODEV, -EIO, -EBADFD or a failed recover: treat as disconnection.
        logf(LogLevel::Warning, "audio", "device '{}' lost: {}", cfg_.device, snd_strerror(err));
        device_lost = true;
      }
      close_device();
      stats_.connected = false;
      if (device_lost && run_) stats_.reconnects.fetch_add(1, std::memory_order_relaxed);
    }
  }

  AudioConfig cfg_;
  FrameRing& ring_;
  snd_pcm_t* pcm_ = nullptr;
  unsigned rate_ = 0, channels_ = 1;
  snd_pcm_uframes_t period_ = 0;
  std::vector<int16_t> buf_;
  std::thread th_;
  std::atomic<bool> run_{false};
};

}  // namespace

std::unique_ptr<AudioSource> make_alsa_source(const AudioConfig& c, FrameRing& ring) {
  return std::make_unique<AlsaSource>(c, ring);
}

std::vector<CaptureDeviceInfo> enumerate_capture_devices() {
  std::vector<CaptureDeviceInfo> out;
  void** hints = nullptr;
  if (snd_device_name_hint(-1, "pcm", &hints) < 0) return out;
  for (void** h = hints; *h; ++h) {
    char* name = snd_device_name_get_hint(*h, "NAME");
    char* desc = snd_device_name_get_hint(*h, "DESC");
    char* io = snd_device_name_get_hint(*h, "IOID");
    const bool capture = !io || std::strcmp(io, "Input") == 0;
    if (name && capture) {
      CaptureDeviceInfo d;
      d.name = name;
      d.description = desc ? desc : "";
      for (char& ch : d.description) if (ch == '\n') ch = ' ';
      snd_pcm_t* pcm = nullptr;
      if (snd_pcm_open(&pcm, name, SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK) == 0) {
        snd_pcm_hw_params_t* hw;
        snd_pcm_hw_params_alloca(&hw);
        if (snd_pcm_hw_params_any(pcm, hw) >= 0) {
          d.usable = true;
          for (unsigned r : kProbeRates)
            if (snd_pcm_hw_params_test_rate(pcm, hw, r, 0) == 0) d.rates.push_back(r);
          snd_pcm_hw_params_get_channels_min(hw, &d.min_channels);
          snd_pcm_hw_params_get_channels_max(hw, &d.max_channels);
        }
        snd_pcm_close(pcm);
      }
      out.push_back(std::move(d));
    }
    free(name);
    free(desc);
    free(io);
  }
  snd_device_name_free_hint(hints);
  return out;
}

}  // namespace voiceos

#else  // !VOICEOS_WITH_ALSA
namespace voiceos {
std::unique_ptr<AudioSource> make_alsa_source(const AudioConfig&, FrameRing&) { return nullptr; }
std::vector<CaptureDeviceInfo> enumerate_capture_devices() { return {}; }
}  // namespace voiceos
#endif
