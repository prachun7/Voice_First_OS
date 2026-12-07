// System information and allowlisted process operations.
#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <sstream>

#include "voiceos/common.hpp"
#include "voiceos/syscalls.hpp"

extern char** environ;

namespace voiceos {
using nlohmann::json;

namespace {
OpResult begin(const std::string& op, const std::string& api) {
  OpResult r;
  r.operation = op;
  r.api = api;
  return r;
}
OpResult& fail(OpResult& r, int err, const std::string& what) {
  r.status = "ERROR";
  r.error_number = err;
  r.error = what + ": " + std::strerror(err);
  return r;
}
struct Timer {
  OpResult& r;
  int64_t t0 = mono_ns();
  ~Timer() { r.duration_us = ns_to_us(mono_ns() - t0); }
};
std::string slurp(const std::string& p, size_t max = 1 << 16) {
  std::ifstream f(p);
  std::string s;
  s.resize(max);
  f.read(s.data(), static_cast<std::streamsize>(max));
  s.resize(static_cast<size_t>(f.gcount()));
  return s;
}
// Start time (field 22 of /proc/<pid>/stat), used to detect PID reuse.
long long proc_start_time(pid_t pid) {
  std::string s = slurp("/proc/" + std::to_string(pid) + "/stat", 4096);
  auto rp = s.rfind(')');
  if (rp == std::string::npos) return -1;
  std::istringstream in(s.substr(rp + 2));
  std::string tok;
  for (int field = 3; in >> tok; ++field)
    if (field == 22) return std::stoll(tok);
  return -1;
}
std::string exe_of(pid_t pid) {
  char buf[4096];
  ssize_t n = ::readlink(("/proc/" + std::to_string(pid) + "/exe").c_str(), buf, sizeof buf - 1);
  if (n < 0) return {};
  return std::string(buf, static_cast<size_t>(n));
}
}  // namespace

OpResult op_uname() {
  OpResult r = begin("sys.uname", "uname()");
  Timer t{r};
  struct utsname u{};
  if (::uname(&u) != 0) { fail(r, errno, "uname"); return r; }
  r.data = {{"sysname", u.sysname}, {"nodename", u.nodename}, {"release", u.release},
            {"version", u.version}, {"machine", u.machine}};
  r.status = "SUCCESS";
  r.return_value = 0;
  return r;
}

OpResult op_sysinfo() {
  OpResult r = begin("sys.sysinfo", "sysinfo()");
  Timer t{r};
  struct sysinfo s{};
  if (::sysinfo(&s) != 0) { fail(r, errno, "sysinfo"); return r; }
  const double unit = s.mem_unit;
  long long avail_kb = -1;
  std::istringstream mi(slurp("/proc/meminfo"));
  for (std::string k; mi >> k;) {
    long long v; std::string u;
    mi >> v >> u;
    if (k == "MemAvailable:") { avail_kb = v; break; }
  }
  r.data = {{"total_bytes", static_cast<double>(s.totalram) * unit},
            {"free_bytes", static_cast<double>(s.freeram) * unit},
            {"available_bytes", avail_kb >= 0 ? static_cast<double>(avail_kb) * 1024.0 : -1.0},
            {"swap_total_bytes", static_cast<double>(s.totalswap) * unit},
            {"processes", s.procs}, {"uptime_s", s.uptime},
            {"load1", static_cast<double>(s.loads[0]) / (1 << SI_LOAD_SHIFT)}};
  r.status = "SUCCESS";
  r.return_value = 0;
  return r;
}

OpResult op_cpuinfo() {
  OpResult r = begin("sys.cpuinfo", "sched_getaffinity() + /proc/cpuinfo");
  Timer t{r};
  cpu_set_t set;
  CPU_ZERO(&set);
  if (::sched_getaffinity(0, sizeof set, &set) != 0) { fail(r, errno, "sched_getaffinity"); return r; }
  std::string model;
  int logical = 0;
  std::istringstream in(slurp("/proc/cpuinfo", 1 << 20));
  for (std::string line; std::getline(in, line);) {
    if (line.rfind("processor", 0) == 0) ++logical;
    if (model.empty() && line.rfind("model name", 0) == 0) model = line.substr(line.find(':') + 2);
  }
  struct rusage ru{};
  ::getrusage(RUSAGE_SELF, &ru);
  r.data = {{"model", model}, {"logical_cpus", logical}, {"affinity_cpus", CPU_COUNT(&set)},
            {"online_cpus", ::sysconf(_SC_NPROCESSORS_ONLN)},
            {"self_maxrss_kb", ru.ru_maxrss}};
  r.status = "SUCCESS";
  r.return_value = 0;
  return r;
}

OpResult op_ids() {
  OpResult r = begin("sys.ids", "getuid() + getgid()");
  Timer t{r};
  const uid_t uid = ::getuid();
  const gid_t gid = ::getgid();
  passwd* pw = ::getpwuid(uid);
  r.data = {{"uid", uid}, {"gid", gid}, {"euid", ::geteuid()}, {"user", pw ? pw->pw_name : ""}};
  r.status = "SUCCESS";
  r.return_value = 0;
  return r;
}

OpResult op_uptime() {
  OpResult r = begin("sys.uptime", "clock_gettime(CLOCK_BOOTTIME)");
  Timer t{r};
  timespec ts{};
  if (::clock_gettime(CLOCK_BOOTTIME, &ts) != 0) { fail(r, errno, "clock_gettime"); return r; }
  r.data = {{"uptime_s", static_cast<double>(ts.tv_sec) + ts.tv_nsec / 1e9}};
  r.status = "SUCCESS";
  r.return_value = 0;
  return r;
}

OpResult op_self_pid() {
  OpResult r = begin("proc.self", "getpid() + getppid()");
  Timer t{r};
  r.data = {{"pid", ::getpid()}, {"ppid", ::getppid()}};
  r.status = "SUCCESS";
  r.return_value = ::getpid();
  return r;
}

OpResult op_list_processes(size_t max) {
  OpResult r = begin("proc.list", "openat(/proc) + getdents64()");
  Timer t{r};
  DIR* d = ::opendir("/proc");
  if (!d) { fail(r, errno, "opendir /proc"); return r; }
  struct Row { long pid; std::string comm; char state; uid_t uid; };
  std::vector<Row> rows;
  const uid_t me = ::getuid();
  while (dirent* e = ::readdir(d)) {
    if (!std::all_of(e->d_name, e->d_name + std::strlen(e->d_name), ::isdigit)) continue;
    const std::string base = std::string("/proc/") + e->d_name;
    std::string stat = slurp(base + "/stat", 1024);
    auto lp = stat.find('('), rp = stat.rfind(')');
    if (lp == std::string::npos || rp == std::string::npos || rp + 2 >= stat.size()) continue;
    struct stat st{};
    if (::stat(base.c_str(), &st) != 0) continue;  // process exited meanwhile
    rows.push_back({std::stol(e->d_name), stat.substr(lp + 1, rp - lp - 1), stat[rp + 2], st.st_uid});
  }
  ::closedir(d);
  std::sort(rows.begin(), rows.end(), [](auto& a, auto& b) { return a.pid < b.pid; });
  json arr = json::array();
  size_t mine = 0;
  for (auto& row : rows) {
    if (row.uid == me) ++mine;
    if (arr.size() < max) arr.push_back({{"pid", row.pid}, {"comm", row.comm}, {"state", std::string(1, row.state)}, {"own", row.uid == me}});
  }
  r.data = {{"total", rows.size()}, {"owned", mine}, {"processes", arr}, {"truncated", rows.size() > max}};
  r.status = "SUCCESS";
  r.return_value = static_cast<long>(rows.size());
  return r;
}

std::vector<AppEntry> parse_allowlist(const std::vector<std::string>& entries) {
  std::vector<AppEntry> out;
  for (const auto& e : entries) {
    auto eq = e.find('=');
    if (eq == std::string::npos || eq == 0 || e.size() <= eq + 1 || e[eq + 1] != '/') continue;
    out.push_back({e.substr(0, eq), e.substr(eq + 1)});
  }
  return out;
}

OpResult op_spawn_app(const AppEntry& app) {
  OpResult r = begin("proc.spawn", "posix_spawn()");
  Timer t{r};
  struct stat st{};
  if (::stat(app.path.c_str(), &st) != 0) { fail(r, errno, "stat " + app.path); return r; }
  if (!S_ISREG(st.st_mode) || !(st.st_mode & S_IXUSR)) { fail(r, EACCES, "not an executable file"); return r; }
  if (st.st_mode & S_IWOTH) { fail(r, EPERM, "executable is world-writable"); return r; }
  posix_spawn_file_actions_t fa;
  posix_spawnattr_t at;
  posix_spawn_file_actions_init(&fa);
  posix_spawnattr_init(&at);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
  sigset_t none;
  sigemptyset(&none);
  posix_spawnattr_setsigmask(&at, &none);
  posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID | POSIX_SPAWN_SETSIGMASK);
  // Fixed argv: the executable path only. No recognized text reaches argv.
  std::string path = app.path;
  char* argv[] = {path.data(), nullptr};
  pid_t pid = -1;
  int rc = ::posix_spawn(&pid, app.path.c_str(), &fa, &at, argv, environ);
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&at);
  if (rc != 0) { fail(r, rc, "posix_spawn"); return r; }
  r.status = "SUCCESS";
  r.return_value = pid;
  r.data = {{"app", app.name}, {"path", app.path}, {"pid", pid}};
  return r;
}

OpResult op_stop_app(const AppEntry& app) {
  OpResult r = begin("proc.stop", "pidfd_open() + pidfd_send_signal(SIGTERM)");
  Timer t{r};
  const uid_t me = ::getuid();
  json stopped = json::array();
  DIR* d = ::opendir("/proc");
  if (!d) { fail(r, errno, "opendir /proc"); return r; }
  while (dirent* e = ::readdir(d)) {
    if (!std::all_of(e->d_name, e->d_name + std::strlen(e->d_name), ::isdigit)) continue;
    const pid_t pid = static_cast<pid_t>(std::stol(e->d_name));
    if (pid == ::getpid()) continue;
    struct stat st{};
    if (::stat(("/proc/" + std::to_string(pid)).c_str(), &st) != 0 || st.st_uid != me) continue;
    std::string exe = exe_of(pid);
    if (exe != app.path && exe != app.path + " (deleted)") continue;
    const long long start = proc_start_time(pid);
    const int pfd = static_cast<int>(::syscall(SYS_pidfd_open, pid, 0));
    if (pfd < 0) continue;
    // Re-verify through the stable handle: same executable, same start time.
    if (exe_of(pid) == exe && proc_start_time(pid) == start) {
      if (::syscall(SYS_pidfd_send_signal, pfd, SIGTERM, nullptr, 0) == 0) stopped.push_back(pid);
    }
    ::close(pfd);
  }
  ::closedir(d);
  r.data = {{"app", app.name}, {"stopped_pids", stopped}};
  if (stopped.empty()) {
    r.status = "ERROR";
    r.error_number = ESRCH;
    r.error = "no running " + app.name + " owned by you";
    return r;
  }
  r.status = "SUCCESS";
  r.return_value = static_cast<long>(stopped.size());
  return r;
}

}  // namespace voiceos
