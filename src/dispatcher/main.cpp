// voice-dispatch: the only VoiceOS process that performs operating-system
// operations on behalf of voice commands. Listens on
// $XDG_RUNTIME_DIR/voiceos/dispatch.sock (SOCK_SEQPACKET, mode 0600).
//
//   voice-dispatch --config DIR [--socket PATH] [--dry-run] [--lab-trace] [--trace-dir DIR]
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <vector>

#include "voiceos/build_config.hpp"
#include "voiceos/common.hpp"
#include "voiceos/dispatcher.hpp"
#if VOICEOS_WITH_SYSTEMD
#include <systemd/sd-daemon.h>
#endif

using namespace voiceos;

static std::atomic<bool> g_stop{false};
static void on_signal(int) { g_stop = true; }

int main(int argc, char** argv) {
  std::string cfgdir = "/etc/voiceos", sock;
  DispatcherOptions opt;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    auto next = [&] { if (i + 1 >= argc) std::exit(2); return std::string(argv[++i]); };
    if (a == "--config") cfgdir = next();
    else if (a == "--socket") sock = next();
    else if (a == "--dry-run") opt.dry_run = true;
    else if (a == "--lab-trace") opt.lab_trace = true;
    else if (a == "--trace-dir") opt.trace_dir = next();
    else if (a == "--lab-binary") opt.lab_binary = next();
    else if (a == "--trace-markers") opt.trace_markers = true;
    else { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
  }
  struct sigaction sa{};
  sa.sa_handler = on_signal;
  sigaction(SIGTERM, &sa, nullptr);
  sigaction(SIGINT, &sa, nullptr);
  signal(SIGPIPE, SIG_IGN);

  std::unique_ptr<Dispatcher> d;
  try {
    VoiceOSConfig cfg = load_config(cfgdir);
    set_log_level(cfg.log_level);
    d = std::make_unique<Dispatcher>(cfg, opt);
    if (sock.empty()) sock = dispatcher_socket_path();
  } catch (const std::exception& e) {
    logf(LogLevel::Error, "dispatch", "startup failed: {}", e.what());
    return 1;
  }
  int lfd = UnixSeqpacket::listen_at(sock);
  if (lfd < 0) {
    logf(LogLevel::Error, "dispatch", "cannot listen on {}: {}", sock, std::strerror(-lfd));
    return 1;
  }
  logf(LogLevel::Info, "dispatch", "listening on {} (workspace {}, dry_run={}, lab_trace={})", sock,
       d->workspace().root(), opt.dry_run, opt.lab_trace);
#if VOICEOS_WITH_SYSTEMD
  sd_notify(0, "READY=1\nSTATUS=dispatching");
#endif

  constexpr size_t kMaxClients = 16;  // bounded: further clients are refused
  std::vector<pollfd> fds = {{lfd, POLLIN, 0}};
  while (!g_stop) {
    int pr = ::poll(fds.data(), fds.size(), 1000);
#if VOICEOS_WITH_SYSTEMD
    sd_notify(0, "WATCHDOG=1");  // the poll loop is the dispatcher's processing loop
#endif
    while (::waitpid(-1, nullptr, WNOHANG) > 0) {}  // reap launched applications
    if (pr <= 0) continue;
    if (fds[0].revents & POLLIN) {
      int c = UnixSeqpacket::accept_conn(lfd, 0);
      if (c >= 0) {
        if (fds.size() - 1 >= kMaxClients) {
          UnixSeqpacket::send_json(c, {{"protocol_version", 1}, {"type", "error"}, {"error", "busy"}}, 100);
          ::close(c);
        } else {
          fds.push_back({c, POLLIN, 0});
        }
      }
    }
    for (size_t i = 1; i < fds.size();) {
      bool drop = false;
      if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
        nlohmann::json msg;
        IoStatus s = UnixSeqpacket::recv_json(fds[i].fd, msg, 0);
        auto peer = UnixSeqpacket::peer(fds[i].fd);
        if (s == IoStatus::Ok && peer) {
          nlohmann::json resp = d->handle(msg, *peer);
          if (UnixSeqpacket::send_json(fds[i].fd, resp, 2000) != IoStatus::Ok) drop = true;
        } else if (s == IoStatus::TooLarge || s == IoStatus::BadJson) {
          UnixSeqpacket::send_json(fds[i].fd, {{"protocol_version", 1}, {"type", "error"},
                                               {"error", std::string("rejected: ") + to_string(s)}}, 200);
        } else if (s != IoStatus::Timeout) {
          drop = true;
        }
      }
      if (drop) {
        ::close(fds[i].fd);
        fds.erase(fds.begin() + static_cast<long>(i));
      } else {
        fds[i].revents = 0;
        ++i;
      }
    }
  }
  for (auto& p : fds) ::close(p.fd);
  ::unlink(sock.c_str());
  logf(LogLevel::Info, "dispatch", "stopped");
  return 0;
}
