// Security policy: decides whether a parsed command may run in the current
// session state. See docs/security.md for the level definitions.
#pragma once

#include <cstdint>
#include <deque>
#include <string>

#include "voiceos/config.hpp"
#include "voiceos/intent.hpp"

namespace voiceos {

enum class Decision {
  Allow,
  NeedsConfirmation,       // level 2: fresh "confirm" utterance from the verified speaker
  NeedsPrivilegedAuth,     // level 3: refused on the voice path; use voicectl (polkit)
  Deny,
};
const char* to_string(Decision d);

struct SessionContext {
  bool logind_session_active = false;  // authenticated, active local session
  bool speaker_verified = false;       // startup challenge passed in this generation
  bool utterance_speaker_ok = false;   // this utterance matched the enrolled speaker
  bool voice_enabled = false;          // state machine is in an operational state
  uint64_t generation = 0;             // current session generation
  bool confirmed = false;              // a valid confirmation accompanies the command
};

struct PolicyResult {
  Decision decision = Decision::Deny;
  std::string reason;
};

class PolicyEngine {
 public:
  explicit PolicyEngine(PolicyConfig c, bool require_speaker_for_level1 = true)
      : c_(std::move(c)), require_spk_l1_(require_speaker_for_level1) {}
  PolicyResult evaluate(const Command& cmd, const SessionContext& s, int64_t now_ns);

 private:
  bool rate_ok(int64_t now_ns);
  PolicyConfig c_;
  bool require_spk_l1_;
  std::deque<int64_t> recent_;  // bounded by rate_limit_per_minute
};

}  // namespace voiceos
