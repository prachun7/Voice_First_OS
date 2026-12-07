#include "voiceos/feedback.hpp"

#include <cstring>
#include <fstream>
#include <mutex>

#include "voiceos/build_config.hpp"
#include "voiceos/common.hpp"

#if VOICEOS_WITH_ESPEAK
#include <espeak-ng/speak_lib.h>
#endif
#if VOICEOS_WITH_ALSA
#include <alsa/asoundlib.h>
#endif

namespace voiceos {

namespace {
std::mutex g_espeak_mu;  // eSpeak NG keeps global state
std::vector<int16_t>* g_sink = nullptr;

#if VOICEOS_WITH_ESPEAK
int synth_cb(short* wav, int n, espeak_EVENT*) {
  if (wav && n > 0 && g_sink) g_sink->insert(g_sink->end(), wav, wav + n);
  return 0;
}
#endif

void write_wav(const std::string& path, const std::vector<int16_t>& s, int rate) {
  std::ofstream f(path, std::ios::binary);
  auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
  auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
  const auto bytes = static_cast<uint32_t>(s.size() * 2);
  f.write("RIFF", 4); u32(36 + bytes); f.write("WAVE", 4);
  f.write("fmt ", 4); u32(16); u16(1); u16(1); u32(static_cast<uint32_t>(rate)); u32(static_cast<uint32_t>(rate * 2)); u16(2); u16(16);
  f.write("data", 4); u32(bytes);
  f.write(reinterpret_cast<const char*>(s.data()), static_cast<std::streamsize>(bytes));
}
}  // namespace

Feedback::Feedback(bool tts_enabled, std::string voice, int rate) {
#if VOICEOS_WITH_ESPEAK
  if (!tts_enabled) return;
  std::lock_guard lk(g_espeak_mu);
  rate_hz_ = espeak_Initialize(AUDIO_OUTPUT_SYNCHRONOUS, 0, nullptr, 0);
  if (rate_hz_ <= 0) {
    logf(LogLevel::Warning, "feedback", "eSpeak NG initialization failed; text feedback only");
    return;
  }
  espeak_SetSynthCallback(synth_cb);
  if (espeak_SetVoiceByName(voice.c_str()) != EE_OK)
    logf(LogLevel::Warning, "feedback", "voice '{}' unavailable; using eSpeak default", voice);
  espeak_SetParameter(espeakRATE, rate, 0);
  tts_ok_ = true;
#else
  (void)tts_enabled; (void)voice; (void)rate;
#endif
}

Feedback::~Feedback() {
#if VOICEOS_WITH_ESPEAK
  if (tts_ok_) {
    std::lock_guard lk(g_espeak_mu);
    espeak_Terminate();
  }
#endif
}

std::vector<int16_t> Feedback::synthesize(const std::string& text, int* sr) {
  std::vector<int16_t> pcm;
  if (sr) *sr = rate_hz_;
#if VOICEOS_WITH_ESPEAK
  if (!tts_ok_) return pcm;
  std::lock_guard lk(g_espeak_mu);
  g_sink = &pcm;
  espeak_Synth(text.c_str(), text.size() + 1, 0, POS_CHARACTER, 0, espeakCHARS_UTF8, nullptr, nullptr);
  espeak_Synchronize();
  g_sink = nullptr;
#else
  (void)text;
#endif
  return pcm;
}

bool Feedback::speaking(int64_t now) const { return now < speaking_until_ns_.load(); }

int Feedback::speak(const std::string& text) {
  std::fprintf(stdout, "SYSTEM: %s\n", text.c_str());
  std::fflush(stdout);
  if (!tts_ok_ || text.empty()) return 0;
  int sr = 0;
  const int64_t t0 = mono_ns();
  std::vector<int16_t> pcm = synthesize(text, &sr);
  if (pcm.empty() || sr <= 0) return 0;
  const int dur_ms = static_cast<int>(pcm.size() * 1000 / static_cast<size_t>(sr));
  // Gate capture from now until the end of playback + 300 ms room tail.
  speaking_until_ns_ = mono_ns() + static_cast<int64_t>(dur_ms + 300) * 1'000'000;
  if (!wav_dir_.empty()) {
    write_wav(wav_dir_ + "/tts-" + std::to_string(t0) + ".wav", pcm, sr);
    return dur_ms;
  }
#if VOICEOS_WITH_ALSA
  snd_pcm_t* pcmh = nullptr;
  if (snd_pcm_open(&pcmh, "default", SND_PCM_STREAM_PLAYBACK, 0) == 0) {
    if (snd_pcm_set_params(pcmh, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1,
                           static_cast<unsigned>(sr), 1, 100000) == 0) {
      size_t off = 0;
      while (off < pcm.size()) {
        snd_pcm_sframes_t w = snd_pcm_writei(pcmh, pcm.data() + off, pcm.size() - off);
        if (w < 0) w = snd_pcm_recover(pcmh, static_cast<int>(w), 1);
        if (w < 0) break;
        off += static_cast<size_t>(w);
      }
      snd_pcm_drain(pcmh);
    }
    snd_pcm_close(pcmh);
  } else {
    speaking_until_ns_ = 0;  // nothing was played, so nothing can be heard
  }
#endif
  return dur_ms;
}

}  // namespace voiceos
