#include "voiceos/ipc.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>

#include "voiceos/common.hpp"

namespace voiceos {

const char* to_string(IoStatus s) {
  switch (s) {
    case IoStatus::Ok: return "ok";
    case IoStatus::Timeout: return "timeout";
    case IoStatus::Closed: return "closed";
    case IoStatus::TooLarge: return "too_large";
    case IoStatus::BadJson: return "bad_json";
    case IoStatus::Error: return "error";
  }
  return "?";
}

namespace {
bool fill_addr(const std::string& path, sockaddr_un& a) {
  std::memset(&a, 0, sizeof a);
  a.sun_family = AF_UNIX;
  if (path.size() >= sizeof a.sun_path) return false;
  std::memcpy(a.sun_path, path.c_str(), path.size() + 1);
  return true;
}
int wait_fd(int fd, short ev, int timeout_ms) {
  pollfd p{fd, ev, 0};
  for (;;) {
    int r = ::poll(&p, 1, timeout_ms);
    if (r < 0 && errno == EINTR) continue;
    if (r < 0) return -errno;
    if (r == 0) return 0;
    return p.revents;
  }
}
}  // namespace

int UnixSeqpacket::listen_at(const std::string& path, int backlog) {
  sockaddr_un a;
  if (!fill_addr(path, a)) return -ENAMETOOLONG;
  struct stat st{};
  if (::lstat(path.c_str(), &st) == 0) {
    // Only remove a stale socket that we own; never follow or delete anything else.
    if (!S_ISSOCK(st.st_mode) || st.st_uid != ::geteuid()) return -EEXIST;
    ::unlink(path.c_str());
  }
  int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd < 0) return -errno;
  const mode_t old = ::umask(0177);  // socket file created 0600
  int rc = ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
  ::umask(old);
  if (rc != 0 || ::listen(fd, backlog) != 0) {
    int e = errno;
    ::close(fd);
    return -e;
  }
  return fd;
}

int UnixSeqpacket::connect_to(const std::string& path, int timeout_ms) {
  sockaddr_un a;
  if (!fill_addr(path, a)) return -ENAMETOOLONG;
  int fd = ::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) return -errno;
  if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    if (errno != EINPROGRESS && errno != EAGAIN) {
      int e = errno;
      ::close(fd);
      return -e;
    }
    if (wait_fd(fd, POLLOUT, timeout_ms) <= 0) {
      ::close(fd);
      return -ETIMEDOUT;
    }
  }
  int fl = ::fcntl(fd, F_GETFL);
  ::fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
  return fd;
}

int UnixSeqpacket::accept_conn(int lfd, int timeout_ms) {
  int w = wait_fd(lfd, POLLIN, timeout_ms);
  if (w == 0) return -ETIMEDOUT;
  if (w < 0) return w;
  int fd = ::accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
  return fd < 0 ? -errno : fd;
}

std::optional<PeerCred> UnixSeqpacket::peer(int fd) {
  ucred c{};
  socklen_t len = sizeof c;
  if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &c, &len) != 0) return std::nullopt;
  return PeerCred{c.pid, c.uid, c.gid};
}

IoStatus UnixSeqpacket::send_raw(int fd, const void* data, size_t n, int timeout_ms) {
  if (n > kMaxMessage) return IoStatus::TooLarge;
  int w = wait_fd(fd, POLLOUT, timeout_ms);
  if (w == 0) return IoStatus::Timeout;
  if (w < 0 || (w & (POLLERR | POLLHUP))) return IoStatus::Closed;
  for (;;) {
    ssize_t s = ::send(fd, data, n, MSG_NOSIGNAL);
    if (s < 0 && errno == EINTR) continue;
    if (s < 0) return (errno == EPIPE || errno == ECONNRESET) ? IoStatus::Closed : IoStatus::Error;
    return static_cast<size_t>(s) == n ? IoStatus::Ok : IoStatus::Error;
  }
}

IoStatus UnixSeqpacket::send_json(int fd, const nlohmann::json& j, int timeout_ms) {
  const std::string s = j.dump();
  return send_raw(fd, s.data(), s.size(), timeout_ms);
}

IoStatus UnixSeqpacket::recv_json(int fd, nlohmann::json& out, int timeout_ms) {
  int w = wait_fd(fd, POLLIN, timeout_ms);
  if (w == 0) return IoStatus::Timeout;
  if (w < 0) return IoStatus::Error;
  static thread_local std::string buf(kMaxMessage, '\0');
  ssize_t n;
  do {
    // MSG_TRUNC makes recv return the real packet length so oversize is detected.
    n = ::recv(fd, buf.data(), buf.size(), MSG_TRUNC);
  } while (n < 0 && errno == EINTR);
  if (n < 0) return IoStatus::Error;
  if (n == 0) return IoStatus::Closed;
  if (static_cast<size_t>(n) > buf.size()) return IoStatus::TooLarge;
  out = nlohmann::json::parse(buf.begin(), buf.begin() + n, nullptr, false);
  if (out.is_discarded()) return IoStatus::BadJson;
  return IoStatus::Ok;
}

bool DuplicateFilter::insert(const std::string& id) {
  if (seen_.count(id)) return false;
  seen_.insert(id);
  order_.push_back(id);
  if (order_.size() > cap_) {
    seen_.erase(order_.front());
    order_.pop_front();
  }
  return true;
}

std::optional<nlohmann::json> ipc_call(const std::string& path, const nlohmann::json& req, int timeout_ms,
                                       std::string* err) {
  int fd = UnixSeqpacket::connect_to(path, timeout_ms);
  if (fd < 0) {
    if (err) *err = std::string("connect: ") + std::strerror(-fd);
    return std::nullopt;
  }
  IoStatus s = UnixSeqpacket::send_json(fd, req, timeout_ms);
  nlohmann::json resp;
  if (s == IoStatus::Ok) s = UnixSeqpacket::recv_json(fd, resp, timeout_ms);
  ::close(fd);
  if (s != IoStatus::Ok) {
    if (err) *err = std::string("ipc: ") + to_string(s);
    return std::nullopt;
  }
  return resp;
}

std::string dispatcher_socket_path() { return runtime_dir() + "/dispatch.sock"; }
std::string control_socket_path() { return runtime_dir() + "/control.sock"; }

}  // namespace voiceos
