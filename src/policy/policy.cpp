#include "voiceos/policy.hpp"

namespace voiceos {

const char* to_string(Decision d) {
  switch (d) {
    case Decision::Allow: return "ALLOWED";
    case Decision::NeedsConfirmation: return "NEEDS_CONFIRMATION";
    case Decision::NeedsPrivilegedAuth: return "NEEDS_PRIVILEGED_AUTH";
    case Decision::Deny: return "DENIED";
  }
  return "?";
}

bool PolicyEngine::rate_ok(int64_t now) {
  constexpr int64_t kMinute = 60'000'000'000LL;
  while (!recent_.empty() && now - recent_.front() > kMinute) recent_.pop_front();
  if (static_cast<int>(recent_.size()) >= c_.rate_limit_per_minute) return false;
  recent_.push_back(now);
  return true;
}

PolicyResult PolicyEngine::evaluate(const Command& cmd, const SessionContext& s, int64_t now) {
  const bool control = cmd.op.rfind("control.", 0) == 0;
  // Control intents (stop listening, cancel, repeat ...) only change VoiceOS
  // itself, never the OS, and must keep working so the user can always stop it.
  if (control) return {Decision::Allow, "voice control intent"};

  if (cmd.source == "voice" || cmd.source == "lab") {
    if (!s.voice_enabled) return {Decision::Deny, "voice control is not enabled"};
    if (cmd.session_generation != s.generation) return {Decision::Deny, "stale session generation"};
    if (!s.logind_session_active) return {Decision::Deny, "no active authenticated session"};
    if (!s.speaker_verified) return {Decision::Deny, "speaker not verified for this session"};
  }
  if (!rate_ok(now)) return {Decision::Deny, "rate limit exceeded"};

  const bool lab = cmd.op.rfind("lab.", 0) == 0;
  switch (lab ? 0 : cmd.level) {
    case 0:
      return {Decision::Allow, "level 0 read-only"};
    case 1:
      if (cmd.source == "voice" && require_spk_l1_ && !s.utterance_speaker_ok)
        return {Decision::Deny, "utterance did not match the enrolled speaker"};
      return {Decision::Allow, "level 1 reversible operation"};
    case 2:
      if (cmd.source == "voice" && !s.utterance_speaker_ok)
        return {Decision::Deny, "utterance did not match the enrolled speaker"};
      if (!s.confirmed) return {Decision::NeedsConfirmation, "level 2 requires explicit confirmation"};
      return {Decision::Allow, "level 2 confirmed"};
    case 3:
      // A spoken "yes" is never proof of administrator identity.
      if (cmd.source == "voice" && !c_.allow_voice_level3)
        return {Decision::NeedsPrivilegedAuth, "administrative action: use 'voicectl power' (polkit authorization)"};
      if (!s.confirmed) return {Decision::NeedsConfirmation, "level 3 requires confirmation and polkit authorization"};
      return {Decision::NeedsPrivilegedAuth, "forwarded to systemd-logind; polkit decides"};
    default:
      return {Decision::Deny, "invalid level"};
  }
}

}  // namespace voiceos
