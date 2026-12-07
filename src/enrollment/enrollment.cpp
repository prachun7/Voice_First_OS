#include "voiceos/enrollment.hpp"

#include <algorithm>
#include <ctime>

#include "voiceos/asr.hpp"
#include "voiceos/common.hpp"

namespace voiceos {

double transcript_similarity(const std::string& expected, const std::string& got) {
  // Character-level (1 - CER): robust to inflection errors such as
  // "initialized" vs "initialize" on short phrases, where one word error
  // would already cost 33 % under WER.
  auto e = char_errors(expected, got);
  if (e.ref_words == 0) return 0;
  return std::max(0.0, 1.0 - wer(e));
}

EnrollmentSession::EnrollmentSession(SpeakerEmbedder& emb, const SpeakerConfig& cfg, std::string user, uid_t uid,
                                     std::vector<std::string> phrases, std::string model_sha256,
                                     double min_similarity, uint32_t seed, bool shuffle)
    : emb_(emb), cfg_(cfg), user_(std::move(user)), uid_(uid), phrases_(std::move(phrases)),
      model_sha_(std::move(model_sha256)), min_sim_(min_similarity) {
  // Phonetically varied extra prompts so live enrollment never has to repeat
  // a phrase before the held-out trial.
  static const char* kExtra[] = {"please open the blue folder on my desk", "the river flows past the old mill",
                                 "a cup of hot tea in the evening", "twelve small boats sail across the bay",
                                 "my computer listens when i speak", "bright stars shine over quiet hills",
                                 "she sells sea shells by the sea shore", "turn left at the next green light"};
  if (shuffle)
    for (const char* e : kExtra) phrases_.push_back(e);
  if (phrases_.empty()) phrases_ = {"my voice is my command"};
  if (shuffle) {
    std::mt19937 rng(seed);
    std::shuffle(phrases_.begin(), phrases_.end(), rng);
  }
}

UtteranceCheck EnrollmentSession::submit(const std::vector<float>& audio, const std::string& transcript,
                                         double noise_floor) {
  UtteranceCheck c;
  c.quality = assess_quality(audio.data(), audio.size(), noise_floor);
  c.transcript_similarity = transcript_similarity(prompt(), transcript);
  if (!c.quality.ok) {
    c.reason = c.quality.reason;
    return c;
  }
  if (c.transcript_similarity < min_sim_) {
    c.reason = "the words did not match the prompted phrase";
    return c;
  }
  auto e = emb_.embed(audio.data(), audio.size());
  if (!e) {
    c.reason = "speaker model could not extract an embedding (too short?)";
    return c;
  }
  embs_.push_back(std::move(*e));
  ++idx_;
  c.accepted = true;
  c.reason = "accepted";
  return c;
}

std::optional<SpeakerProfile> EnrollmentSession::finish(const std::vector<float>& heldout, const std::string& transcript,
                                                        float threshold, std::string& reason) {
  if (collecting()) {
    reason = "not enough accepted utterances";
    return std::nullopt;
  }
  SpeakerProfile p;
  p.user = user_;
  p.uid = uid_;
  p.model_sha256 = model_sha_;
  p.dim = static_cast<int>(embs_.front().size());
  p.enrollment = embs_;
  p.centroid.assign(static_cast<size_t>(p.dim), 0.0f);
  for (const auto& e : embs_)
    for (size_t i = 0; i < e.size(); ++i) p.centroid[i] += e[i];
  l2_normalize(p.centroid);
  p.self_similarity_min = 1.0f;
  for (const auto& e : embs_) p.self_similarity_min = std::min(p.self_similarity_min, cosine_similarity(e, p.centroid));
  p.created_unix = static_cast<int64_t>(std::time(nullptr));

  if (transcript_similarity(prompt(), transcript) < min_sim_) {
    reason = "held-out phrase did not match";
    return std::nullopt;
  }
  auto probe = emb_.embed(heldout.data(), heldout.size());
  if (!probe) {
    reason = "held-out utterance too short";
    return std::nullopt;
  }
  VerifyResult v = verify(p, *probe, threshold);
  if (!v.accepted) {
    reason = "held-out verification failed: " + v.reason + " (score " + std::to_string(v.score) + ")";
    return std::nullopt;
  }
  save_profile(cfg_, p);
  reason = "enrolled; held-out score " + std::to_string(v.score);
  return p;
}

}  // namespace voiceos
