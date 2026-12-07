// Typed configuration loaded from config/*.toml. Unknown keys are rejected so
// that typos do not silently fall back to defaults.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace voiceos {

struct AudioConfig {
  std::string backend = "alsa";      // alsa | wav | pipewire (ALSA "pipewire" PCM)
  std::string device = "default";    // ALSA PCM name
  std::string wav_path;              // for backend = wav
  bool wav_realtime = true;          // pace WAV input at real time
  int frame_ms = 20;                 // 10 or 20
  int target_rate = 16000;
  int ring_frames = 512;             // power of two; 512 x 20 ms = 10.24 s
  int preroll_ms = 400;
  bool dc_removal = true;
  bool highpass = false;
  float highpass_hz = 80.0f;
  bool agc = false;
  float agc_target_dbfs = -20.0f;
  bool normalize = false;
  bool realtime_capture = false;     // request SCHED_FIFO for the capture thread only
  int realtime_priority = 10;
};

struct AsrConfig {
  std::string engine = "sherpa-streaming";  // sherpa-streaming | sherpa-command-spotter
  std::string model_dir;
  bool int8 = true;
  int num_threads = 2;
  std::string provider = "cpu";
  float rule1_min_trailing_silence = 1.2f;
  float rule2_min_trailing_silence = 0.6f;
  float rule3_min_utterance_length = 8.0f;
  float max_utterance_s = 8.0f;
  float min_confidence = 0.0f;   // engine-calibrated; see docs/models.md
  std::string decoding = "greedy_search";  // greedy_search | modified_beam_search
  int max_active_paths = 4;
  std::string hotwords_file;     // pre-tokenized command vocabulary (contextual biasing)
  float hotwords_score = 1.5f;
  int energy_endpoint_ms = 0;    // >0: also endpoint after this much silence (frame energy)
  std::string fallback_engine = "sherpa-command-spotter";
  std::string fallback_model_dir;
};

struct WakeConfig {
  bool enabled = true;
  std::string mode = "wakeword";  // wakeword | push_to_talk | continuous | disabled
  std::string phrase = "hey voice o s";
  std::string model_dir;
  std::string keywords_file;
  float threshold = 0.25f;
  float score = 1.0f;
  int command_window_ms = 6000;
};

struct SpeakerConfig {
  std::string model;
  int num_threads = 1;
  int enrollment_utterances = 6;
  float threshold = 0.0f;   // 0 = must be calibrated; daemon refuses to verify
  bool require_for_level1 = true;
  std::string profile_dir;  // default: state_dir()/speaker
};

struct BootstrapConfig {
  std::vector<std::string> challenge_phrases;
  float min_transcript_similarity = 0.75f;
  int manual_offer_after_failures = 3;
  bool require_logind_session = true;
};

struct PolicyConfig {
  std::string workspace = "~/VoiceOSWorkspace";
  int confirmation_timeout_ms = 8000;
  bool allow_voice_level3 = false;
  std::vector<std::string> launch_allowlist;  // "name=/abs/path"
  int max_read_bytes = 4096;
  int max_write_bytes = 65536;
  int rate_limit_per_minute = 30;
};

struct RecoveryConfig {
  std::vector<int> backoff_ms = {0, 2000, 4000, 8000, 15000, 30000};
  int max_backoff_ms = 30000;
  int asr_stall_ms = 5000;
  int watchdog_ms = 10000;
  int degraded_after_failures = 5;
};

struct TelemetryConfig {
  bool latency_csv = true;      // timings only, never text or audio
  bool record_audio = false;    // explicit opt-in experimental recording
  bool log_transcripts = false; // transcripts are sensitive; off by default
  int max_csv_bytes = 4 << 20;
};

struct VoiceOSConfig {
  std::string language = "en";
  std::string log_level = "info";
  bool tts = true;
  std::string tts_voice = "en-us";
  int tts_rate = 175;
  bool dev_mode = false;  // permits running without a logind session (tests only)
  AudioConfig audio;
  AsrConfig asr;
  WakeConfig wake;
  SpeakerConfig speaker;
  BootstrapConfig bootstrap;
  PolicyConfig policy;
  RecoveryConfig recovery;
  TelemetryConfig telemetry;
  std::string commands_path;
  std::string config_dir;
  std::string model_root;
};

// Loads voiceos.toml, audio.toml, policy.toml and recovery.toml from `dir`.
// Relative model paths are resolved against `model_root` (or [paths] model_root).
// Throws std::runtime_error with the file and key on any error.
VoiceOSConfig load_config(const std::string& dir);

// Expands a leading "~/" using $HOME.
std::string expand_home(const std::string& p);

}  // namespace voiceos
