// Speaker enrollment procedure (docs/security.md#enrollment). The caller is
// responsible for having authenticated the user with an independent OS
// credential before starting a session (voicectl enroll runs pkcheck/polkit).
#pragma once

#include <optional>
#include <random>
#include <string>
#include <vector>

#include "voiceos/speaker.hpp"

namespace voiceos {

struct UtteranceCheck {
  bool accepted = false;
  std::string reason;
  double transcript_similarity = 0;  // 1 - WER against the prompted phrase
  QualityReport quality;
};

double transcript_similarity(const std::string& expected, const std::string& got);

class EnrollmentSession {
 public:
  EnrollmentSession(SpeakerEmbedder& emb, const SpeakerConfig& cfg, std::string user, uid_t uid,
                    std::vector<std::string> phrases, std::string model_sha256, double min_similarity,
                    uint32_t seed, bool shuffle = true);
  // Phrase the user must say next (displayed and spoken).
  const std::string& prompt() const { return phrases_[idx_ % phrases_.size()]; }
  bool collecting() const { return static_cast<int>(embs_.size()) < cfg_.enrollment_utterances; }
  int collected() const { return static_cast<int>(embs_.size()); }
  // Steps 7-11: transcript comparison, quality gate, embedding, normalization.
  UtteranceCheck submit(const std::vector<float>& audio, const std::string& transcript, double noise_floor_dbfs);
  // Steps 13-15: build profile and run the held-out verification trial on an
  // utterance NOT used to build the profile. The profile is saved only if it passes.
  std::optional<SpeakerProfile> finish(const std::vector<float>& heldout, const std::string& transcript,
                                       float threshold, std::string& reason);

 private:
  SpeakerEmbedder& emb_;
  SpeakerConfig cfg_;
  std::string user_;
  uid_t uid_;
  std::vector<std::string> phrases_;
  std::string model_sha_;
  double min_sim_;
  size_t idx_ = 0;
  std::vector<Embedding> embs_;
};

}  // namespace voiceos
