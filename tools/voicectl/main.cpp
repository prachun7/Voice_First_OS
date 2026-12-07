// voicectl — manual control of VoiceOS. Works without speech recognition and
// without voiced running (commands that need voiced say so).
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>

#include "voiceos/asr.hpp"
#include "voiceos/audio.hpp"
#include "voiceos/common.hpp"
#include "voiceos/config.hpp"
#include "voiceos/enrollment.hpp"
#include "voiceos/integrity.hpp"
#include "voiceos/intent.hpp"
#include "voiceos/ipc.hpp"
#include "voiceos/speaker.hpp"

using namespace voiceos;
using nlohmann::json;
namespace fs = std::filesystem;
extern char** environ;

namespace {

int run(std::vector<std::string> args) {
  std::vector<char*> argv;
  for (auto& a : args) argv.push_back(a.data());
  argv.push_back(nullptr);
  pid_t pid;
  if (posix_spawnp(&pid, argv[0], nullptr, nullptr, argv.data(), environ) != 0) {
    std::fprintf(stderr, "cannot run %s\n", argv[0]);
    return 127;
  }
  int st = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

std::optional<json> daemon(const json& req, int timeout_ms = 5000) {
  std::string err;
  auto r = ipc_call(control_socket_path(), req, timeout_ms, &err);
  if (!r) std::fprintf(stderr, "voiced is not reachable (%s).\n  The OS is unaffected. Start it with: voicectl start\n", err.c_str());
  return r;
}

void print_status(const json& s) {
  auto b = [](bool v) { return v ? "yes" : "no"; };
  std::printf("State          : %s (generation %llu)\n", s.value("state", "?").c_str(),
              static_cast<unsigned long long>(s.value("generation", 0ull)));
  std::printf("Voice enabled  : %s\n", b(s.value("voice_authorized", false)));
  std::printf("Microphone     : %s\n", s.value("muted", false) ? "MUTED (voice disabled)" : "on");
  std::printf("Mode           : %s%s%s\n", s.value("mode", "").c_str(), s.value("paused", false) ? " (paused)" : "",
              s.value("dictation", false) ? " (dictation)" : "");
  std::printf("ASR engine     : %s%s\n", s.value("asr_engine", "").c_str(), s.value("asr_degraded", false) ? " [fallback]" : "");
  std::printf("Speaker profile: %s%s\n", b(s.value("speaker_profile", false)),
              s.value("profile_error", "").empty() ? "" : (" (" + s.value("profile_error", "") + ")").c_str());
  if (s.contains("audio")) {
    auto& a = s["audio"];
    std::printf("Audio          : %s, connected=%s, %d Hz, frames=%llu dropped=%llu xruns=%llu reconnects=%llu\n",
                a.value("backend", "").c_str(), b(a.value("connected", false)), a.value("hw_rate", 0),
                static_cast<unsigned long long>(a.value("frames", 0ull)), static_cast<unsigned long long>(a.value("dropped", 0ull)),
                static_cast<unsigned long long>(a.value("xruns", 0ull)), static_cast<unsigned long long>(a.value("reconnects", 0ull)));
  }
  std::printf("Noise floor    : %.1f dBFS\n", s.value("noise_floor_dbfs", 0.0));
  std::printf("TTS            : %s\n", b(s.value("tts", false)));
  if (!s.value("challenge", "").empty()) std::printf("Challenge      : \"%s\" (failures: %d)\n", s.value("challenge", "").c_str(), s.value("challenge_failures", 0));
  if (!s.value("last_failure", "").empty()) std::printf("Last problem   : %s\n", s.value("last_failure", "").c_str());
  if (!s.value("last_intent", "").empty())
    std::printf("Last command   : %s via %s -> %s (dispatch latency %.1f ms)\n", s.value("last_intent", "").c_str(),
                s.value("last_api", "").c_str(), s.value("last_status", "").c_str(), s.value("last_dispatch_ms", -1.0));
}

std::string enroll_auth_check(const VoiceOSConfig& cfg) {
  // First enrollment requires an independent OS credential: polkit asks for
  // the user's password (action org.voiceos.enroll, auth_self).
  if (cfg.dev_mode) {
    std::fprintf(stderr, "WARNING: general.dev_mode = true — enrollment authentication skipped (tests only)\n");
    return "";
  }
  if (access("/usr/bin/pkcheck", X_OK) == 0) {
    const std::string pid = std::to_string(getpid());
    int rc = run({"/usr/bin/pkcheck", "--action-id", "org.voiceos.enroll", "--process", pid, "--allow-user-interaction"});
    return rc == 0 ? "" : "polkit authorization for org.voiceos.enroll was denied";
  }
  return "pkcheck (polkit) not available: cannot authenticate enrollment";
}

int enroll_offline(const VoiceOSConfig& cfg, const std::vector<std::pair<std::string, std::string>>& items,
                   const std::pair<std::string, std::string>& heldout) {
  // Enrollment from WAV files (VMs without microphone, tests). Same checks as live.
  SpeakerEmbedder emb(cfg.speaker);
  if (!emb.init()) { std::fprintf(stderr, "%s\n", emb.error().c_str()); return 1; }
  auto asr = make_recognizer(cfg.asr.engine, cfg.asr, "");
  if (!asr || !asr->init()) { std::fprintf(stderr, "ASR unavailable\n"); return 1; }
  std::vector<std::string> phrases;
  for (auto& [w, p] : items) phrases.push_back(p);
  phrases.push_back(heldout.second);
  const char* u = std::getenv("USER");
  EnrollmentSession s(emb, cfg.speaker, u ? u : std::to_string(getuid()), getuid(), phrases,
                      sha256_file(cfg.speaker.model), cfg.bootstrap.min_transcript_similarity, 0, /*shuffle=*/false);
  // The session shuffles phrases; match each prompt to the file that says it.
  auto transcribe = [&](const std::vector<float>& x) {
    asr->reset();
    std::string text;
    for (size_t i = 0; i < x.size(); i += 320) {
      asr->accept(x.data() + i, std::min<size_t>(320, x.size() - i));
      asr->decode();
      if (asr->endpoint()) { auto r = asr->take_endpoint(); if (!r.text.empty()) text += (text.empty() ? "" : " ") + r.text; }
    }
    auto r = asr->finalize();
    if (!r.text.empty()) text += (text.empty() ? "" : " ") + r.text;
    return text;
  };
  std::map<std::string, std::string> wav_for;
  for (auto& [w, p] : items) wav_for[normalize_transcript(p)] = w;
  wav_for[normalize_transcript(heldout.second)] = heldout.first;
  int guard = 0;
  while (s.collecting() && guard++ < 50) {
    const std::string want = normalize_transcript(s.prompt());
    if (!wav_for.count(want)) { std::fprintf(stderr, "no recording for prompt '%s'\n", want.c_str()); return 1; }
    if (wav_for[want] == heldout.first) { std::fprintf(stderr, "held-out recording would be used for enrollment; provide more --wav\n"); return 1; }
    auto x = read_wav_16k_mono(wav_for[want]);
    std::string t = transcribe(x);
    auto c = s.submit(x, t, -70.0);
    std::printf("  [%d/%d] \"%s\" -> heard \"%s\": %s\n", s.collected(), cfg.speaker.enrollment_utterances, want.c_str(),
                t.c_str(), c.reason.c_str());
    if (!c.accepted) return 1;
  }
  auto hx = read_wav_16k_mono(heldout.first);
  std::string why;
  auto p = s.finish(hx, transcribe(hx), cfg.speaker.threshold, why);
  std::printf("%s: %s\n", p ? "ENROLLED" : "FAILED", why.c_str());
  if (p) std::printf("profile: %s (0600, embeddings only, no audio)\n", profile_path(cfg.speaker, getuid()).c_str());
  return p ? 0 : 1;
}

void usage() {
  std::puts(
      "usage: voicectl [--config DIR] COMMAND\n"
      "  status | health        state of the voice subsystem\n"
      "  devices                list capture devices and supported rates\n"
      "  calibrate              recalibrate the microphone (re-runs verification)\n"
      "  enroll [--wav F=PHRASE ... --heldout F=PHRASE]   enroll your voice (polkit authentication)\n"
      "  delete-profile         delete your speaker profile\n"
      "  verify                 retry the voice challenge now\n"
      "  start | stop | restart systemd user units of VoiceOS\n"
      "  mute | unmute          disable / enable the microphone (persists; recovery never unmutes)\n"
      "  recover                drop stale state, restart audio, require re-verification\n"
      "  say TEXT               emergency typed command (same grammar, policy and dispatcher)\n"
      "  ptt                    push-to-talk: capture one command now\n"
      "  power off|reboot|suspend|lock   via systemd-logind (polkit decides)\n"
      "  logs                   recent journal entries\n"
      "  models                 verify model checksums\n"
      "  benchmark              micro benchmarks against the running dispatcher\n"
      "  safe-mode [on|off]     disable/enable voice activation persistently; boot option voiceos.safe_mode=1");
}

}  // namespace

int real_main(int argc, char** argv) {
  std::string cfgdir = std::getenv("VOICEOS_CONFIG") ? std::getenv("VOICEOS_CONFIG") : "/etc/voiceos";
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--config" && i + 1 < argc) cfgdir = argv[++i];
    else args.push_back(a);
  }
  if (args.empty() || args[0] == "help" || args[0] == "--help") { usage(); return args.empty() ? 2 : 0; }
  const std::string cmd = args[0];
  VoiceOSConfig cfg;
  try {
    cfg = load_config(cfgdir);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "configuration error: %s\n", e.what());
    if (cmd != "start" && cmd != "stop" && cmd != "restart" && cmd != "logs" && cmd != "safe-mode") return 1;
  }
  set_log_level("warning");
  const std::vector<std::string> units = {"voice-dispatch.service", "voiced.service", "voice-recovery.service"};

  if (cmd == "status" || cmd == "health") {
    auto r = daemon({{"cmd", "status"}});
    if (!r) {
      run({"systemctl", "--user", "--no-pager", "status", "voiced.service"});
      return 1;
    }
    print_status((*r)["status"]);
    if (cmd == "health") {
      auto p = daemon({{"cmd", "ping"}});
      std::printf("Pipeline       : progress=%llu, last progress %.0f ms ago\n",
                  static_cast<unsigned long long>(p ? (*p).value("progress", 0ull) : 0ull), p ? (*p).value("progress_age_ms", -1.0) : -1.0);
      std::string err;
      auto d = ipc_call(dispatcher_socket_path(), {{"protocol_version", 1}, {"type", "status"}}, 2000, &err);
      std::printf("Dispatcher     : %s\n", d ? ("ok, generation " + std::to_string((*d).value("generation", 0ull))).c_str() : ("unreachable: " + err).c_str());
      if (d && !(*d)["uncertain"].empty())
        std::printf("UNCERTAIN ops  : %s\n", (*d)["uncertain"].dump().c_str());
    }
    return 0;
  }
  if (cmd == "devices") {
    auto devs = enumerate_capture_devices();
    if (devs.empty()) std::puts("no ALSA capture devices found (in a VM, use audio.backend = \"wav\")");
    for (auto& d : devs) {
      std::printf("%-28s %s\n", d.name.c_str(), d.usable ? "" : "(not openable now — in use or unavailable)");
      if (!d.description.empty()) std::printf("    %s\n", d.description.c_str());
      if (d.usable) {
        std::printf("    channels %u-%u, rates:", d.min_channels, d.max_channels);
        for (auto r : d.rates) std::printf(" %u", r);
        std::printf("\n");
      }
    }
    return 0;
  }
  if (cmd == "enroll") {
    if (std::string e = enroll_auth_check(cfg); !e.empty()) { std::fprintf(stderr, "%s\n", e.c_str()); return 1; }
    std::vector<std::pair<std::string, std::string>> items;
    std::pair<std::string, std::string> held;
    for (size_t i = 1; i + 1 < args.size(); i += 2) {
      auto eq = args[i + 1].find('=');
      if (eq == std::string::npos) { std::fprintf(stderr, "expected FILE=PHRASE\n"); return 2; }
      auto item = std::make_pair(args[i + 1].substr(0, eq), args[i + 1].substr(eq + 1));
      if (args[i] == "--wav") items.push_back(item);
      else if (args[i] == "--heldout") held = item;
    }
    if (!items.empty()) {
      if (held.first.empty()) { std::fprintf(stderr, "--heldout FILE=PHRASE is required\n"); return 2; }
      cfg.speaker.enrollment_utterances = static_cast<int>(items.size());
      int rc = enroll_offline(cfg, items, held);
      if (rc == 0) daemon({{"cmd", "recover"}}, 3000);  // voiced reloads the profile and re-verifies
      return rc;
    }
    auto r = daemon({{"cmd", "enroll"}, {"authenticated", true}}, 20000);
    if (!r) return 1;
    if (!(*r).value("ok", false)) { std::fprintf(stderr, "%s\n", (*r).value("error", "").c_str()); return 1; }
    std::printf("Enrollment started: follow the spoken and displayed prompts (%d phrases + 1 check).\n",
                (*r).value("utterances", 0));
    return 0;
  }
  if (cmd == "delete-profile") {
    const bool ok = delete_profile(cfg.speaker, getuid());
    std::puts(ok ? "speaker profile deleted; voice control requires re-enrollment" : "no profile to delete");
    daemon({{"cmd", "recover"}}, 3000);
    return ok ? 0 : 1;
  }
  if (cmd == "verify" || cmd == "ptt" || cmd == "recover" || cmd == "calibrate") {
    auto r = daemon({{"cmd", cmd == "calibrate" ? "recover" : cmd}}, 20000);
    if (!r) return 1;
    std::puts((*r).dump().c_str());
    return (*r).value("ok", false) ? 0 : 1;
  }
  if (cmd == "mute" || cmd == "unmute") {
    const std::string flag = state_dir() + "/muted";
    if (cmd == "mute") std::ofstream(flag) << "muted by voicectl\n";
    else ::unlink(flag.c_str());
    auto r = daemon({{"cmd", cmd}}, 10000);
    std::printf("microphone %s%s\n", cmd == "mute" ? "muted" : "unmuted", r ? "" : " (takes effect when voiced starts)");
    return 0;
  }
  if (cmd == "say") {
    std::string text;
    for (size_t i = 1; i < args.size(); ++i) text += (i > 1 ? " " : "") + args[i];
    auto r = daemon({{"cmd", "text"}, {"text", text}}, 30000);
    if (!r) return 1;
    std::puts((*r)["result"].dump(2).c_str());
    return 0;
  }
  if (cmd == "start" || cmd == "stop" || cmd == "restart") {
    std::vector<std::string> a = {"systemctl", "--user", cmd};
    if (cmd == "start" || cmd == "restart") a.push_back("voiceos.target");
    for (auto& u : units) a.push_back(u);
    if (cmd == "start") run({"systemctl", "--user", "reset-failed", "voiced.service", "voice-dispatch.service"});
    return run(a);
  }
  if (cmd == "logs") {
    return run({"journalctl", "--user", "--no-pager", "-n", "200", "-u", "voiced.service", "-u", "voice-dispatch.service",
                "-u", "voice-recovery.service"});
  }
  if (cmd == "models") {
    std::vector<std::string> files = model_files_for(cfg.asr.model_dir, cfg.asr.int8);
    for (auto& f : model_files_for(cfg.wake.model_dir, true)) files.push_back(f);
    files.push_back(cfg.speaker.model);
    files.push_back(cfg.model_root + "/vad/silero_vad.onnx");
    auto r = verify_models(cfg.model_root + "/manifest.json", cfg.model_root, files);
    for (auto& f : r.checked) {
      bool bad = false;
      for (auto& x : r.failures) bad |= x.rfind(f, 0) == 0;
      std::printf("%-6s %s\n", bad ? "FAIL" : "OK", f.c_str());
    }
    for (auto& f : r.failures) std::printf("  %s\n", f.c_str());
    std::printf("%s (%.2f s)\n", r.ok ? "all model checksums verified" : "MODEL VERIFICATION FAILED", r.seconds);
    return r.ok ? 0 : 1;
  }
  if (cmd == "benchmark") {
    char self[4096];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
    std::string bench = n > 0 ? (fs::path(std::string(self, static_cast<size_t>(n))).parent_path() / "voice-bench").string() : "voice-bench";
    if (!fs::exists(bench)) bench = "voice-bench";
    return run({bench, "micro", "--config", cfgdir, "--iterations", "2000", "--dispatcher", dispatcher_socket_path()});
  }
  if (cmd == "power" && args.size() >= 2) {
    static const std::map<std::string, std::string> intents = {
        {"off", "SHUTDOWN"}, {"reboot", "RESTART"}, {"suspend", "SUSPEND"}, {"lock", "LOCK_SESSION"}};
    auto it = intents.find(args[1]);
    if (it == intents.end()) { usage(); return 2; }
    if (args[1] != "lock") {
      std::printf("Type 'yes' to %s the system: ", args[1].c_str());
      std::string answer;
      std::getline(std::cin, answer);
      if (answer != "yes") { std::puts("cancelled"); return 1; }
    }
    Command c;
    c.request_id = new_request_id();
    c.intent = it->second;
    c.source = "cli";
    json wire = c.to_json();
    wire["confirmed"] = true;
    std::string err;
    auto r = ipc_call(dispatcher_socket_path(), {{"protocol_version", 1}, {"type", "command"}, {"command", wire}}, 120000, &err);
    if (!r) {
      std::fprintf(stderr, "dispatcher unreachable (%s); use the standard tools: systemctl poweroff / reboot / suspend\n", err.c_str());
      return 1;
    }
    std::puts((*r).dump(2).c_str());
    return 0;
  }
  if (cmd == "safe-mode") {
    const std::string flag = state_dir() + "/disabled";
    if (args.size() >= 2 && args[1] == "on") {
      std::ofstream(flag) << "voice activation disabled by voicectl safe-mode on\n";
      run({"systemctl", "--user", "stop", "voiced.service"});
      std::puts("voice activation disabled persistently (voiced.service will not start). Undo: voicectl safe-mode off");
    } else if (args.size() >= 2 && args[1] == "off") {
      ::unlink(flag.c_str());
      std::puts("voice activation re-enabled. Start it with: voicectl start");
    } else {
      std::printf("safe mode (persistent flag %s): %s\n", flag.c_str(), access(flag.c_str(), F_OK) == 0 ? "ON" : "off");
      std::printf("kernel command line voiceos.safe_mode=1: %s\n", kernel_cmdline_safe_mode() ? "present" : "absent");
      std::puts("To boot without voice activation: choose \"VoiceOS (safe mode)\" in GRUB, or press 'e' at the\n"
                "GRUB menu and append voiceos.safe_mode=1 to the linux line. Normal login is unchanged.");
    }
    return 0;
  }
  usage();
  return 2;
}

int main(int argc, char** argv) {
  try {
    return real_main(argc, argv);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "voicectl: %s\n", e.what());
    return 1;
  }
}
