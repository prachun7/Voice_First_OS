// voice-lab: isolated system-call experiments triggered by LAB_* voice intents.
//
// Isolation (defense in depth; the systemd unit adds namespace sandboxing):
//   * PR_SET_NO_NEW_PRIVS, tight rlimits (address space, files, CPU, file size)
//   * if started as root: drops to nobody:nogroup before running anything
//   * seccomp filter (libseccomp) denying mount/ptrace/module/kexec/reboot/
//     namespace/bpf/keyring syscalls and IPv4/IPv6 sockets
//   * every file operation happens beneath --workspace via *at() calls
//
// No arbitrary syscall numbers or arguments can be requested: --test selects
// one of the fixed experiments below.
//
// Each experiment is bracketed by marker writes to /dev/null:
//   write(fd, "VOICEOS-LAB BEGIN <request_id> <test>\n")
//   write(fd, "VOICEOS-LAB END <request_id>\n")
// so `voice-trace` can attribute the strace output in between to the request.
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <sched.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <thread>
#include <vector>

#include "voiceos/build_config.hpp"
#include "voiceos/common.hpp"
#if VOICEOS_WITH_SECCOMP
#include <seccomp.h>
#endif

using nlohmann::json;
using voiceos::mono_ns;
using voiceos::ns_to_us;
extern char** environ;

namespace {

int g_marker = -1;
std::string g_rid;

void marker(const std::string& what) {
  const std::string m = "VOICEOS-LAB " + what + "\n";
  if (g_marker >= 0) (void)!::write(g_marker, m.data(), m.size());
}

struct Result {
  Result(std::string a, std::vector<std::string> e) : api(std::move(a)), expected(std::move(e)) {}
  std::string api;
  std::vector<std::string> expected;  // syscalls we expect the kernel to see
  long ret = -1;
  int err = 0;
  json details = json::object();
  std::string note;
};

// ------------------------------------------------------------ experiments
Result t_getpid(int) {
  Result r{"getpid()", {"getpid"}};
  r.ret = ::getpid();
  return r;
}
Result t_uname(int) {
  Result r{"uname()", {"uname"}};
  struct utsname u{};
  r.ret = ::uname(&u);
  if (r.ret < 0) r.err = errno;
  r.details = {{"release", u.release}, {"machine", u.machine}};
  return r;
}
Result t_sysinfo(int) {
  Result r{"sysinfo()", {"sysinfo"}};
  struct sysinfo s{};
  r.ret = ::sysinfo(&s);
  if (r.ret < 0) r.err = errno;
  r.details = {{"uptime_s", s.uptime}, {"procs", s.procs}};
  return r;
}
Result t_mkdir(int ws) {
  Result r{"mkdirat()", {"mkdirat"}};
  const std::string name = "lab-mkdir-" + g_rid.substr(0, 8);
  r.ret = ::mkdirat(ws, name.c_str(), 0700);
  if (r.ret < 0) r.err = errno;
  r.details = {{"path", name}};
  return r;
}
Result t_read(int ws) {
  Result r{"openat() + read() + close()", {"openat", "read", "close"}};
  char buf[256];
  int fd = ::openat(ws, "lab-input.txt", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) { r.err = errno; return r; }
  ssize_t n;
  do { n = ::read(fd, buf, sizeof buf); } while (n < 0 && errno == EINTR);
  r.ret = n;
  if (n < 0) r.err = errno;
  ::close(fd);
  r.details = {{"bytes", n}};
  return r;
}
Result t_write(int ws) {
  Result r{"openat(O_CREAT) + write() + close()", {"openat", "write", "close"}};
  const char msg[] = "written by voice-lab\n";
  int fd = ::openat(ws, "lab-output.txt", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) { r.err = errno; return r; }
  ssize_t n;
  do { n = ::write(fd, msg, sizeof msg - 1); } while (n < 0 && errno == EINTR);
  r.ret = n;
  if (n < 0) r.err = errno;
  ::close(fd);
  return r;
}
Result t_spawn(int) {
  Result r{"posix_spawn(/bin/true) + waitpid()", {"clone3|clone|vfork", "execve", "wait4"}};
  pid_t pid;
  char* argv[] = {const_cast<char*>("/bin/true"), nullptr};
  const int64_t t0 = mono_ns();
  int rc = ::posix_spawn(&pid, "/bin/true", nullptr, nullptr, argv, environ);
  if (rc != 0) { r.err = rc; return r; }
  int st = 0;
  while (::waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  r.ret = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
  r.details = {{"child_pid", pid}, {"spawn_to_exit_us", ns_to_us(mono_ns() - t0)}};
  return r;
}
Result t_mmap(int) {
  Result r{"mmap(MAP_ANONYMOUS) + page touches + munmap()", {"mmap", "munmap"}};
  const size_t len = 4 << 20;
  void* p = ::mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) { r.err = errno; return r; }
  struct rusage a{}, b{};
  ::getrusage(RUSAGE_SELF, &a);
  const long page = ::sysconf(_SC_PAGESIZE);
  for (size_t off = 0; off < len; off += static_cast<size_t>(page)) static_cast<char*>(p)[off] = 1;
  ::getrusage(RUSAGE_SELF, &b);
  r.ret = ::munmap(p, len);
  r.details = {{"bytes", len}, {"minor_faults", b.ru_minflt - a.ru_minflt}};
  r.note = "page faults are not system calls; they are reported from getrusage()";
  r.expected.push_back("getrusage");
  return r;
}
Result t_pipe(int) {
  Result r{"pipe2() + write() + read()", {"pipe2", "write", "read", "close"}};
  int fds[2];
  if (::pipe2(fds, O_CLOEXEC) != 0) { r.err = errno; return r; }
  char b = 'x', c = 0;
  (void)!::write(fds[1], &b, 1);
  r.ret = ::read(fds[0], &c, 1);
  ::close(fds[0]);
  ::close(fds[1]);
  return r;
}
Result t_unix_socket(int) {
  Result r{"socketpair(AF_UNIX, SOCK_SEQPACKET) + sendto() + recvfrom()", {"socketpair", "sendto", "recvfrom"}};
  int sv[2];
  if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) { r.err = errno; return r; }
  const char m[] = "voiceos";
  char buf[16];
  (void)!::send(sv[0], m, sizeof m, 0);
  r.ret = ::recv(sv[1], buf, sizeof buf, 0);
  ::close(sv[0]);
  ::close(sv[1]);
  return r;
}
Result t_shm(int) {
  Result r{"memfd_create() + ftruncate() + mmap(MAP_SHARED)", {"memfd_create", "ftruncate", "mmap", "munmap"}};
  int fd = ::memfd_create("voiceos-lab", MFD_CLOEXEC);
  if (fd < 0) { r.err = errno; return r; }
  if (::ftruncate(fd, 4096) != 0) { r.err = errno; ::close(fd); return r; }
  void* p = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (p != MAP_FAILED) {
    std::strcpy(static_cast<char*>(p), "shared");
    r.ret = ::munmap(p, 4096);
  } else {
    r.err = errno;
  }
  ::close(fd);
  return r;
}
Result t_threads(int) {
  Result r{"pthread_create() + mutex/condvar + pthread_join()", {"clone3|clone", "futex"}};
  std::mutex m;
  std::condition_variable cv;
  int stage = 0;
  std::thread th([&] {
    std::unique_lock lk(m);
    cv.wait(lk, [&] { return stage == 1; });
    stage = 2;
    cv.notify_one();
  });
  {
    std::unique_lock lk(m);
    stage = 1;
    cv.notify_one();
    cv.wait(lk, [&] { return stage == 2; });
  }
  th.join();
  r.ret = 0;
  return r;
}
Result t_ctxsw(int) {
  Result r{"pipe ping-pong between two threads (forced context switches)", {"read", "write"}};
  int a[2], b[2];
  if (::pipe2(a, O_CLOEXEC) || ::pipe2(b, O_CLOEXEC)) { r.err = errno; return r; }
  const int iters = 2000;
  std::thread th([&] {
    char c;
    for (int i = 0; i < iters; ++i) {
      if (::read(a[0], &c, 1) != 1) break;
      (void)!::write(b[1], &c, 1);
    }
  });
  char c = 'p';
  struct rusage ra{}, rb{};
  ::getrusage(RUSAGE_SELF, &ra);
  const int64_t t0 = mono_ns();
  for (int i = 0; i < iters; ++i) {
    (void)!::write(a[1], &c, 1);
    (void)!::read(b[0], &c, 1);
  }
  const int64_t dt = mono_ns() - t0;
  ::getrusage(RUSAGE_SELF, &rb);
  th.join();
  for (int fd : {a[0], a[1], b[0], b[1]}) ::close(fd);
  r.ret = 0;
  r.details = {{"round_trips", iters}, {"round_trip_us", ns_to_us(dt) / iters},
               {"voluntary_ctxsw", rb.ru_nvcsw - ra.ru_nvcsw}, {"involuntary_ctxsw", rb.ru_nivcsw - ra.ru_nivcsw}};
  r.note = "round trip = 2 pipe hand-offs; includes syscall and wake-up costs";
  return r;
}
Result t_sched(int) {
  Result r{"clock_nanosleep(1 ms) x 200: wake-up latency", {"clock_nanosleep"}};
  std::vector<double> late;
  for (int i = 0; i < 200; ++i) {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const int64_t want = static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec + 1'000'000;
    ts.tv_nsec += 1'000'000;
    if (ts.tv_nsec >= 1'000'000'000) { ts.tv_nsec -= 1'000'000'000; ++ts.tv_sec; }
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
    late.push_back(ns_to_us(mono_ns() - want));
  }
  std::sort(late.begin(), late.end());
  r.ret = 0;
  int pol = sched_getscheduler(0);
  r.details = {{"samples", late.size()}, {"p50_us", late[100]}, {"p99_us", late[198]}, {"max_us", late.back()},
               {"policy", pol == SCHED_OTHER ? "SCHED_OTHER" : pol == SCHED_FIFO ? "SCHED_FIFO" : "other"}};
  return r;
}
Result t_clock(int) {
  Result r{"clock_gettime(CLOCK_MONOTONIC)", {}};
  timespec ts{};
  r.ret = clock_gettime(CLOCK_MONOTONIC, &ts);
  r.note = "normally served by the vDSO in user space: no kernel transition is expected";
  return r;
}

const std::map<std::string, Result (*)(int)> kTests = {
    {"getpid", t_getpid}, {"uname", t_uname}, {"sysinfo", t_sysinfo}, {"mkdir", t_mkdir},
    {"read", t_read}, {"write", t_write}, {"spawn", t_spawn}, {"mmap", t_mmap}, {"pipe", t_pipe},
    {"unix_socket", t_unix_socket}, {"shm", t_shm}, {"threads", t_threads}, {"ctxsw", t_ctxsw},
    {"sched", t_sched}, {"clock", t_clock}};

// ------------------------------------------------------------ sandboxing
std::string sandbox(const std::string& ws) {
  if (::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return "PR_SET_NO_NEW_PRIVS failed";
  auto lim = [](int res, rlim_t v) { struct rlimit rl{v, v}; ::setrlimit(res, &rl); };
  lim(RLIMIT_AS, 1ull << 30);
  lim(RLIMIT_NOFILE, 64);
  lim(RLIMIT_FSIZE, 1 << 20);
  lim(RLIMIT_CPU, 20);
  lim(RLIMIT_CORE, 0);
  if (::geteuid() == 0) {
    // Never run experiments as root.
    const uid_t nobody = 65534;
    const gid_t nogroup = 65534;
    if (::chown(ws.c_str(), nobody, nogroup) != 0) return "cannot hand workspace to nobody";
    if (::setgroups(0, nullptr) != 0 || ::setgid(nogroup) != 0 || ::setuid(nobody) != 0)
      return "cannot drop root privileges";
  }
#if VOICEOS_WITH_SECCOMP
  scmp_filter_ctx ctx = seccomp_init(SCMP_ACT_ALLOW);
  if (!ctx) return "seccomp_init failed";
  for (const char* name : {"mount", "umount2", "ptrace", "kexec_load", "kexec_file_load", "init_module",
                           "finit_module", "delete_module", "reboot", "swapon", "swapoff", "pivot_root",
                           "chroot", "setns", "unshare", "bpf", "perf_event_open", "keyctl", "add_key",
                           "request_key", "personality", "userfaultfd", "open_by_handle_at", "process_vm_writev"}) {
    int nr = seccomp_syscall_resolve_name(name);
    if (nr != __NR_SCMP_ERROR) seccomp_rule_add(ctx, SCMP_ACT_ERRNO(EPERM), nr, 0);
  }
  // No network: AF_INET / AF_INET6 sockets are refused.
  seccomp_rule_add(ctx, SCMP_ACT_ERRNO(EAFNOSUPPORT), SCMP_SYS(socket), 1, SCMP_A0(SCMP_CMP_EQ, AF_INET));
  seccomp_rule_add(ctx, SCMP_ACT_ERRNO(EAFNOSUPPORT), SCMP_SYS(socket), 1, SCMP_A0(SCMP_CMP_EQ, AF_INET6));
  const int rc = seccomp_load(ctx);
  seccomp_release(ctx);
  if (rc != 0) return "seccomp_load failed";
#endif
  return {};
}

}  // namespace

int main(int argc, char** argv) {
  std::string test, ws, rid = voiceos::new_request_id();
  bool dry = false, list = false;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&] { if (i + 1 >= argc) std::exit(2); return std::string(argv[++i]); };
    if (a == "--test") test = next();
    else if (a == "--workspace") ws = next();
    else if (a == "--request-id") rid = next();
    else if (a == "--dry-run") dry = true;
    else if (a == "--list") list = true;
    else if (a == "--json") {}
    else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
  }
  if (list) {
    for (auto& [k, v] : kTests) std::printf("%s\n", k.c_str());
    return 0;
  }
  g_rid = rid;
  json out = {{"request_id", rid}, {"test", test}, {"status", "ERROR"}};
  auto it = kTests.find(test);
  if (it == kTests.end()) {
    out["error"] = "unknown experiment";
    std::printf("%s\n", out.dump().c_str());
    return 1;
  }
  if (ws.empty()) ws = voiceos::state_dir() + "/lab";
  ::mkdir(ws.c_str(), 0700);
  if (std::string err = sandbox(ws); !err.empty()) {
    out["error"] = "sandbox: " + err;
    std::printf("%s\n", out.dump().c_str());
    return 1;
  }
  const int wsfd = ::open(ws.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  // Fixtures are created with the sandboxed identity, outside the traced region.
  ::unlinkat(wsfd, "lab-input.txt", 0);
  if (int fd = ::openat(wsfd, "lab-input.txt", O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600); fd >= 0) {
    (void)!::write(fd, "voice-lab fixture\n", 18);
    ::close(fd);
  }
  g_marker = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
  if (dry) {
    out["status"] = "DRY_RUN";
    out["api"] = "(not executed)";
    std::printf("%s\n", out.dump().c_str());
    return 0;
  }
  marker("BEGIN " + rid + " " + test);
  const int64_t t0 = mono_ns();
  Result r = it->second(wsfd);
  const int64_t dt = mono_ns() - t0;
  marker("END " + rid);
  // Cleanup outside the traced region.
  if (test == "mkdir") ::unlinkat(wsfd, ("lab-mkdir-" + rid.substr(0, 8)).c_str(), AT_REMOVEDIR);
  out["status"] = (r.ret >= 0 && r.err == 0) ? "SUCCESS" : "ERROR";
  out["api"] = r.api;
  out["return_value"] = r.ret;
  if (r.err) { out["errno"] = r.err; out["error"] = std::strerror(r.err); }
  out["duration_us"] = ns_to_us(dt);
  out["expected_syscalls"] = r.expected;
  out["details"] = r.details;
  out["pid"] = ::getpid();
  out["uid"] = ::getuid();
  if (!r.note.empty()) out["note"] = r.note;
  out["sandbox"] = {{"no_new_privs", true}, {"seccomp", VOICEOS_WITH_SECCOMP == 1}};
  std::printf("%s\n", out.dump().c_str());
  return 0;
}
