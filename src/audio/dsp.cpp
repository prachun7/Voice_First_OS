#include <algorithm>
#include <cmath>
#include <cstring>
#include <numbers>
#include <stdexcept>

#include "voiceos/audio.hpp"
#include "voiceos/common.hpp"

namespace voiceos {

// ---------------------------------------------------------------- Resampler
Resampler::Resampler(int in_rate, int out_rate)
    : in_rate_(in_rate), out_rate_(out_rate), step_(static_cast<double>(in_rate) / out_rate) {
  if (in_rate <= 0 || out_rate <= 0) throw std::invalid_argument("invalid sample rate");
  if (in_rate > 192000) throw std::invalid_argument("input rate too high");
  // Cut-off just below the lower Nyquist frequency, in units of input samples.
  const double fc = std::min(1.0, static_cast<double>(out_rate) / in_rate) * 0.92;
  table_.resize((kPhases + 1) * kTaps);
  for (int ph = 0; ph <= kPhases; ++ph) {
    const double frac = static_cast<double>(ph) / kPhases;
    double sum = 0;
    for (int k = 0; k < kTaps; ++k) {
      const double d = (k - kTaps / 2 + 1) - frac;  // distance from output position
      const double x = std::numbers::pi * fc * d;
      const double sinc = (std::abs(d) < 1e-9) ? 1.0 : std::sin(x) / x;
      // Blackman window over [-kTaps/2, kTaps/2]
      const double w = 0.42 + 0.5 * std::cos(2 * std::numbers::pi * d / kTaps) +
                       0.08 * std::cos(4 * std::numbers::pi * d / kTaps);
      const double v = fc * sinc * std::max(0.0, w);
      table_[ph * kTaps + k] = static_cast<float>(v);
      sum += v;
    }
    for (int k = 0; k < kTaps; ++k) table_[ph * kTaps + k] = static_cast<float>(table_[ph * kTaps + k] / sum);
  }
  reset();
}

void Resampler::reset() noexcept {
  hist_.fill(0.0f);
  hist_len_ = kTaps / 2;  // priming zeros => fixed group delay of kTaps/2 input samples
  pos_ = kTaps / 2 - 1;
}

size_t Resampler::process(const float* in, size_t n, float* out, size_t out_cap) noexcept {
  if (passthrough()) {
    const size_t m = std::min(n, out_cap);
    std::memcpy(out, in, m * sizeof(float));
    return m;
  }
  size_t written = 0;
  size_t consumed = 0;
  while (consumed < n) {
    const size_t room = hist_.size() - hist_len_;
    const size_t take = std::min(room, n - consumed);
    std::memcpy(hist_.data() + hist_len_, in + consumed, take * sizeof(float));
    hist_len_ += take;
    consumed += take;
    // Produce every output whose kernel window is fully inside the history.
    while (written < out_cap) {
      const auto i = static_cast<size_t>(pos_);
      if (i + kTaps / 2 >= hist_len_) break;
      const double f = pos_ - static_cast<double>(i);
      const double phf = f * kPhases;
      const int ph = static_cast<int>(phf);
      const float a = static_cast<float>(phf - ph);
      const float* t0 = &table_[ph * kTaps];
      const float* t1 = &table_[(ph + 1) * kTaps];
      const float* x = &hist_[i + 1 - kTaps / 2];
      float acc0 = 0, acc1 = 0;
      for (int k = 0; k < kTaps; ++k) {
        acc0 += x[k] * t0[k];
        acc1 += x[k] * t1[k];
      }
      out[written++] = acc0 + a * (acc1 - acc0);
      pos_ += step_;
    }
    // Discard input that no future output needs.
    const auto base = static_cast<size_t>(pos_);
    if (base > kTaps / 2) {
      const size_t drop = std::min(base - kTaps / 2, hist_len_);
      std::memmove(hist_.data(), hist_.data() + drop, (hist_len_ - drop) * sizeof(float));
      hist_len_ -= drop;
      pos_ -= static_cast<double>(drop);
    }
  }
  return written;
}

// ------------------------------------------------------------- Preprocessor
Preprocessor::Preprocessor(const AudioConfig& c)
    : dc_(c.dc_removal), hp_(c.highpass), agc_(c.agc), norm_(c.normalize) {
  agc_target_ = std::pow(10.0f, c.agc_target_dbfs / 20.0f);
  if (hp_) {  // RBJ biquad high-pass, Q = 1/sqrt(2)
    const double w0 = 2 * std::numbers::pi * c.highpass_hz / kModelRate;
    const double alpha = std::sin(w0) / std::numbers::sqrt2;  // sin(w0)/(2Q), Q=1/sqrt(2)
    const double cw = std::cos(w0);
    const double a0 = 1 + alpha;
    b0_ = static_cast<float>((1 + cw) / 2 / a0);
    b1_ = static_cast<float>(-(1 + cw) / a0);
    b2_ = static_cast<float>((1 + cw) / 2 / a0);
    a1_ = static_cast<float>(-2 * cw / a0);
    a2_ = static_cast<float>((1 - alpha) / a0);
  }
}

void Preprocessor::process(float* x, size_t n) noexcept {
  if (dc_) {
    constexpr float R = 0.995f;
    for (size_t i = 0; i < n; ++i) {
      const float y = x[i] - dc_prev_x_ + R * dc_prev_y_;
      dc_prev_x_ = x[i];
      dc_prev_y_ = y;
      x[i] = y;
    }
  }
  if (hp_) {
    for (size_t i = 0; i < n; ++i) {  // transposed direct form II
      const float y = b0_ * x[i] + z1_;
      z1_ = b1_ * x[i] - a1_ * y + z2_;
      z2_ = b2_ * x[i] - a2_ * y;
      x[i] = y;
    }
  }
  double e = 0;
  float peak = 0;
  for (size_t i = 0; i < n; ++i) {
    e += static_cast<double>(x[i]) * x[i];
    peak = std::max(peak, std::abs(x[i]));
  }
  const float rms = n ? static_cast<float>(std::sqrt(e / n)) : 0.0f;
  rms_dbfs_ = 20.0f * std::log10(std::max(rms, 1e-6f));
  if (agc_ && rms > 1e-3f) {  // only adapt on non-silent frames; slow attack
    const float want = std::clamp(agc_target_ / rms, 0.1f, 10.0f);
    gain_ += 0.05f * (want - gain_);
  }
  if (norm_ && peak > 1e-4f) {
    const float want = std::clamp(0.9f / peak, 0.1f, 10.0f);
    gain_ = std::min(gain_ + 0.01f * (want - gain_), want);
  }
  if (agc_ || norm_) {
    for (size_t i = 0; i < n; ++i) x[i] = std::clamp(x[i] * gain_, -1.0f, 1.0f);
  }
}

// ----------------------------------------------------------- FrameAssembler
FrameAssembler::FrameAssembler(const AudioConfig& c, int in_rate, int channels, FrameRing& ring,
                               AudioStats& st)
    : ring_(ring), st_(st), rs_(in_rate, kModelRate), pre_(c), channels_(channels),
      frame_samples_(static_cast<size_t>(kModelRate / 1000 * c.frame_ms)) {
  if (channels < 1 || channels > 32) throw std::invalid_argument("unsupported channel count");
  if (frame_samples_ > kMaxFrameSamples) throw std::invalid_argument("frame too large");
  mono_.resize(4096);
  resampled_.resize(4096 * 2);
}

void FrameAssembler::push_s16(const int16_t* in, size_t frames, int64_t t_ns) noexcept {
  const double ns_per_in = 1e9 / rs_.in_rate();
  while (frames > 0) {
    const size_t m = std::min(frames, mono_.size());
    for (size_t i = 0; i < m; ++i) {
      int32_t acc = 0;
      for (int ch = 0; ch < channels_; ++ch) acc += in[i * channels_ + ch];
      mono_[i] = static_cast<float>(acc) / (32768.0f * static_cast<float>(channels_));
    }
    consume_mono(mono_.data(), m, t_ns);
    in += m * channels_;
    frames -= m;
    t_ns += static_cast<int64_t>(m * ns_per_in);
  }
}

void FrameAssembler::push_f32(const float* in, size_t frames, int64_t t_ns) noexcept {
  const double ns_per_in = 1e9 / rs_.in_rate();
  while (frames > 0) {
    const size_t m = std::min(frames, mono_.size());
    for (size_t i = 0; i < m; ++i) {
      float acc = 0;
      for (int ch = 0; ch < channels_; ++ch) acc += in[i * channels_ + ch];
      mono_[i] = acc / static_cast<float>(channels_);
    }
    consume_mono(mono_.data(), m, t_ns);
    in += m * channels_;
    frames -= m;
    t_ns += static_cast<int64_t>(m * ns_per_in);
  }
}

void FrameAssembler::consume_mono(const float* mono, size_t n, int64_t t_first_ns) noexcept {
  const size_t out = rs_.process(mono, n, resampled_.data(), resampled_.size());
  constexpr double kNsPerOut = 1e9 / kModelRate;
  for (size_t i = 0; i < out; ++i) {
    if (cur_.n == 0) cur_.t_ns = t_first_ns + static_cast<int64_t>(i * kNsPerOut);
    cur_.s[cur_.n++] = resampled_[i];
    if (cur_.n == frame_samples_) emit();
  }
}

void FrameAssembler::emit() noexcept {
  pre_.process(cur_.s.data(), cur_.n);
  cur_.seq = seq_++;
  cur_.flags |= pending_flags_;
  if (cur_.flags & kFlagDiscontinuity) st_.discontinuities.fetch_add(1, std::memory_order_relaxed);
  if (ring_.try_push(cur_)) {
    pending_flags_ = 0;
    st_.frames_captured.fetch_add(1, std::memory_order_relaxed);
    st_.last_frame_ns.store(cur_.t_ns, std::memory_order_relaxed);
  } else {
    st_.frames_dropped.fetch_add(1, std::memory_order_relaxed);
    pending_flags_ |= kFlagDiscontinuity;  // consumer learns that audio was lost
  }
  cur_.n = 0;
  cur_.flags = 0;
}

bool FrameAssembler::flush_end_of_stream(int64_t t_ns) noexcept {
  if (cur_.n == 0) cur_.t_ns = t_ns;
  while (cur_.n < frame_samples_) cur_.s[cur_.n++] = 0.0f;
  cur_.flags |= kFlagEndOfStream | pending_flags_;
  cur_.seq = seq_;
  if (!ring_.try_push(cur_)) return false;  // caller retries; the EOS marker must not be lost
  ++seq_;
  cur_.n = 0;
  cur_.flags = 0;
  return true;
}

}  // namespace voiceos
