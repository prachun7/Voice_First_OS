// voiced — the VoiceOS voice daemon (user service).
//
// One process, modular components (docs/architecture.md#process-model):
//   capture thread  (AudioSource)  -> SPSC ring -> pipeline thread
//   pipeline thread: calibration, enrollment, challenge, wake word, ASR,
//                    speaker check, intent, policy, dispatch, feedback
//   control thread : $XDG_RUNTIME_DIR/voiceos/control.sock for voicectl
// OS operations are never executed here; they are sent to voice-dispatch.
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <set>
#include <random>
#include <thread>

#include "voiceos/asr.hpp"
#include "voiceos/audio.hpp"
#include "voiceos/build_config.hpp"
#include "voiceos/common.hpp"
#include "voiceos/config.hpp"
#include "voiceos/enrollment.hpp"
#include "voiceos/feedback.hpp"
#include "voiceos/integrity.hpp"
#include "voiceos/intent.hpp"
#include "voiceos/ipc.hpp"
#include "voiceos/policy.hpp"
#include "voiceos/recovery.hpp"
#include "voiceos/speaker.hpp"
#include "voiceos/state_machine.hpp"

#if VOICEOS_WITH_SYSTEMD
#include <systemd/sd-daemon.h>
#include <systemd/sd-login.h>
#endif

using namespace voiceos;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

struct Options {
  std::string config = "/etc/voiceos";
  std::string wav;            // override audio backend with a WAV file
  bool wav_fast = false;      // replay WAV faster than real time
  bool once = false;          // exit when the WAV input ends (tests)
  bool tui = false;
  int challenge_index = -1;   // test-only: fixed challenge phrase
  std::string tts_wav_dir;    // test-only: write TTS to WAV instead of playing
  std::string mode_override;  // wake mode override
};

// Fixed-capacity utterance buffer (allocated once, max_utterance_s + pre-roll).
class UtteranceBuffer {
 public:
  explicit UtteranceBuffer(size_t cap) { buf_.reserve(cap); cap_ = cap; }
  void clear() { buf_.clear(); }
  void append(const float* s, size_t n) {
    const size_t take = std::min(n, cap_ - buf_.size());
    buf_.insert(buf_.end(), s, s + take);
  }
  const std::vector<float>& data() const { return buf_; }
  bool full() const { return buf_.size() >= cap_; }

 private:
  std::vector<float> buf_;
  size_t cap_;
};

struct Latency {
  std::string request_id;
  int64_t t[11] = {0};
};

class VoiceDaemon {
 public:
  VoiceDaemon(VoiceOSConfig cfg, Options opt)
      : cfg_(std::move(cfg)), opt_(std::move(opt)),
        ring_(static_cast<size_t>(cfg_.audio.ring_frames)),
        utt_(static_cast<size_t>((cfg_.asr.max_utterance_s + 1.0f) * 16000)),
        feedback_(cfg_.tts, cfg_.tts_voice, cfg_.tts_rate),
        policy_(cfg_.policy, cfg_.speaker.require_for_level1),
        backoff_(cfg_.recovery.backoff_ms, cfg_.recovery.max_backoff_ms),
        rng_(static_cast<uint32_t>(mono_ns())) {
    if (!opt_.tts_wav_dir.empty()) feedback_.set_wav_sink(opt_.tts_wav_dir);
    if (!opt_.mode_override.empty()) cfg_.wake.mode = opt_.mode_override;
    preroll_frames_ = static_cast<size_t>(cfg_.audio.preroll_ms / cfg_.audio.frame_ms);
    sm_.on_transition([this](State f, Event e, State t, uint64_t g) { on_transition(f, e, t, g); });
    passwd* pw = getpwuid(getuid());
    user_ = pw ? pw->pw_name : std::to_string(getuid());
    progress_ns_ = mono_ns();  // a freshly started process is not "stalled"
  }

  int run();

 private:
  // ---- lifecycle
  bool init_engines();
  bool start_audio();
  void pipeline_loop();
  void control_loop(int lfd);
  void tui_loop();
  void handle_frame(const AudioFrame& f);
  void tick_timeouts();
  void on_transition(State f, Event e, State t, uint64_t g);
  void notify_watchdog();

  // ---- states
  void do_calibrating(const AudioFrame& f);
  void do_verifying(const AudioFrame& f);
  void do_enrolling(const AudioFrame& f);
  void do_listening(const AudioFrame& f);
  void do_recognizing(const AudioFrame& f);
  void begin_capture(bool use_preroll);
  void track_speech(const AudioFrame& f);
  // Challenge / enrollment phrases are collected across ASR endpoints until
  // 1 s of silence, so a short command endpoint setting cannot split them.
  bool phrase_complete(const AudioFrame& f, AsrResult& out);
  std::string phrase_accum_;
  bool asr_fresh_ = false;   // stream already warmed up and unused
  void prepare_asr() { if (asr_ && !asr_fresh_) { asr_->reset(); asr_fresh_ = true; } }
  void start_challenge();
  void finish_challenge(const AsrResult& r);
  void process_command_text(const std::string& text, float conf, const std::string& source, bool speaker_ok,
                            Latency lat);
  json dispatch(const Command& c, bool confirmed, Latency& lat, std::string& feedback);
  int respond(const std::string& text);
  bool session_active();
  bool speaker_ok_for(const std::vector<float>& audio, float* score);
  void push_generation();
  void write_latency(const Latency& l);

  // ---- control
  json control(const json& req, const PeerCred& peer);
  json status_json();

  VoiceOSConfig cfg_;
  Options opt_;
  StateMachine sm_;
  FrameRing ring_;
  std::unique_ptr<AudioSource> audio_;
  std::unique_ptr<SpeechRecognizer> asr_;
  std::unique_ptr<WakeWordDetector> wake_;
  std::unique_ptr<VoiceActivityDetector> vad_;
  std::unique_ptr<SpeakerEmbedder> spk_;
  std::optional<SpeakerProfile> profile_;
  std::string profile_error_;
  std::optional<IntentRegistry> reg_;
  UtteranceBuffer utt_;
  std::deque<AudioFrame> preroll_;
  size_t preroll_frames_ = 20;
  Feedback feedback_;
  PolicyEngine policy_;
  Backoff backoff_;
  std::mt19937 rng_;
  std::string user_;
  std::string model_sha_;

  std::mutex mu_;  // guards the fields below (shared with the control thread)
  bool muted_ = false;
  bool listening_paused_ = false;
  bool dictation_ = false;
  bool ptt_requested_ = false;
  bool retry_now_ = false;
  std::string last_feedback_;
  std::string last_transcript_shown_;
  std::string last_intent_, last_api_, last_status_;
  double last_dispatch_ms_ = -1;
  std::deque<json> history_;
  std::string challenge_;
  int challenge_failures_ = 0;
  std::string last_failure_reason_;
  struct Pending { Command cmd; uint64_t gen; int64_t deadline_ns; };
  std::optional<Pending> pending_;
  bool enroll_requested_ = false;               // set by control thread, consumed by pipeline
  std::optional<EnrollmentSession> enroll_;     // pipeline thread only
  bool enroll_heldout_ = false;
  struct Task { std::function<json()> fn; std::promise<json> done; };
  BoundedQueue<std::shared_ptr<Task>> tasks_{32};
  json run_on_pipeline(std::function<json()> fn, int timeout_ms = 20000);
  void run_tasks();
  std::vector<json> results_;  // --once summary
  std::string asr_engine_name_;
  bool asr_degraded_ = false;

  // pipeline-thread state
  double noise_floor_dbfs_ = -60;
  std::vector<double> calib_rms_;
  bool capturing_ = false;
  int64_t capture_start_ns_ = 0, last_speech_ns_ = 0, first_sample_ns_ = 0;
  bool heard_speech_ = false;
  int64_t last_watchdog_ns_ = 0;
  std::atomic<uint64_t> progress_{0};
  std::atomic<int64_t> progress_ns_{0};
  int dispatch_fd_ = -1;
  uint64_t frames_since_eos_check_ = 0;
  bool eos_ = false;
};

// --------------------------------------------------------------- helpers
std::string strip_wake_prefix(const std::string& text, const std::string& wake) {
  // The pre-roll can contain the tail of the wake phrase ("voice o s ...").
  auto words = split_words(text);
  auto wk = split_words(wake);
  size_t i = 0;
  while (i < words.size() && i < wk.size() + 1 &&
         (std::find(wk.begin(), wk.end(), words[i]) != wk.end() || words[i] == "os" || words[i] == "voiceos"))
    ++i;
  std::string out;
  for (size_t j = i; j < words.size(); ++j) out += (out.empty() ? "" : " ") + words[j];
  return out;
}

int VoiceDaemon::run() {
  const bool disabled_flag = ::access((state_dir() + "/disabled").c_str(), F_OK) == 0;
  const bool muted_flag = ::access((state_dir() + "/muted").c_str(), F_OK) == 0;
  if (kernel_cmdline_safe_mode() || disabled_flag) {
    logf(LogLevel::Notice, "bootstrap", "{}: voice activation disabled",
         disabled_flag ? "voicectl safe-mode flag present" : "voiceos.safe_mode=1 on the kernel command line");
    sm_.apply(Event::SafeMode);
  } else {
    sm_.apply(Event::Start);
  }
  const std::string csock = control_socket_path();
  int lfd = UnixSeqpacket::listen_at(csock);
  if (lfd < 0) logf(LogLevel::Error, "control", "cannot listen on {}: {}", csock, std::strerror(-lfd));
  std::thread ctl([&] { if (lfd >= 0) control_loop(lfd); });
  std::thread tui;
  if (opt_.tui && isatty(0)) tui = std::thread([&] { tui_loop(); });

#if VOICEOS_WITH_SYSTEMD
  sd_notify(0, "READY=1\nSTATUS=voiced running");
#endif
  if (sm_.state() == State::INITIALIZING) {
    if (init_engines()) {
      sm_.apply(Event::ModelsReady);
      if (muted_flag) {
        // An explicit mute survives restarts: recovery never re-opens the microphone.
        { std::lock_guard lk(mu_); muted_ = true; }
        sm_.apply(Event::Mute);
        logf(LogLevel::Notice, "audio", "microphone muted by the user (voicectl unmute to enable)");
      } else {
        start_audio();
      }
    } else {
      sm_.apply(Event::ModelsFailed);
    }
  }
  pipeline_loop();
  sm_.apply(Event::Shutdown);
  g_stop = true;
  if (audio_) audio_->stop();
  ctl.join();
  if (tui.joinable()) tui.join();
  if (lfd >= 0) { ::close(lfd); ::unlink(csock.c_str()); }
  if (dispatch_fd_ >= 0) ::close(dispatch_fd_);
  if (opt_.once) {
    std::printf("%s\n", json{{"results", results_}, {"final_state", to_string(sm_.state())},
                             {"generation", sm_.generation()},
                             {"rejected_transitions", sm_.rejected_transitions()}}.dump().c_str());
  }
  return 0;
}

bool VoiceDaemon::init_engines() {
  // Model integrity first: nothing unverified is loaded.
  std::vector<std::string> files = model_files_for(cfg_.asr.model_dir, cfg_.asr.int8);
  auto kws = model_files_for(cfg_.wake.model_dir, true);
  files.insert(files.end(), kws.begin(), kws.end());
  files.push_back(cfg_.speaker.model);
  const std::string manifest = cfg_.model_root + "/manifest.json";
  IntegrityReport ir = verify_models(manifest, cfg_.model_root, files);
  logf(ir.ok ? LogLevel::Info : LogLevel::Error, "models", "integrity: {} files checked in {:.2f} s: {}",
       ir.checked.size(), ir.seconds, ir.ok ? "OK" : "FAILED");
  for (auto& f : ir.failures) logf(LogLevel::Error, "models", "{}", f);
  std::set<std::string> bad;
  for (auto& f : ir.failures) bad.insert(f.substr(0, f.find(':')));
  auto any_bad = [&](const std::vector<std::string>& fs_) {
    for (auto& f : fs_) if (bad.count(fs::weakly_canonical(f).string())) return true;
    return false;
  };
  model_sha_ = sha256_file(cfg_.speaker.model);

  reg_ = IntentRegistry::load(cfg_.commands_path, cfg_.policy.launch_allowlist);
  // Recovery level 3: primary engine unavailable -> restricted fallback engine.
  const bool primary_ok = !any_bad(model_files_for(cfg_.asr.model_dir, cfg_.asr.int8));
  if (primary_ok) {
    asr_ = make_recognizer(cfg_.asr.engine, cfg_.asr, cfg_.config_dir + "/keywords/fallback-commands.txt");
    if (asr_ && !asr_->init()) {
      logf(LogLevel::Error, "asr", "primary engine failed: {}", asr_->error());
      asr_.reset();
    }
  }
  if (!asr_ && !any_bad(kws)) {
    asr_ = make_recognizer(cfg_.asr.fallback_engine, cfg_.asr, cfg_.config_dir + "/keywords/fallback-commands.txt");
    if (asr_ && asr_->init()) {
      asr_degraded_ = true;
      logf(LogLevel::Warning, "asr", "running on fallback engine {} (essential commands only)", asr_->name());
    } else {
      asr_.reset();
    }
  }
  if (!asr_) return false;
  asr_engine_name_ = asr_->name();
  if (cfg_.wake.mode == "wakeword" && !any_bad(kws)) {
    wake_ = make_wakeword(cfg_.wake, 1);
    if (!wake_->init()) {
      logf(LogLevel::Warning, "wake", "wake-word engine unavailable ({}); switching to push-to-talk", wake_->error());
      wake_.reset();
      cfg_.wake.mode = "push_to_talk";
    }
  }
  vad_ = make_silero_vad(cfg_.model_root + "/vad/silero_vad.onnx");
  if (!vad_->init()) vad_ = make_energy_vad(-45.0f);
  if (!any_bad({cfg_.speaker.model})) {
    spk_ = std::make_unique<SpeakerEmbedder>(cfg_.speaker);
    if (!spk_->init()) spk_.reset();
  }
  if (!spk_) logf(LogLevel::Error, "speaker", "speaker model unavailable: voice commands cannot be verified");
  return spk_ != nullptr;
}

bool VoiceDaemon::start_audio() {
  AudioConfig ac = cfg_.audio;
  if (!opt_.wav.empty()) {
    ac.backend = "wav";
    ac.wav_path = opt_.wav;
    ac.wav_realtime = !opt_.wav_fast;
  }
  auto a = make_audio_source(ac, ring_);
  {
    std::lock_guard lk(mu_);  // status_json() reads audio_ from the control thread
    audio_ = std::move(a);
  }
  if (!audio_) {
    logf(LogLevel::Error, "audio", "no audio backend available (built without ALSA?)");
    return false;
  }
  return audio_->start();
}

void VoiceDaemon::notify_watchdog() {
  // Called only from the pipeline thread after it has processed work, so the
  // heartbeat reflects real progress (a deadlocked inference call stops it).
  const int64_t now = mono_ns();
  progress_.fetch_add(1, std::memory_order_relaxed);
  progress_ns_.store(now, std::memory_order_relaxed);
#if VOICEOS_WITH_SYSTEMD
  if (now - last_watchdog_ns_ > static_cast<int64_t>(cfg_.recovery.watchdog_ms) * 1'000'000 / 3) {
    sd_notify(0, "WATCHDOG=1");
    last_watchdog_ns_ = now;
  }
#endif
}

void VoiceDaemon::pipeline_loop() {
  int idle_ms = 0;
  while (!g_stop) {
    run_tasks();
    AudioFrame f;
    bool got = ring_.try_pop(f);
    if (!got) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      idle_ms += 5;
      notify_watchdog();  // idle is progress too: the loop is alive and not blocked
      tick_timeouts();
      // --once (tests): exit when the WAV input is exhausted, or immediately
      // when no audio source was ever started (safe mode, muted, no models).
      if (opt_.once && ring_.size() == 0 && (!audio_ || audio_->finished())) break;
      // Audio loss detection: no frames for 2 s while a device should deliver.
      if (idle_ms > 2000 && audio_ && !audio_->stats().connected.load() && !opt_.once) {
        State s = sm_.state();
        if (s != State::WAITING_FOR_AUDIO && s != State::RECOVERING && s != State::MANUAL_MODE &&
            s != State::DEGRADED && s != State::BOOTING && s != State::INITIALIZING) {
          last_failure_reason_ = "microphone disconnected";
          respond("Microphone disconnected. Voice commands are suspended; the keyboard still works.");
          sm_.apply(Event::AudioLost);
        }
      }
      continue;
    }
    idle_ms = 0;
    if (f.flags & kFlagEndOfStream) {
      eos_ = true;
      if (capturing_) {
        AsrResult r = asr_->finalize();
        capturing_ = false;
        if (sm_.state() == State::VERIFYING) finish_challenge(r);
        else if (sm_.state() == State::RECOGNIZING && !r.text.empty()) {
          sm_.apply(Event::Transcript);
          Latency lat;
          lat.t[0] = first_sample_ns_; lat.t[1] = last_speech_ns_; lat.t[2] = mono_ns(); lat.t[3] = r.t_final_ns;
          float score = 0;
          const bool spk = speaker_ok_for(utt_.data(), &score);
          lat.t[4] = mono_ns();
          process_command_text(strip_wake_prefix(r.text, cfg_.wake.phrase), r.confidence, "voice", spk, lat);
        }
      }
      if (opt_.once) break;
      continue;
    }
    handle_frame(f);
    notify_watchdog();
    tick_timeouts();
  }
}

void VoiceDaemon::handle_frame(const AudioFrame& f) {
  // Pre-roll keeps the last few hundred ms so the start of a command that
  // overlaps wake-word detection is not truncated.
  preroll_.push_back(f);
  while (preroll_.size() > preroll_frames_) preroll_.pop_front();
  // Half-duplex: discard what the microphone hears while we are speaking.
  if (feedback_.speaking(f.t_ns > 0 ? mono_ns() : 0)) return;

  switch (sm_.state()) {
    case State::WAITING_FOR_AUDIO:
      sm_.apply(Event::AudioReady);
      break;
    case State::RECOVERING:
    case State::DEGRADED:
      if (audio_ && audio_->stats().connected.load()) {
        respond("Audio restored. Speaker verification is required again.");
        sm_.apply(Event::ComponentRecovered);
      }
      break;
    case State::CALIBRATING: do_calibrating(f); break;
    case State::ENROLLING: do_enrolling(f); break;
    case State::VERIFYING: do_verifying(f); break;
    case State::VOICE_READY: sm_.apply(Event::FeedbackDone); break;
    case State::LISTENING: do_listening(f); break;
    case State::RECOGNIZING: do_recognizing(f); break;
    default: break;  // MANUAL_MODE etc: frames are discarded
  }
}

void VoiceDaemon::tick_timeouts() {
  const State s = sm_.state();
  const StateSpec& sp = spec(s);
  const int64_t now = mono_ns();
  {
    std::lock_guard lk(mu_);
    if (pending_ && now > pending_->deadline_ns) {
      pending_.reset();
      last_feedback_ = "Confirmation timed out; the command was cancelled.";
    }
  }
  if (s == State::VERIFYING && !capturing_) {
    bool retry;
    { std::lock_guard lk(mu_); retry = retry_now_; retry_now_ = false; }
    if (retry || backoff_.due(now)) start_challenge();
    return;
  }
  if (s == State::RECOVERING || s == State::DEGRADED) {
    // Event-driven retry with bounded backoff; never a busy loop.
    if (backoff_.due(now)) {
      backoff_.fail(now);
      if (!asr_ && init_engines()) {
        logf(LogLevel::Info, "recovery", "engines recovered");
        if (!audio_) start_audio();
      }
      if (s == State::RECOVERING && backoff_.attempts() >= cfg_.recovery.degraded_after_failures &&
          !(audio_ && audio_->stats().connected.load())) {
        respond("Voice control is degraded. Use the keyboard or voicectl; I will keep trying to recover.");
        sm_.apply(Event::Degrade);
      }
    }
    return;
  }
  if (sp.timeout_ms > 0 && now - sm_.entered_ns() > static_cast<int64_t>(sp.timeout_ms) * 1'000'000) {
    if (s == State::RECOGNIZING && capturing_) {
      // Max utterance duration reached: cut and evaluate what we have.
      AsrResult r = asr_->finalize();
      capturing_ = false;
      if (!r.text.empty()) {
        sm_.apply(Event::Transcript);
        Latency lat;
        lat.t[0] = first_sample_ns_; lat.t[1] = last_speech_ns_; lat.t[2] = mono_ns(); lat.t[3] = r.t_final_ns;
        float sc;
        bool ok = speaker_ok_for(utt_.data(), &sc);
        lat.t[4] = mono_ns();
        process_command_text(strip_wake_prefix(r.text, cfg_.wake.phrase), r.confidence, "voice", ok, lat);
        return;
      }
    }
    if (s != State::ENROLLING && s != State::LISTENING && s != State::MANUAL_MODE) sm_.apply(sp.on_timeout);
  }
}

void VoiceDaemon::on_transition(State f, Event e, State t, uint64_t g) {
  logf(LogLevel::Info, "state", "{} --{}--> {} (generation {})", to_string(f), to_string(e), to_string(t), g);
  if (!spec(t).commands_allowed) {
    std::lock_guard lk(mu_);
    if (pending_ && pending_->gen != g) pending_.reset();  // pending commands die with their generation
  }
  if (t == State::RECOVERING && f != State::RECOVERING) {
    // Recovery completion requirements: stale audio and transcripts are dropped.
    ring_.drain();
    preroll_.clear();
    capturing_ = false;
    if (asr_) asr_->reset();
    backoff_.reset();
    backoff_.fail(mono_ns());
  }
  if (t == State::VERIFYING && f != State::VERIFYING) {
    backoff_.reset();
    challenge_failures_ = 0;
  }
  if (t == State::VOICE_READY) push_generation();
  if (t == State::LISTENING && f == State::VOICE_READY) {
    if (cfg_.wake.mode == "wakeword") respond("Voice control enabled. Say hey voice o s, then your command.");
    else respond("Voice control enabled.");
  }
}

// ---------------------------------------------------------------- states
void VoiceDaemon::do_calibrating(const AudioFrame& f) {
  double e = 0;
  for (uint32_t i = 0; i < f.n; ++i) e += static_cast<double>(f.s[i]) * f.s[i];
  calib_rms_.push_back(10 * std::log10(std::max(e / std::max<uint32_t>(f.n, 1), 1e-12)));
  if (calib_rms_.size() * static_cast<size_t>(cfg_.audio.frame_ms) < 1000) return;
  // Noise floor = 20th percentile of frame energy over 1 s (robust to a word or two).
  std::vector<double> v = calib_rms_;
  std::nth_element(v.begin(), v.begin() + static_cast<long>(v.size() / 5), v.end());
  noise_floor_dbfs_ = v[v.size() / 5];
  calib_rms_.clear();
  logf(LogLevel::Info, "calibrate", "noise floor {:.1f} dBFS", noise_floor_dbfs_);
  if (noise_floor_dbfs_ > -25) {
    last_failure_reason_ = "background noise too high for reliable recognition";
    respond("It is too noisy here. Recalibrating.");
    sm_.apply(Event::CalibrationFailed);
    return;
  }
  std::string err;
  profile_ = load_profile(cfg_.speaker, getuid(), &err);
  profile_error_ = err;
  if (!profile_ && !err.empty()) {
    logf(LogLevel::Error, "speaker", "speaker profile rejected: {}; re-enrollment required", err);
    respond("The saved voice profile is damaged. Please enroll again with voicectl enroll.");
  }
  if (profile_ && profile_->model_sha256 != model_sha_) {
    logf(LogLevel::Error, "speaker", "profile was created with a different speaker model; re-enrollment required");
    profile_.reset();
  }
  sm_.apply(profile_ ? Event::ProfileFound : Event::NoProfile);
  if (!profile_) respond("No voice profile found. Run voicectl enroll from your logged-in session.");
}

void VoiceDaemon::begin_capture(bool use_preroll) {
  prepare_asr();
  asr_fresh_ = false;
  if (vad_) vad_->reset();
  utt_.clear();
  capturing_ = true;
  heard_speech_ = false;
  phrase_accum_.clear();
  capture_start_ns_ = mono_ns();
  first_sample_ns_ = 0;
  last_speech_ns_ = 0;
  if (use_preroll) {
    for (const auto& p : preroll_) {
      asr_->accept(p.s.data(), p.n);
      utt_.append(p.s.data(), p.n);
      if (!first_sample_ns_) first_sample_ns_ = p.t_ns;
    }
  }
}

void VoiceDaemon::start_challenge() {
  if (!profile_) { sm_.apply(Event::NoProfile); return; }
  const auto& ph = cfg_.bootstrap.challenge_phrases;
  if (ph.empty()) return;
  const size_t i = opt_.challenge_index >= 0 ? static_cast<size_t>(opt_.challenge_index) % ph.size()
                                             : std::uniform_int_distribution<size_t>(0, ph.size() - 1)(rng_);
  { std::lock_guard lk(mu_); challenge_ = ph[i]; }
  respond("Voice verification required. Please say: " + ph[i] + ".");
  ring_.drain();  // do not evaluate audio captured before the prompt
  begin_capture(false);
}

void VoiceDaemon::track_speech(const AudioFrame& f) {
  double e = 0;
  for (uint32_t i = 0; i < f.n; ++i) e += static_cast<double>(f.s[i]) * f.s[i];
  const double db = 10 * std::log10(std::max(e / std::max<uint32_t>(f.n, 1), 1e-12));
  if (db > std::max(noise_floor_dbfs_ + 12.0, -55.0)) {
    last_speech_ns_ = f.t_ns + static_cast<int64_t>(f.n) * 62500;
    heard_speech_ = true;
  }
}

bool VoiceDaemon::phrase_complete(const AudioFrame& f, AsrResult& out) {
  asr_->accept(f.s.data(), f.n);
  asr_->decode();
  utt_.append(f.s.data(), f.n);
  track_speech(f);
  if (asr_->endpoint()) {
    AsrResult r = asr_->take_endpoint();
    if (!r.text.empty()) phrase_accum_ += (phrase_accum_.empty() ? "" : " ") + r.text;
  }
  const bool timed_out = mono_ns() - capture_start_ns_ > 12'000'000'000LL || utt_.full();
  const bool silent_after_speech = heard_speech_ && f.t_ns - last_speech_ns_ > 1'000'000'000LL;
  if (!(timed_out || (silent_after_speech && !phrase_accum_.empty()))) return false;
  AsrResult tail = asr_->finalize();
  if (!tail.text.empty()) phrase_accum_ += (phrase_accum_.empty() ? "" : " ") + tail.text;
  out = tail;
  out.text = phrase_accum_;
  phrase_accum_.clear();
  return !out.text.empty() || timed_out;
}

void VoiceDaemon::do_verifying(const AudioFrame& f) {
  if (!capturing_) return;
  AsrResult r;
  if (!phrase_complete(f, r)) return;
  capturing_ = false;
  finish_challenge(r);
}

void VoiceDaemon::finish_challenge(const AsrResult& r) {
  std::string reason;
  bool pass = false;
  const double sim = transcript_similarity(challenge_, r.text);
  float score = 0;
  if (!session_active()) {
    reason = "no active authenticated login session";
  } else if (sim < cfg_.bootstrap.min_transcript_similarity) {
    reason = std::format("phrase did not match (similarity {:.2f})", sim);
  } else if (!speaker_ok_for(utt_.data(), &score)) {
    reason = std::format("speaker not recognized (score {:.3f}, threshold {:.3f})", score, cfg_.speaker.threshold);
    if (cfg_.speaker.threshold <= 0) reason = "speaker threshold is not calibrated (speaker.threshold = 0)";
  } else {
    pass = true;
  }
  if (pass) {
    logf(LogLevel::Notice, "verify", "challenge passed (phrase similarity {:.2f}, speaker score {:.3f})", sim, score);
    respond("Speaker verified.");
    sm_.apply(Event::ChallengePassed);
    return;
  }
  ++challenge_failures_;
  last_failure_reason_ = reason;
  const int64_t due = backoff_.fail(mono_ns());
  logf(LogLevel::Warning, "verify", "challenge failed ({}); next attempt in {} ms", reason,
       (due - mono_ns()) / 1'000'000);
  std::string msg = "Verification failed: " + reason + ".";
  if (challenge_failures_ >= cfg_.bootstrap.manual_offer_after_failures)
    msg += " You can keep using the keyboard: log in on a terminal and use voicectl. I will keep trying.";
  respond(msg);
  sm_.apply(Event::ChallengeFailed);
  if (noise_floor_dbfs_ > -35) { /* recalibration happens through the next audio reopen */ }
}

void VoiceDaemon::do_enrolling(const AudioFrame& f) {
  {
    std::lock_guard lk(mu_);
    if (enroll_requested_ && spk_) {
      enroll_.emplace(*spk_, cfg_.speaker, user_, getuid(), cfg_.bootstrap.challenge_phrases, model_sha_,
                      cfg_.bootstrap.min_transcript_similarity, static_cast<uint32_t>(mono_ns()));
      enroll_heldout_ = false;
      capturing_ = false;
    }
    enroll_requested_ = false;
  }
  if (!enroll_) return;
  if (!capturing_) {
    respond("Please say: " + enroll_->prompt() + ".");
    ring_.drain();
    begin_capture(false);
    return;
  }
  AsrResult r;
  if (!phrase_complete(f, r)) return;
  capturing_ = false;
  if (r.text.empty()) return;  // nothing said in the window: prompt again
  if (!enroll_heldout_) {
    UtteranceCheck c = enroll_->submit(utt_.data(), r.text, noise_floor_dbfs_);
    logf(LogLevel::Info, "enroll", "utterance {}: {} (phrase similarity {:.2f})", enroll_->collected(), c.reason,
         c.transcript_similarity);
    respond(c.accepted ? "Accepted." : "Not accepted: " + c.reason + ". Please try again.");
    if (!enroll_->collecting()) enroll_heldout_ = true;
    return;
  }
  std::string why;
  auto prof = enroll_->finish(utt_.data(), r.text, cfg_.speaker.threshold, why);
  logf(LogLevel::Notice, "enroll", "{}", why);
  respond(prof ? "Enrollment complete." : "Enrollment failed: " + why);
  enroll_.reset();
  enroll_heldout_ = false;
  if (prof) {
    profile_ = prof;
    sm_.apply(Event::EnrollmentDone);
  } else {
    sm_.apply(Event::EnrollmentFailed);
  }
}

void VoiceDaemon::do_listening(const AudioFrame& f) {
  bool ptt;
  { std::lock_guard lk(mu_); ptt = ptt_requested_; ptt_requested_ = false; if (listening_paused_ && !ptt) return; }
  const std::string& mode = cfg_.wake.mode;
  if (mode == "disabled") return;
  if (ptt) {
    sm_.apply(Event::PushToTalk);
    begin_capture(false);
    return;
  }
  if (mode == "continuous") {
    // Active command capture: VAD opens a capture window on speech onset.
    vad_->accept(f.s.data(), f.n);
    if (vad_->speech()) {
      sm_.apply(Event::PushToTalk);
      begin_capture(true);
    }
    return;
  }
  if (mode == "wakeword" && wake_) {
    std::string hit = wake_->accept(f.s.data(), f.n);
    if (!hit.empty()) {
      logf(LogLevel::Info, "wake", "wake word detected");
      std::fputs("\a", stdout);  // audible/visual cue that capture is active
      sm_.apply(Event::WakeWord);
      wake_->reset();
      begin_capture(true);
    }
  }
}

void VoiceDaemon::do_recognizing(const AudioFrame& f) {
  if (!capturing_) return;
  if (!first_sample_ns_) first_sample_ns_ = f.t_ns;
  asr_->accept(f.s.data(), f.n);
  asr_->decode();
  utt_.append(f.s.data(), f.n);
  // t1 (last speech sample) from frame energy relative to the calibrated noise
  // floor: VAD decisions carry a hangover and would make t1 late.
  track_speech(f);
  const bool energy_endpoint = cfg_.asr.energy_endpoint_ms > 0 && heard_speech_ &&
                               f.t_ns + static_cast<int64_t>(f.n) * 62500 - last_speech_ns_ >
                                   static_cast<int64_t>(cfg_.asr.energy_endpoint_ms) * 1'000'000;
  if (energy_endpoint) {
    // Energy endpoint: force the streaming model to decode its look-ahead now
    // instead of waiting for it to observe trailing silence itself.
    Latency lat;
    lat.t[2] = mono_ns();
    AsrResult r = asr_->finalize();
    lat.t[3] = mono_ns();
    lat.t[0] = first_sample_ns_;
    lat.t[1] = last_speech_ns_;
    capturing_ = false;
    const std::string text = strip_wake_prefix(r.text, cfg_.wake.phrase);
    if (text.empty()) { sm_.apply(Event::Timeout); prepare_asr(); return; }
    sm_.apply(Event::Transcript);
    float score = 0;
    const bool spk = speaker_ok_for(utt_.data(), &score);
    lat.t[4] = mono_ns();
    process_command_text(text, r.confidence, "voice", spk, lat);
    prepare_asr();  // warm-up after the command, off the critical path
    return;
  }
  if (!asr_->endpoint()) {
    if (cfg_.telemetry.log_transcripts) {
      AsrResult p = asr_->partial();
      if (!p.text.empty() && p.text != last_transcript_shown_) {
        last_transcript_shown_ = p.text;
        logf(LogLevel::Debug, "asr", "partial: {}", p.text);
      }
    }
    return;
  }
  Latency lat;
  lat.t[2] = mono_ns();
  AsrResult r = asr_->take_endpoint();
  lat.t[3] = mono_ns();
  lat.t[0] = first_sample_ns_;
  lat.t[1] = last_speech_ns_ ? last_speech_ns_ : f.t_ns;
  capturing_ = false;
  const std::string text = strip_wake_prefix(r.text, cfg_.wake.phrase);
  if (text.empty()) {
    sm_.apply(Event::Timeout);  // nothing said after the wake word: back to listening
    return;
  }
  sm_.apply(Event::Transcript);
  float score = 0;
  const bool spk = speaker_ok_for(utt_.data(), &score);
  lat.t[4] = mono_ns();
  process_command_text(text, r.confidence, "voice", spk, lat);
}

bool VoiceDaemon::speaker_ok_for(const std::vector<float>& audio, float* score) {
  if (!spk_ || !profile_ || audio.size() < 8000) return false;
  auto e = spk_->embed(audio.data(), audio.size());
  if (!e) return false;
  VerifyResult v = verify(*profile_, *e, cfg_.speaker.threshold);
  if (score) *score = v.score;
  return v.accepted;
}

bool VoiceDaemon::session_active() {
#if VOICEOS_WITH_SYSTEMD
  char* st = nullptr;
  if (sd_uid_get_state(getuid(), &st) >= 0 && st) {
    const bool active = std::strcmp(st, "active") == 0;
    free(st);
    if (active) return true;
  }
#endif
  return cfg_.dev_mode || !cfg_.bootstrap.require_logind_session;
}

// ---------------------------------------------------------------- commands
void VoiceDaemon::process_command_text(const std::string& text, float conf, const std::string& source,
                                       bool speaker_ok, Latency lat) {
  if (cfg_.telemetry.log_transcripts) logf(LogLevel::Info, "asr", "final: {}", text);
  bool dictating;
  {
    std::lock_guard lk(mu_);
    last_transcript_shown_ = text;
    dictating = dictation_ && source == "voice";
  }
  if (dictating) {
    // Dictation is data, never a command: only the exact phrase ends it, and
    // the text is appended to a workspace note through the dispatcher.
    if (normalize_transcript(text) == "stop dictation") {
      { std::lock_guard lk(mu_); dictation_ = false; }
      sm_.apply(Event::CommandRejected);
      respond("Dictation ended.");
    } else {
      Command c;
      c.request_id = new_request_id();
      c.intent = "APPEND_FILE";
      c.op = "fs.append";
      c.level = 1;
      c.arguments = {{"text", text.substr(0, 200)}, {"name", "dictation.txt"}};
      c.source = "voice";
      c.session_generation = sm_.generation();
      std::string fb;
      if (!speaker_ok) {
        sm_.apply(Event::CommandRejected);
        respond("Dictation ignored: speaker not verified.");
      } else {
        sm_.apply(Event::CommandValid);
        json res = dispatch(c, false, lat, fb);
        results_.push_back({{"source", "dictation"}, {"status", res.value("status", "ERROR")}});
        sm_.apply(Event::ExecutionDone);
      }
    }
    if (sm_.state() == State::RESPONDING) sm_.apply(Event::FeedbackDone);
    return;
  }
  ParseResult pr = reg_->parse(text, conf, cfg_.asr.min_confidence);
  lat.t[5] = mono_ns();
  json rec = {{"source", source}, {"parse", to_string(pr.status)}};
  if (cfg_.telemetry.log_transcripts || opt_.once) rec["text"] = text;

  auto reject = [&](const std::string& why) {
    rec["status"] = "REJECTED";
    rec["reason"] = why;
    { std::lock_guard lk(mu_); last_status_ = "REJECTED"; history_.push_front(rec); if (history_.size() > 20) history_.pop_back(); }
    results_.push_back(rec);
    if (sm_.state() == State::VALIDATING_COMMAND || sm_.state() == State::RECOGNIZING) sm_.apply(Event::CommandRejected);
    respond(why);
    if (sm_.state() == State::RESPONDING) sm_.apply(Event::FeedbackDone);
  };

  if (pr.status != ParseStatus::Ok) {
    std::string why = "Sorry, I did not understand that command.";
    if (pr.status == ParseStatus::Ambiguous) why = "That command is ambiguous; please rephrase it.";
    if (pr.status == ParseStatus::InvalidArgument) why = "That name is not allowed.";
    if (pr.status == ParseStatus::Rejected) why = "That input was rejected.";
    if (pr.status == ParseStatus::LowConfidence) why = "I am not sure I heard that correctly. Please repeat.";
    reject(why);
    return;
  }
  Command c = *pr.command;
  c.source = source;
  c.session_generation = sm_.generation();
  rec["intent"] = c.intent;
  rec["arguments"] = c.arguments;
  rec["request_id"] = c.request_id;
  { std::lock_guard lk(mu_); last_intent_ = c.intent; }

  // Control intents act on VoiceOS itself.
  if (c.op.rfind("control.", 0) == 0) {
    std::string fb = reg_->render_feedback(c);
    std::optional<Pending> confirm;
    {
      std::lock_guard lk(mu_);
      if (c.op == "control.stop_listening") listening_paused_ = true;
      else if (c.op == "control.resume_listening") listening_paused_ = false;
      else if (c.op == "control.repeat") fb = last_feedback_.empty() ? "There is nothing to repeat." : last_feedback_;
      else if (c.op == "control.cancel") pending_.reset();
      else if (c.op == "control.dictation_start") dictation_ = true;
      else if (c.op == "control.dictation_stop") dictation_ = false;
      else if (c.op == "control.confirm") {
        if (pending_ && pending_->gen == sm_.generation() && mono_ns() <= pending_->deadline_ns) confirm = pending_;
        else fb = "There is nothing to confirm.";
        pending_.reset();
      }
    }
    if (c.op == "control.recovery") {
      rec["status"] = "SUCCESS";
      results_.push_back(rec);
      respond(fb);
      sm_.apply(Event::ManualRequested);
      return;
    }
    if (confirm) {
      // The confirming utterance itself must also come from the enrolled speaker.
      if (source == "voice" && !speaker_ok) {
        reject("Confirmation must come from the enrolled speaker.");
        return;
      }
      SessionContext sc{session_active(), sm_.voice_authorized(), speaker_ok, sm_.voice_authorized(),
                        sm_.generation(), true};
      PolicyResult p = policy_.evaluate(confirm->cmd, sc, mono_ns());
      if (p.decision != Decision::Allow) { reject(p.reason); return; }
      sm_.apply(Event::CommandValid);
      std::string feedback;
      json res = dispatch(confirm->cmd, true, lat, feedback);
      rec["confirmed_request"] = confirm->cmd.request_id;
      rec["result"] = res;
      rec["status"] = res.value("status", "ERROR");
      results_.push_back(rec);
      sm_.apply(Event::ExecutionDone);
      respond(feedback);
      if (sm_.state() == State::RESPONDING) sm_.apply(Event::FeedbackDone);
      return;
    }
    rec["status"] = "SUCCESS";
    results_.push_back(rec);
    if (sm_.state() == State::VALIDATING_COMMAND) sm_.apply(Event::CommandRejected);  // nothing to execute
    if (!fb.empty()) respond(fb);
    if (sm_.state() == State::RESPONDING) sm_.apply(Event::FeedbackDone);
    return;
  }

  SessionContext sc{session_active(), sm_.voice_authorized() || source != "voice",
                    speaker_ok, sm_.voice_authorized() || source != "voice", sm_.generation(), false};
  PolicyResult p = policy_.evaluate(c, sc, mono_ns());
  lat.t[6] = mono_ns();
  rec["policy"] = to_string(p.decision);
  if (p.decision == Decision::NeedsConfirmation) {
    rec["status"] = "PENDING_CONFIRMATION";
    results_.push_back(rec);
    sm_.apply(Event::CommandRejected);
    const std::string what = reg_->render_confirm_prompt(c);
    const int spoken_ms = respond("To " + what + ", say confirm. Say cancel to stop.");
    {
      // The confirmation window opens when the prompt has finished playing.
      std::lock_guard lk(mu_);
      pending_ = Pending{c, sm_.generation(),
                         mono_ns() + static_cast<int64_t>(spoken_ms + cfg_.policy.confirmation_timeout_ms) * 1'000'000};
    }
    if (sm_.state() == State::RESPONDING) sm_.apply(Event::FeedbackDone);
    return;
  }
  if (p.decision != Decision::Allow) {
    reject(p.reason);
    return;
  }
  if (sm_.state() == State::VALIDATING_COMMAND) sm_.apply(Event::CommandValid);
  std::string feedback;
  json res = dispatch(c, false, lat, feedback);
  rec["result"] = res;
  rec["status"] = res.value("status", "ERROR");
  if (lat.t[8] && lat.t[1]) rec["dispatch_latency_ms"] = ns_to_ms(lat.t[8] - lat.t[1]);
  {
    std::lock_guard lk(mu_);
    last_api_ = res.value("api", "");
    last_status_ = rec["status"];
    if (rec.contains("dispatch_latency_ms")) last_dispatch_ms_ = rec["dispatch_latency_ms"];
    history_.push_front(rec);
    if (history_.size() > 20) history_.pop_back();
  }
  results_.push_back(rec);
  if (sm_.state() == State::EXECUTING) sm_.apply(Event::ExecutionDone);
  lat.t[10] = mono_ns();
  respond(feedback);
  if (sm_.state() == State::RESPONDING) sm_.apply(Event::FeedbackDone);
  write_latency(lat);
}

void VoiceDaemon::push_generation() {
  if (dispatch_fd_ < 0) dispatch_fd_ = UnixSeqpacket::connect_to(dispatcher_socket_path(), 1000);
  if (dispatch_fd_ < 0) return;
  json resp;
  if (UnixSeqpacket::send_json(dispatch_fd_, {{"protocol_version", 1}, {"type", "generation"},
                                              {"generation", sm_.generation()}}, 1000) != IoStatus::Ok ||
      UnixSeqpacket::recv_json(dispatch_fd_, resp, 2000) != IoStatus::Ok) {
    ::close(dispatch_fd_);
    dispatch_fd_ = -1;
  }
}

json VoiceDaemon::dispatch(const Command& c, bool confirmed, Latency& lat, std::string& feedback) {
  json wire = c.to_json();
  wire["confirmed"] = confirmed;
  lat.request_id = c.request_id;
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (dispatch_fd_ < 0) {
      dispatch_fd_ = UnixSeqpacket::connect_to(dispatcher_socket_path(), 1000);
      if (dispatch_fd_ < 0) break;
      push_generation();
      if (dispatch_fd_ < 0) break;
    }
    lat.t[7] = mono_ns();
    IoStatus s = UnixSeqpacket::send_json(dispatch_fd_, {{"protocol_version", 1}, {"type", "command"}, {"command", wire}}, 2000);
    if (s != IoStatus::Ok) {
      // Not delivered: safe to retry once on a fresh connection.
      ::close(dispatch_fd_);
      dispatch_fd_ = -1;
      continue;
    }
    json resp;
    s = UnixSeqpacket::recv_json(dispatch_fd_, resp, static_cast<int>(spec(State::EXECUTING).timeout_ms));
    if (s != IoStatus::Ok) {
      // Delivered but no answer: the operation may or may not have happened.
      // Never replay a mutating command; report the uncertainty instead.
      ::close(dispatch_fd_);
      dispatch_fd_ = -1;
      feedback = "The dispatcher stopped responding. The outcome of that command is uncertain; please check before retrying.";
      return {{"status", "UNCERTAIN"}, {"request_id", c.request_id}, {"error", to_string(s)}};
    }
    if (resp.value("type", "") == "error") {
      feedback = "The command was refused: " + resp.value("error", "unknown error") + ".";
      return {{"status", "DENIED"}, {"request_id", c.request_id}, {"error", resp.value("error", "")}};
    }
    lat.t[8] = resp.value("t_op_begin_ns", int64_t{0});
    lat.t[9] = resp.value("t_op_end_ns", int64_t{0});
    json r = resp.value("result", json::object());
    feedback = resp.value("feedback", "");
    if (r.value("status", "") == "SUCCESS") {
      // Short spoken summaries for read-only results.
      const json& d = r["data"];
      if (c.intent == "GET_MEMORY_USAGE" && d.contains("available_bytes"))
        feedback = std::format("{:.1f} of {:.1f} gigabytes available.", d["available_bytes"].get<double>() / 1e9,
                               d["total_bytes"].get<double>() / 1e9);
      else if (c.intent == "GET_SYSTEM_INFO")
        feedback = std::format("{} {} on {}.", d.value("sysname", ""), d.value("release", ""), d.value("machine", ""));
      else if (c.intent == "GET_DISK_USAGE" && d.contains("available_bytes"))
        feedback = std::format("{:.1f} gigabytes free, {:.0f} percent used.", d["available_bytes"].get<double>() / 1e9,
                               d["used_percent"].get<double>());
      else if ((c.intent == "LIST_FILES" || c.intent == "LIST_DIRECTORY") && d.contains("total"))
        feedback = std::format("{} items.", d["total"].get<size_t>());
      else if (c.intent == "READ_FILE" && d.contains("text"))
        feedback = d.value("binary", false) ? "That file is not text." : d["text"].get<std::string>().substr(0, 300);
      else if (c.intent == "GET_PROCESSOR_INFO")
        feedback = std::format("{} logical processors.", d.value("logical_cpus", 0));
      else if (c.intent == "LIST_PROCESSES")
        feedback = std::format("{} processes, {} of them yours.", d.value("total", 0), d.value("owned", 0));
    }
    { std::lock_guard lk(mu_); last_feedback_ = feedback; }
    return r;
  }
  feedback = "The dispatcher is not available. Nothing was executed.";
  return {{"status", "ERROR"}, {"request_id", c.request_id}, {"error", "dispatcher unavailable"}};
}

int VoiceDaemon::respond(const std::string& text) {
  { std::lock_guard lk(mu_); if (!text.empty()) last_feedback_ = text; }
  return feedback_.speak(text);
}

void VoiceDaemon::write_latency(const Latency& l) {
  if (!cfg_.telemetry.latency_csv || l.t[1] == 0) return;
  try {
    const std::string path = state_dir() + "/latency.csv";
    struct stat st{};
    const bool exists = ::stat(path.c_str(), &st) == 0;
    if (exists && st.st_size > cfg_.telemetry.max_csv_bytes) ::rename(path.c_str(), (path + ".1").c_str());
    std::ofstream f(path, std::ios::app);
    if (!exists || st.st_size > cfg_.telemetry.max_csv_bytes)
      f << "request_id,t0,t1,t2,t3,t4,t5,t6,t7,t8,t9,t10,endpoint_ms,asr_final_ms,dispatch_ms,operation_ms,feedback_ms\n";
    auto ms = [](int64_t a, int64_t b) { return (a && b) ? ns_to_ms(a - b) : -1.0; };
    f << l.request_id;
    for (int64_t v : l.t) f << "," << v;
    f << std::format(",{:.3f},{:.3f},{:.3f},{:.3f},{:.3f}\n", ms(l.t[2], l.t[1]), ms(l.t[3], l.t[2]),
                     ms(l.t[8], l.t[1]), ms(l.t[9], l.t[8]), ms(l.t[10], l.t[1]));
  } catch (...) {
  }
}

// ---------------------------------------------------------------- control
json VoiceDaemon::status_json() {
  std::lock_guard lk(mu_);
  json j = {{"state", to_string(sm_.state())}, {"generation", sm_.generation()},
            {"voice_authorized", sm_.voice_authorized()}, {"muted", muted_}, {"paused", listening_paused_},
            {"dictation", dictation_}, {"mode", cfg_.wake.mode}, {"asr_engine", asr_engine_name_},
            {"asr_degraded", asr_degraded_}, {"speaker_profile", profile_.has_value()},
            {"profile_error", profile_error_}, {"challenge", challenge_}, {"challenge_failures", challenge_failures_},
            {"last_failure", last_failure_reason_}, {"last_feedback", last_feedback_},
            {"last_intent", last_intent_}, {"last_api", last_api_}, {"last_status", last_status_},
            {"last_dispatch_ms", last_dispatch_ms_}, {"noise_floor_dbfs", noise_floor_dbfs_},
            {"tts", feedback_.tts_available()}, {"progress", progress_.load()},
            {"progress_age_ms", ns_to_ms(mono_ns() - progress_ns_.load())},
            {"rejected_transitions", sm_.rejected_transitions()}, {"history", history_}};
  if (audio_) {
    auto& s = audio_->stats();
    j["audio"] = {{"backend", audio_->name()}, {"connected", s.connected.load()}, {"hw_rate", s.hw_rate.load()},
                  {"frames", s.frames_captured.load()}, {"dropped", s.frames_dropped.load()},
                  {"xruns", s.xruns.load()}, {"reconnects", s.reconnects.load()},
                  {"discontinuities", s.discontinuities.load()}, {"ring_fill", ring_.size()}};
  }
  return j;
}

json VoiceDaemon::run_on_pipeline(std::function<json()> fn, int timeout_ms) {
  auto t = std::make_shared<Task>();
  t->fn = std::move(fn);
  auto fut = t->done.get_future();
  if (!tasks_.push(t)) return {{"ok", false}, {"error", "daemon busy"}};
  if (fut.wait_for(std::chrono::milliseconds(timeout_ms)) != std::future_status::ready)
    return {{"ok", false}, {"error", "voice pipeline not responding (see voicectl health)"}};
  return fut.get();
}

void VoiceDaemon::run_tasks() {
  while (auto t = tasks_.pop(0)) {
    json r;
    try {
      r = (*t)->fn();
    } catch (const std::exception& e) {
      r = {{"ok", false}, {"error", e.what()}};
    }
    (*t)->done.set_value(std::move(r));
  }
}

json VoiceDaemon::control(const json& req, const PeerCred& peer) {
  if (peer.uid != getuid()) return {{"ok", false}, {"error", "unauthorized peer"}};
  const std::string cmd = req.value("cmd", "");
  // Read-only queries are answered by the control thread so that a stalled
  // pipeline is still observable.
  if (cmd == "ping")
    return {{"ok", true}, {"progress", progress_.load()}, {"progress_age_ms", ns_to_ms(mono_ns() - progress_ns_.load())},
            {"pid", getpid()}, {"state", to_string(sm_.state())}};
  if (cmd == "status" || cmd == "health") return {{"ok", true}, {"status", status_json()}};
  if (cmd == "verify") {
    std::lock_guard lk(mu_);
    retry_now_ = true;  // user-triggered retries are immediate
    return {{"ok", true}};
  }
  if (cmd == "ptt") {
    std::lock_guard lk(mu_);
    ptt_requested_ = true;
    return {{"ok", true}};
  }
  if (cmd == "enroll") {
    if (!req.value("authenticated", false))
      return {{"ok", false}, {"error", "enrollment requires OS authentication (run voicectl enroll)"}};
    return run_on_pipeline([this] {
      if (!spk_) return json{{"ok", false}, {"error", "speaker model unavailable"}};
      if (sm_.state() == State::VERIFYING || sm_.state() == State::LISTENING || sm_.state() == State::CALIBRATING) {
        // Re-enrollment: leave the authorized state first (bumps the generation).
        sm_.apply(Event::ManualRequested);
        sm_.apply(Event::Unmute);
      }
      { std::lock_guard lk(mu_); enroll_requested_ = true; }
      if (sm_.state() != State::ENROLLING && sm_.state() != State::WAITING_FOR_AUDIO &&
          sm_.state() != State::CALIBRATING)
        return json{{"ok", false}, {"error", std::string("cannot enroll in state ") + to_string(sm_.state())}};
      profile_.reset();
      return json{{"ok", true}, {"utterances", cfg_.speaker.enrollment_utterances}};
    });
  }
  if (cmd == "mute")
    return run_on_pipeline([this] {
      { std::lock_guard lk(mu_); muted_ = true; }
      std::ofstream(state_dir() + "/muted") << "muted\n";
      if (audio_) audio_->stop();  // capture closed; recovery never re-opens it while muted
      sm_.apply(Event::Mute);
      return json{{"ok", true}, {"state", to_string(sm_.state())}};
    });
  if (cmd == "unmute")
    return run_on_pipeline([this] {
      { std::lock_guard lk(mu_); muted_ = false; }
      ::unlink((state_dir() + "/muted").c_str());
      if (sm_.state() == State::MANUAL_MODE) {
        sm_.apply(Event::Unmute);
        if (audio_) audio_->stop();
        start_audio();
      }
      return json{{"ok", true}, {"state", to_string(sm_.state())}};
    });
  if (cmd == "recover")
    return run_on_pipeline([this] {
      bool muted;
      { std::lock_guard lk(mu_); muted = muted_; }
      if (muted) return json{{"ok", false}, {"error", "microphone is muted; run voicectl unmute first"}};
      sm_.apply(Event::ComponentFailed);  // full recovery path: drop stale state, re-verify
      if (audio_) audio_->stop();
      start_audio();
      return json{{"ok", true}, {"state", to_string(sm_.state())}};
    });
  if (cmd == "manual")
    return run_on_pipeline([this] {
      sm_.apply(Event::ManualRequested);
      return json{{"ok", true}, {"state", to_string(sm_.state())}};
    });
  if (cmd == "text") {
    // Emergency text interaction: same parser, policy and dispatcher; source "text".
    const std::string t = req.value("text", "");
    return run_on_pipeline([this, t] {
      Latency lat;
      const size_t before = results_.size();
      process_command_text(t, -1.0f, "text", false, lat);
      return json{{"ok", true}, {"result", results_.size() > before ? results_.back() : json()}};
    });
  }
  return {{"ok", false}, {"error", "unknown command"}};
}

void VoiceDaemon::control_loop(int lfd) {
  while (!g_stop) {
    int c = UnixSeqpacket::accept_conn(lfd, 500);
    if (c < 0) continue;
    json req;
    auto peer = UnixSeqpacket::peer(c);
    if (peer && UnixSeqpacket::recv_json(c, req, 2000) == IoStatus::Ok) {
      json resp;
      try {
        resp = control(req, *peer);
      } catch (const std::exception& e) {
        resp = {{"ok", false}, {"error", e.what()}};
      }
      UnixSeqpacket::send_json(c, resp, 2000);
    }
    ::close(c);
  }
}

void VoiceDaemon::tui_loop() {
  termios old{}, raw{};
  tcgetattr(0, &old);
  raw = old;
  raw.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO));
  tcsetattr(0, TCSANOW, &raw);
  while (!g_stop) {
    json s = status_json();
    std::string out = "\x1b[H\x1b[2J";
    out += "VOICEOS " VOICEOS_VERSION "\n\n";
    out += std::format("Kernel:  Operational\nAudio:   {}\nASR:     {}{}\nSpeaker: {}\nSession: {}\nMode:    {}  [{}]\n",
                       s.contains("audio") && s["audio"]["connected"].get<bool>() ? "Connected" : "Not connected",
                       s["asr_engine"].get<std::string>(), s["asr_degraded"].get<bool>() ? " (fallback)" : "",
                       s["voice_authorized"].get<bool>() ? "Verified" : "Not verified",
                       session_active() ? "Authenticated" : "No active session",
                       s["state"].get<std::string>(), s["muted"].get<bool>() ? "MIC OFF" : "MIC ON");
    out += std::format("\nRecognized speech:\n> {}\n\nParsed intent:\n> {}\n\nExecution:\n> {}\n\nResult:\n> {}\n\nDispatch latency:\n> {}\n",
                       last_transcript_shown_, s["last_intent"].get<std::string>(), s["last_api"].get<std::string>(),
                       s["last_status"].get<std::string>(),
                       s["last_dispatch_ms"].get<double>() >= 0 ? std::format("{:.1f} ms", s["last_dispatch_ms"].get<double>()) : "-");
    if (!s["last_failure"].get<std::string>().empty()) out += "\nLast problem: " + s["last_failure"].get<std::string>() + "\n";
    out += "\nKeys: [space] push-to-talk  [m] mute/unmute  [r] retry verification  [q] quit\n"
           "Recovery: switch to another terminal (Ctrl+Alt+F2), log in, run `voicectl status` or `voicectl safe-mode`.\n";
    std::fwrite(out.data(), 1, out.size(), stdout);
    std::fflush(stdout);
    pollfd p{0, POLLIN, 0};
    if (::poll(&p, 1, 500) > 0) {
      char ch = 0;
      if (::read(0, &ch, 1) == 1) {
        PeerCred me{getpid(), getuid(), getgid()};
        if (ch == ' ') control({{"cmd", "ptt"}}, me);
        else if (ch == 'm') control({{"cmd", s["muted"].get<bool>() ? "unmute" : "mute"}}, me);
        else if (ch == 'r') control({{"cmd", "verify"}}, me);
        else if (ch == 'q') g_stop = true;
      }
    }
  }
  tcsetattr(0, TCSANOW, &old);
}

}  // namespace

int main(int argc, char** argv) {
  Options opt;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&] { if (i + 1 >= argc) std::exit(2); return std::string(argv[++i]); };
    if (a == "--config") opt.config = next();
    else if (a == "--wav") opt.wav = next();
    else if (a == "--fast") opt.wav_fast = true;
    else if (a == "--once") opt.once = true;
    else if (a == "--tui") opt.tui = true;
    else if (a == "--challenge-index") opt.challenge_index = std::stoi(next());
    else if (a == "--tts-wav-dir") opt.tts_wav_dir = next();
    else if (a == "--mode") opt.mode_override = next();
    else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
  }
  struct sigaction sa{};
  sa.sa_handler = on_signal;
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);
  signal(SIGPIPE, SIG_IGN);
  VoiceOSConfig cfg;
  try {
    cfg = load_config(opt.config);
  } catch (const std::exception& e) {
    // Missing or corrupt configuration must not take anything else down:
    // report and exit; systemd restarts with backoff, manual access is unaffected.
    logf(LogLevel::Error, "config", "{}", e.what());
    return 78;  // EX_CONFIG
  }
  set_log_level(cfg.log_level);
  // In the full-screen UI, informational log lines would scroll over the
  // screen; keep warnings and errors only (journald gets everything when
  // running as a service).
  if (opt.tui && isatty(2) && !std::getenv("JOURNAL_STREAM")) set_log_level("warning");
  VoiceDaemon d(std::move(cfg), opt);
  return d.run();
}
