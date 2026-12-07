// System-call dispatcher. Runs as its own process (voice-dispatch) so the
// component that touches the OS is separated from the components that process
// untrusted audio. It accepts only schema-valid structured commands and
// re-applies the level rules independently of the daemon.
#pragma once

#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "voiceos/config.hpp"
#include "voiceos/intent.hpp"
#include "voiceos/ipc.hpp"
#include "voiceos/syscalls.hpp"

namespace voiceos {

struct DispatcherOptions {
  std::string lab_binary;      // path to voice-lab; empty = alongside this executable
  bool lab_trace = false;      // run lab experiments under strace (experimental mode)
  std::string trace_dir;       // where strace logs go
  bool dry_run = false;        // validate and report, execute nothing
  bool allow_any_peer_uid = false;  // tests only
  bool trace_markers = false;  // bracket each operation with marker writes (voice-trace)
};

// Persistent record of mutating operations: a "begin" line is fsync'ed
// before the operation, an "end" line after. A begin without an end after a
// crash means the outcome is UNCERTAIN and must be inspected, not replayed.
class OperationLog {
 public:
  explicit OperationLog(std::string path);
  void begin(const std::string& rid, const std::string& op, const nlohmann::json& args);
  void end(const std::string& rid, const std::string& status);
  // Entries that began but never ended (from a previous crashed instance).
  std::vector<nlohmann::json> uncertain() const { return uncertain_; }

 private:
  std::string path_;
  int fd_ = -1;
  std::vector<nlohmann::json> uncertain_;
};

class Dispatcher {
 public:
  Dispatcher(const VoiceOSConfig& cfg, DispatcherOptions opt);
  // Handles one request message from an authenticated peer and returns the response.
  nlohmann::json handle(const nlohmann::json& msg, const PeerCred& peer);
  uint64_t generation() const { return generation_; }
  const Workspace& workspace() const { return *ws_; }

 private:
  OpResult execute(const Command& c, const nlohmann::json& wire);
  OpResult run_lab(const Command& c);
  OpResult power(const std::string& op, bool interactive);
  void marker(const std::string& what);
  int marker_fd_ = -1;

  VoiceOSConfig cfg_;
  DispatcherOptions opt_;
  IntentRegistry reg_;
  std::unique_ptr<Workspace> ws_;
  std::vector<AppEntry> apps_;
  DuplicateFilter dup_;
  std::unique_ptr<OperationLog> oplog_;
  uint64_t generation_ = 0;
  std::mutex mu_;
};

}  // namespace voiceos
