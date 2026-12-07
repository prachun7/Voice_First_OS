// voice-recovery — recovery coordinator, independent of the ASR/voice process.
//
// systemd backend (default under a user manager): polls unit state over
// sd-bus. A unit in "failed" (including one that exhausted StartLimitBurst)
// is ResetFailed + Started again after a bounded backoff, so rate limiting can
// never permanently prevent recovery. A running voiced whose pipeline stopped
// making progress is restarted (systemd's watchdog normally does that first).
//
// process backend (--processes): supervises child processes directly; used
// where no systemd user manager exists (containers, tests).
//
// Never restarts voiced while the user has muted the microphone or enabled
// safe mode (flags in $XDG_STATE_HOME/voiceos).
//
//   voice-recovery --config DIR [--interval-ms 2000]
//   voice-recovery --config DIR --processes -- voice-dispatch --config C ;; voiced --config C ...
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <nlohmann/json.hpp>
#include <thread>

#include "voiceos/build_config.hpp"
#include "voiceos/common.hpp"
#include "voiceos/config.hpp"
#include "voiceos/ipc.hpp"
#include "voiceos/recovery.hpp"
#if VOICEOS_WITH_SYSTEMD
#include <systemd/sd-bus.h>
#include <systemd/sd-daemon.h>
#endif

using namespace voiceos;
using nlohmann::json;
extern char** environ;

namespace {
std::atomic<bool> g_stop{false};
void on_signal(int) { g_stop = true; }

bool user_disabled(const std::string& name) {
  if (name != "voiced") return false;
  const std::string d = state_dir();
  return access((d + "/muted").c_str(), F_OK) == 0 || access((d + "/disabled").c_str(), F_OK) == 0 ||
         kernel_cmdline_safe_mode();
}

// Health probe: progress counter must advance (or be recent).
bool healthy(const ComponentSpec& c) {
  if (c.health_socket.empty()) return true;
  auto r = ipc_call(c.health_socket, c.name == "voiced" ? json{{"cmd", "ping"}} : json{{"protocol_version", 1}, {"type", "ping"}},
                    c.health_timeout_ms);
  if (!r) return false;
  // Model loading legitimately makes no pipeline progress; it is bounded by
  // the unit's TimeoutStartSec (120 s) instead of the stall threshold.
  if (r->value("state", "") == "INITIALIZING") return (*r).value("progress_age_ms", 0.0) < 120000.0;
  if (r->contains("progress_age_ms")) return (*r)["progress_age_ms"].get<double>() < c.stall_ms;
  return true;
}

struct Supervised {
  ComponentSpec spec;
  Backoff backoff;
  pid_t pid = -1;
  int pidfd = -1;
  int64_t started_ns = 0;
  int restarts = 0;
  int unhealthy_streak = 0;
};

void log_event(const std::string& comp, const std::string& what, int attempt, int delay_ms) {
  logf(LogLevel::Notice, "recovery", "{}: {} (attempt {}, next delay {} ms)", comp, what, attempt, delay_ms);
}

// ------------------------------------------------------------- processes
int run_processes(std::vector<Supervised>& comps, int interval_ms) {
  auto start = [](Supervised& s) {
    std::vector<char*> argv;
    for (auto& a : s.spec.argv) argv.push_back(a.data());
    argv.push_back(nullptr);
    if (posix_spawnp(&s.pid, argv[0], nullptr, nullptr, argv.data(), environ) != 0) {
      s.pid = -1;
      return false;
    }
    s.pidfd = static_cast<int>(syscall(SYS_pidfd_open, s.pid, 0));
    s.started_ns = mono_ns();
    return true;
  };
  for (auto& c : comps) {
    if (user_disabled(c.spec.name)) continue;
    start(c);
    logf(LogLevel::Info, "recovery", "started {} (pid {})", c.spec.name, c.pid);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));  // dispatcher before voiced
  }
  while (!g_stop) {
    std::vector<pollfd> fds;
    for (auto& c : comps) if (c.pidfd >= 0) fds.push_back({c.pidfd, POLLIN, 0});
    ::poll(fds.data(), fds.size(), interval_ms);  // event-driven: wakes on child exit
    const int64_t now = mono_ns();
    for (auto& c : comps) {
      if (c.pid > 0) {
        int st = 0;
        if (waitpid(c.pid, &st, WNOHANG) == c.pid) {
          const std::string how = WIFSIGNALED(st) ? std::string("killed by signal ") + strsignal(WTERMSIG(st))
                                                  : "exited with status " + std::to_string(WEXITSTATUS(st));
          ::close(c.pidfd);
          c.pidfd = -1;
          c.pid = -1;
          // A component that ran long enough is considered recovered: reset backoff.
          if (now - c.started_ns > 60'000'000'000LL) c.backoff.reset();
          const int64_t due = c.backoff.fail(now);
          log_event(c.spec.name, how, c.backoff.attempts(), static_cast<int>((due - now) / 1'000'000));
        } else if (now - c.started_ns > 5'000'000'000LL && !healthy(c.spec)) {
          if (++c.unhealthy_streak >= 2) {
            log_event(c.spec.name, "not making progress: SIGKILL", c.backoff.attempts(), 0);
            if (c.pidfd >= 0) syscall(SYS_pidfd_send_signal, c.pidfd, SIGKILL, nullptr, 0);
            c.unhealthy_streak = 0;
          }
        } else {
          c.unhealthy_streak = 0;
        }
      }
      if (c.pid < 0 && !g_stop && c.backoff.due(now) && !user_disabled(c.spec.name)) {
        if (start(c)) {
          ++c.restarts;
          logf(LogLevel::Notice, "recovery", "restarted {} (pid {}, restart #{})", c.spec.name, c.pid, c.restarts);
        } else {
          c.backoff.fail(now);
        }
      }
    }
  }
  for (auto& c : comps)
    if (c.pid > 0) { kill(c.pid, SIGTERM); waitpid(c.pid, nullptr, 0); }
  return 0;
}

// ------------------------------------------------------------- systemd
#if VOICEOS_WITH_SYSTEMD
std::string unit_state(sd_bus* bus, const std::string& unit) {
  sd_bus_error e = SD_BUS_ERROR_NULL;
  sd_bus_message* m = nullptr;
  std::string state = "unknown";
  if (sd_bus_call_method(bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager",
                         "LoadUnit", &e, &m, "s", unit.c_str()) >= 0) {
    const char* path = nullptr;
    sd_bus_message_read(m, "o", &path);
    char* st = nullptr;
    if (path && sd_bus_get_property_string(bus, "org.freedesktop.systemd1", path, "org.freedesktop.systemd1.Unit",
                                           "ActiveState", &e, &st) >= 0) {
      state = st;
      free(st);
    }
  }
  sd_bus_message_unref(m);
  sd_bus_error_free(&e);
  return state;
}

bool unit_call(sd_bus* bus, const char* method, const std::string& unit) {
  sd_bus_error e = SD_BUS_ERROR_NULL;
  sd_bus_message* m = nullptr;
  int rc = std::strcmp(method, "ResetFailedUnit") == 0
               ? sd_bus_call_method(bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
                                    "org.freedesktop.systemd1.Manager", method, &e, &m, "s", unit.c_str())
               : sd_bus_call_method(bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
                                    "org.freedesktop.systemd1.Manager", method, &e, &m, "ss", unit.c_str(), "replace");
  if (rc < 0) logf(LogLevel::Warning, "recovery", "{} {}: {}", method, unit, e.message ? e.message : std::strerror(-rc));
  sd_bus_message_unref(m);
  sd_bus_error_free(&e);
  return rc >= 0;
}

int run_systemd(std::vector<Supervised>& comps, int interval_ms) {
  sd_bus* bus = nullptr;
  if (sd_bus_open_user(&bus) < 0) {
    logf(LogLevel::Error, "recovery", "no systemd user bus; use --processes");
    return 1;
  }
  sd_notify(0, "READY=1");
  while (!g_stop) {
    const int64_t now = mono_ns();
    for (auto& c : comps) {
      if (user_disabled(c.spec.name)) continue;
      const std::string st = unit_state(bus, c.spec.unit);
      if (st == "active") {
        if (!healthy(c.spec) && ++c.unhealthy_streak >= 3) {
          log_event(c.spec.name, "active but not making progress: restarting", c.backoff.attempts(), 0);
          unit_call(bus, "RestartUnit", c.spec.unit);
          c.unhealthy_streak = 0;
        } else if (healthy(c.spec)) {
          c.unhealthy_streak = 0;
          if (c.backoff.attempts() && now - c.started_ns > 60'000'000'000LL) c.backoff.reset();
        }
      } else if (st == "failed" || st == "inactive") {
        if (c.backoff.due(now)) {
          // ResetFailedUnit clears the start-rate-limit counter so that
          // StartLimitBurst never makes recovery permanent.
          unit_call(bus, "ResetFailedUnit", c.spec.unit);
          if (unit_call(bus, "StartUnit", c.spec.unit)) c.started_ns = now;
          const int64_t due = c.backoff.fail(now);
          log_event(c.spec.name, "unit " + st + ": reset-failed + start", c.backoff.attempts(),
                    static_cast<int>((due - now) / 1'000'000));
        }
      }
    }
    sd_notify(0, "WATCHDOG=1");
    for (int waited = 0; waited < interval_ms && !g_stop; waited += 100)
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  sd_bus_unref(bus);
  return 0;
}
#endif
}  // namespace

int main(int argc, char** argv) {
  std::string cfgdir = "/etc/voiceos";
  bool processes = false;
  int interval = 2000;
  std::vector<std::vector<std::string>> cmds;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--config" && i + 1 < argc) cfgdir = argv[++i];
    else if (a == "--interval-ms" && i + 1 < argc) interval = std::stoi(argv[++i]);
    else if (a == "--processes") processes = true;
    else if (a == "--") {
      cmds.emplace_back();
      for (++i; i < argc; ++i) {
        if (std::string(argv[i]) == ";;") { cmds.emplace_back(); continue; }
        cmds.back().push_back(argv[i]);
      }
    }
  }
  struct sigaction sa{};
  sa.sa_handler = on_signal;
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);
  VoiceOSConfig cfg;
  try {
    cfg = load_config(cfgdir);
  } catch (const std::exception& e) {
    // The coordinator must keep working even if the configuration is broken:
    // fall back to the documented default schedule.
    logf(LogLevel::Error, "recovery", "{}; using default backoff", e.what());
  }
  set_log_level(cfg.log_level);
  std::vector<Supervised> comps;
  auto add = [&](std::string name, std::string unit, std::vector<std::string> cmdline, std::string sock) {
    ComponentSpec s{name, unit, cmdline, sock, 3000, cfg.recovery.asr_stall_ms * 2};
    comps.push_back({s, Backoff(cfg.recovery.backoff_ms, cfg.recovery.max_backoff_ms)});
  };
  if (processes) {
    for (auto& c : cmds) {
      if (c.empty()) continue;
      const std::string base = c[0].substr(c[0].rfind('/') + 1);
      add(base, base + ".service", c, base == "voiced" ? control_socket_path() : base == "voice-dispatch" ? dispatcher_socket_path() : "");
    }
    return run_processes(comps, interval);
  }
#if VOICEOS_WITH_SYSTEMD
  add("voice-dispatch", "voice-dispatch.service", {}, dispatcher_socket_path());
  add("voiced", "voiced.service", {}, control_socket_path());
  return run_systemd(comps, interval);
#else
  std::fprintf(stderr, "built without systemd: use --processes\n");
  return 2;
#endif
}
