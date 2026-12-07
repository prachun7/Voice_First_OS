// Local IPC over Unix domain SOCK_SEQPACKET sockets.
//
// - SEQPACKET preserves message boundaries, so one JSON document = one packet.
// - Messages are bounded (kMaxMessage); larger packets are detected with
//   MSG_TRUNC and rejected rather than silently cut.
// - The peer's identity comes from SO_PEERCRED (kernel-provided), never from
//   fields in the payload.
// - All blocking calls take a timeout.
#pragma once

#include <sys/types.h>

#include <cstdint>
#include <deque>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <unordered_set>

namespace voiceos {

inline constexpr size_t kMaxMessage = 64 * 1024;
inline constexpr int kProtocolVersion = 1;

struct PeerCred {
  pid_t pid = -1;
  uid_t uid = static_cast<uid_t>(-1);
  gid_t gid = static_cast<gid_t>(-1);
};

enum class IoStatus { Ok, Timeout, Closed, TooLarge, BadJson, Error };
const char* to_string(IoStatus s);

class UnixSeqpacket {
 public:
  // Server: binds `path` (mode 0600). A stale socket file owned by us is replaced.
  static int listen_at(const std::string& path, int backlog = 8);
  // Client: connects with a timeout. Returns fd or -errno.
  static int connect_to(const std::string& path, int timeout_ms);
  static int accept_conn(int listen_fd, int timeout_ms);  // fd, -ETIMEDOUT or -errno
  static std::optional<PeerCred> peer(int fd);
  static IoStatus send_json(int fd, const nlohmann::json& j, int timeout_ms);
  static IoStatus recv_json(int fd, nlohmann::json& out, int timeout_ms);
  static IoStatus send_raw(int fd, const void* data, size_t n, int timeout_ms);
};

// Remembers the last N request identifiers to reject replays/duplicates.
class DuplicateFilter {
 public:
  explicit DuplicateFilter(size_t cap = 1024) : cap_(cap) {}
  // Returns false if `id` was already seen.
  bool insert(const std::string& id);
  size_t size() const { return order_.size(); }

 private:
  size_t cap_;
  std::deque<std::string> order_;
  std::unordered_set<std::string> seen_;
};

// Convenience: one request/response round trip on a fresh connection.
std::optional<nlohmann::json> ipc_call(const std::string& path, const nlohmann::json& req, int timeout_ms,
                                       std::string* err = nullptr);

std::string dispatcher_socket_path();
std::string control_socket_path();

}  // namespace voiceos
