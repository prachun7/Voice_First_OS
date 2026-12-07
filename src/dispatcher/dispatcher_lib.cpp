#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>

#include "voiceos/build_config.hpp"
#include "voiceos/common.hpp"
#include "voiceos/dispatcher.hpp"

#if VOICEOS_WITH_SYSTEMD
#include <systemd/sd-bus.h>
#include <systemd/sd-login.h>
#endif

extern char** environ;

namespace voiceos {
using nlohmann::json;
namespace fs = std::filesystem;

// ------------------------------------------------------------ OperationLog
OperationLog::OperationLog(std::string path) : path_(std::move(path)) {
  std::map<std::string, json> open;
  {
    std::ifstream in(path_);
    for (std::string line; std::getline(in, line);) {
      auto j = json::parse(line, nullptr, false);
      if (j.is_discarded() || !j.contains("request_id")) continue;
      const std::string rid = j["request_id"];
      if (j.value("state", "") == "begin") open[rid] = j;
      else open.erase(rid);
    }
  }
  for (auto& [k, v] : open) uncertain_.push_back(v);
  // Bounded size: rotate when larger than 1 MiB (uncertain entries carried over).
  struct stat st{};
  if (::stat(path_.c_str(), &st) == 0 && st.st_size > (1 << 20)) {
    const std::string old = path_ + ".1";
    ::rename(path_.c_str(), old.c_str());
  }
  fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
  for (auto& u : uncertain_) {
    json carried = u;
    carried["state"] = "begin";
    const std::string s = carried.dump() + "\n";
    if (fd_ >= 0) write_full(fd_, s.data(), s.size());
  }
}

void OperationLog::begin(const std::string& rid, const std::string& op, const json& args) {
  if (fd_ < 0) return;
  // Arguments are recorded so an uncertain outcome can be inspected; they are
  // workspace-relative names, never raw speech.
  const std::string s = json{{"request_id", rid}, {"op", op}, {"args", args}, {"state", "begin"},
                             {"t_ns", mono_ns()}}.dump() + "\n";
  write_full(fd_, s.data(), s.size());
  ::fdatasync(fd_);
}

void OperationLog::end(const std::string& rid, const std::string& status) {
  if (fd_ < 0) return;
  const std::string s = json{{"request_id", rid}, {"state", "end"}, {"status", status}}.dump() + "\n";
  write_full(fd_, s.data(), s.size());
  ::fdatasync(fd_);
}

// -------------------------------------------------------------- Dispatcher
Dispatcher::Dispatcher(const VoiceOSConfig& cfg, DispatcherOptions opt)
    : cfg_(cfg), opt_(std::move(opt)),
      reg_(IntentRegistry::load(cfg.commands_path, cfg.policy.launch_allowlist)),
      ws_(std::make_unique<Workspace>(cfg.policy.workspace)),
      apps_(parse_allowlist(cfg.policy.launch_allowlist)),
      oplog_(std::make_unique<OperationLog>(state_dir() + "/dispatch-oplog.jsonl")) {
  for (auto& u : oplog_->uncertain())
    logf(LogLevel::Warning, "dispatch", "operation {} ({}) from a previous instance has an UNCERTAIN outcome",
         u.value("request_id", "?"), u.value("op", "?"));
  if (opt_.lab_binary.empty()) {
    char self[4096];
    ssize_t n = ::readlink("/proc/self/exe", self, sizeof self - 1);
    if (n > 0) opt_.lab_binary = (fs::path(std::string(self, static_cast<size_t>(n))).parent_path() / "voice-lab").string();
  }
}

json Dispatcher::handle(const json& msg, const PeerCred& peer) {
  const int64_t t_recv = mono_ns();  // CLOCK_MONOTONIC is system-wide: comparable with the daemon's t7
  std::lock_guard lk(mu_);
  auto error = [](const std::string& why, const std::string& rid = {}) {
    return json{{"protocol_version", kProtocolVersion}, {"type", "error"}, {"error", why}, {"request_id", rid}};
  };
  // Identity comes from SO_PEERCRED only. Payload claims are ignored.
  if (!opt_.allow_any_peer_uid && peer.uid != ::getuid()) return error("peer uid not authorized");
  if (!msg.is_object() || msg.value("protocol_version", 0) != kProtocolVersion) return error("unsupported protocol");
  const std::string type = msg.value("type", "");

  if (type == "ping")
    return {{"protocol_version", kProtocolVersion}, {"type", "pong"}, {"generation", generation_},
            {"pid", ::getpid()}};
  if (type == "status")
    return {{"protocol_version", kProtocolVersion}, {"type", "status"}, {"generation", generation_},
            {"workspace", ws_->root()}, {"uncertain", oplog_->uncertain()}};
  if (type == "generation") {
    // Only increases: an old (crashed) daemon instance cannot roll it back.
    const uint64_t g = msg.value("generation", uint64_t{0});
    if (g > generation_) generation_ = g;
    return {{"protocol_version", kProtocolVersion}, {"type", "generation"}, {"generation", generation_}};
  }
  if (type != "command" || !msg.contains("command")) return error("unknown message type");

  const json& w = msg["command"];
  const std::string rid = w.value("request_id", "");
  if (std::string why = reg_.validate(w); !why.empty()) return error("schema: " + why, rid);
  if (!dup_.insert(rid)) return error("duplicate request_id (replay rejected)", rid);
  const std::string source = w["source"];
  const uint64_t gen = w["session_generation"];
  if ((source == "voice" || source == "lab") && gen != generation_)
    return error("stale session generation " + std::to_string(gen) + " != " + std::to_string(generation_), rid);

  const IntentDef* def = reg_.find(w["intent"]);
  Command c;
  c.request_id = rid;
  c.intent = def->intent;
  c.op = def->op;
  c.level = def->level;
  c.arguments = w.value("arguments", json::object());
  c.source = source;
  c.session_generation = gen;
  const bool confirmed = w.value("confirmed", false);

  OpResult r;
  r.request_id = rid;
  r.operation = c.op;
  int64_t t_begin = 0, t_end = 0;
  if (c.op.rfind("control.", 0) == 0) {
    r.status = "DENIED";
    r.error = "control intents are handled by the daemon";
  } else if (c.level == 3 && source != "cli" && !cfg_.policy.allow_voice_level3) {
    r.status = "DENIED";
    r.error = "administrative operations require voicectl and polkit authorization";
  } else if (c.level >= 2 && !confirmed) {
    r.status = "DENIED";
    r.error = "level " + std::to_string(c.level) + " operation requires confirmation";
  } else if (opt_.dry_run) {
    r.status = "DRY_RUN";
    r.return_value = 0;
    r.data = {{"would_execute", c.op}, {"arguments", c.arguments}};
  } else {
    const bool mutating = c.level >= 1 && c.op.rfind("lab.", 0) != 0;
    if (mutating) oplog_->begin(rid, c.op, c.arguments);
    if (opt_.trace_markers) marker("BEGIN " + rid + " " + c.op);
    t_begin = mono_ns();
    r = execute(c, w);
    t_end = mono_ns();
    if (opt_.trace_markers) marker("END " + rid);
    r.request_id = rid;
    if (mutating) oplog_->end(rid, r.status);
  }
  logf(LogLevel::Info, "dispatch", "{} {} -> {} ({:.1f} us){}", rid.substr(0, 8), c.op, r.status, r.duration_us,
       r.error.empty() ? "" : " " + r.error);
  return {{"protocol_version", kProtocolVersion}, {"type", "result"}, {"request_id", rid}, {"result", r.to_json()},
          {"feedback", r.status == "SUCCESS" ? reg_.render_feedback(c) : r.error},
          {"t_recv_ns", t_recv}, {"t_op_begin_ns", t_begin}, {"t_op_end_ns", t_end}};
}

void Dispatcher::marker(const std::string& what) {
  // One write(2) to /dev/null that strace shows verbatim; voice-trace uses it
  // to attribute the system calls in between to the request.
  if (marker_fd_ < 0) marker_fd_ = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
  const std::string m = "VOICEOS-DISPATCH " + what + "\n";
  if (marker_fd_ >= 0) (void)!::write(marker_fd_, m.data(), m.size());
}

OpResult Dispatcher::execute(const Command& c, const json&) {
  const json& a = c.arguments;
  auto s = [&](const char* k) { return a.at(k).get<std::string>(); };
  const auto& p = cfg_.policy;
  if (c.op == "sys.uname") return op_uname();
  if (c.op == "sys.sysinfo") return op_sysinfo();
  if (c.op == "sys.cpuinfo") return op_cpuinfo();
  if (c.op == "sys.ids") return op_ids();
  if (c.op == "sys.uptime") return op_uptime();
  if (c.op == "proc.self") return op_self_pid();
  if (c.op == "proc.list") return op_list_processes();
  if (c.op == "fs.list") return ws_->list(a.contains("name") ? s("name") : "");
  if (c.op == "fs.mkdir") return ws_->mkdir(s("name"));
  if (c.op == "fs.create") return ws_->create(s("name"));
  if (c.op == "fs.read") return ws_->read(s("name"), static_cast<size_t>(p.max_read_bytes));
  if (c.op == "fs.stat") return ws_->stat(s("name"));
  if (c.op == "fs.append") return ws_->write(s("name"), s("text"), true, static_cast<size_t>(p.max_write_bytes));
  if (c.op == "fs.write") return ws_->write(s("name"), s("text"), false, static_cast<size_t>(p.max_write_bytes));
  if (c.op == "fs.rename") return ws_->rename(s("from"), s("to"));
  if (c.op == "fs.unlink") return ws_->unlink(s("name"), false);
  if (c.op == "fs.rmdir") return ws_->unlink(s("name"), true);
  if (c.op == "fs.statfs") return ws_->statfs();
  if (c.op == "proc.spawn" || c.op == "proc.stop") {
    for (const auto& app : apps_)
      if (app.name == s("app")) return c.op == "proc.spawn" ? op_spawn_app(app) : op_stop_app(app);
    OpResult r;
    r.operation = c.op;
    r.error = "application not allowlisted";
    r.status = "DENIED";
    return r;
  }
  if (c.op.rfind("power.", 0) == 0) return power(c.op, c.source == "cli");
  if (c.op.rfind("lab.", 0) == 0) return run_lab(c);
  OpResult r;
  r.operation = c.op;
  r.error = "operation not implemented";
  return r;
}

OpResult Dispatcher::run_lab(const Command& c) {
  OpResult r;
  r.operation = c.op;
  r.api = "posix_spawn(voice-lab)";
  const int64_t t0 = mono_ns();
  const std::string test = c.op.substr(4);
  const std::string lab_ws = ws_->root() + "/.lab";
  std::vector<std::string> args;
  std::string trace_file;
  if (opt_.lab_trace) {
    const std::string dir = opt_.trace_dir.empty() ? state_dir() + "/traces" : opt_.trace_dir;
    ::mkdir(dir.c_str(), 0700);
    trace_file = dir + "/" + c.request_id + ".strace";
    args = {"/usr/bin/strace", "-f", "-ttt", "-T", "-o", trace_file, "--"};
  }
  for (const auto& x : {opt_.lab_binary, std::string("--test"), test, std::string("--request-id"), c.request_id,
                        std::string("--workspace"), lab_ws, std::string("--json")})
    args.push_back(x);
  std::vector<char*> argv;
  for (auto& x : args) argv.push_back(x.data());
  argv.push_back(nullptr);

  int pipefd[2];
  if (::pipe2(pipefd, O_CLOEXEC) != 0) {
    r.error = std::strerror(errno);
    return r;
  }
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_adddup2(&fa, pipefd[1], 1);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  pid_t pid = -1;
  int rc = ::posix_spawn(&pid, argv[0], &fa, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  ::close(pipefd[1]);
  if (rc != 0) {
    ::close(pipefd[0]);
    r.error_number = rc;
    r.error = std::string("spawn voice-lab: ") + std::strerror(rc);
    return r;
  }
  std::string out;
  char buf[4096];
  const int64_t deadline = mono_ns() + 15'000'000'000LL;
  bool timed_out = false;
  for (;;) {
    const int64_t left_ms = (deadline - mono_ns()) / 1'000'000;
    if (left_ms <= 0) { timed_out = true; break; }
    pollfd pf{pipefd[0], POLLIN, 0};
    int pr = ::poll(&pf, 1, static_cast<int>(left_ms));
    if (pr < 0 && errno == EINTR) continue;
    if (pr <= 0) { timed_out = pr == 0; break; }
    ssize_t n = ::read(pipefd[0], buf, sizeof buf);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    if (out.size() < kMaxMessage) out.append(buf, static_cast<size_t>(n));
  }
  ::close(pipefd[0]);
  if (timed_out) ::kill(pid, SIGKILL);
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  r.duration_us = ns_to_us(mono_ns() - t0);
  auto j = json::parse(out, nullptr, false);
  if (timed_out || j.is_discarded()) {
    r.error = timed_out ? "voice-lab timed out" : "voice-lab produced no valid JSON";
    return r;
  }
  r.status = j.value("status", "ERROR");
  r.return_value = j.value("return_value", -1L);
  r.error_number = j.value("errno", 0);
  r.api = j.value("api", r.api);
  r.data = j;
  if (!trace_file.empty()) r.data["trace_file"] = trace_file;
  return r;
}

OpResult Dispatcher::power(const std::string& op, bool interactive) {
  OpResult r;
  r.operation = op;
#if VOICEOS_WITH_SYSTEMD
  const int64_t t0 = mono_ns();
  sd_bus* bus = nullptr;
  sd_bus_error e = SD_BUS_ERROR_NULL;
  int rc = sd_bus_open_system(&bus);
  if (rc < 0) {
    r.error_number = -rc;
    r.error = std::string("system bus unavailable: ") + std::strerror(-rc);
    return r;
  }
  if (op == "power.lock") {
    // Lock the caller's own active sessions (no privileges needed for own sessions).
    r.api = "org.freedesktop.login1.Session.Lock";
    char** sessions = nullptr;
    int n = sd_uid_get_sessions(::getuid(), 1, &sessions);
    int locked = 0;
    for (int i = 0; i < n; ++i) {
      sd_bus_message* reply = nullptr;
      if (sd_bus_call_method(bus, "org.freedesktop.login1", "/org/freedesktop/login1",
                             "org.freedesktop.login1.Manager", "LockSession", &e, &reply, "s", sessions[i]) >= 0)
        ++locked;
      sd_bus_message_unref(reply);
      free(sessions[i]);
    }
    free(sessions);
    r.status = locked > 0 ? "SUCCESS" : "ERROR";
    r.return_value = locked;
    if (!locked) r.error = e.message ? e.message : "no active session to lock";
  } else {
    const char* method = op == "power.poweroff" ? "PowerOff" : op == "power.reboot" ? "Reboot" : "Suspend";
    r.api = std::string("org.freedesktop.login1.Manager.") + method;
    sd_bus_message* reply = nullptr;
    // interactive=true lets polkit ask for authentication; logind and polkit,
    // not VoiceOS, decide whether the caller is authorized.
    rc = sd_bus_call_method(bus, "org.freedesktop.login1", "/org/freedesktop/login1",
                            "org.freedesktop.login1.Manager", method, &e, &reply, "b", interactive ? 1 : 0);
    sd_bus_message_unref(reply);
    if (rc < 0) {
      r.error_number = -rc;
      r.error = e.message ? e.message : std::strerror(-rc);
    } else {
      r.status = "SUCCESS";
      r.return_value = 0;
    }
  }
  sd_bus_error_free(&e);
  sd_bus_unref(bus);
  r.duration_us = ns_to_us(mono_ns() - t0);
#else
  (void)interactive;
  r.error = "built without systemd support";
#endif
  return r;
}

}  // namespace voiceos
