// Speaker embedding extraction, enrollment profiles and verification.
//
// Speaker matching is an additional factor for the voice path; it never
// replaces Linux authentication (PAM/logind). Profiles store only normalized
// embeddings (no audio), are written 0600 in a 0700 directory, and are only
// ever replaced by an explicit, authenticated enrollment: runtime speech is
// never used to adapt the profile (prevents profile poisoning).
#pragma once

#include <sys/types.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "voiceos/config.hpp"

namespace voiceos {

using Embedding = std::vector<float>;

float cosine_similarity(const Embedding& a, const Embedding& b);
void l2_normalize(Embedding& e);

class SpeakerEmbedder {
 public:
  explicit SpeakerEmbedder(SpeakerConfig c) : c_(std::move(c)) {}
  ~SpeakerEmbedder();
  bool init();
  int dim() const;
  // 16 kHz mono samples. Returns a normalized embedding, or nullopt if the
  // segment is too short for the model.
  std::optional<Embedding> embed(const float* samples, size_t n);
  std::string error() const { return err_; }
  const std::string& model_path() const { return c_.model; }

 private:
  SpeakerConfig c_;
  const void* ex_ = nullptr;  // SherpaOnnxSpeakerEmbeddingExtractor*
  std::string err_;
};

struct SpeakerProfile {
  int version = 1;
  std::string user;              // login name the profile belongs to
  uid_t uid = 0;
  std::string model_sha256;      // embeddings are only comparable within one model
  int dim = 0;
  Embedding centroid;            // normalized mean of enrollment embeddings
  std::vector<Embedding> enrollment;  // individual normalized embeddings
  int64_t created_unix = 0;
  float self_similarity_min = 0;  // lowest enrollment-vs-centroid similarity (quality signal)
};

// Profile persistence (JSON, 0600). Throws on I/O or format errors.
std::string profile_path(const SpeakerConfig& c, uid_t uid);
void save_profile(const SpeakerConfig& c, const SpeakerProfile& p);
std::optional<SpeakerProfile> load_profile(const SpeakerConfig& c, uid_t uid, std::string* err = nullptr);
bool delete_profile(const SpeakerConfig& c, uid_t uid);

struct VerifyResult {
  bool accepted = false;
  float score = 0;      // max(cosine to centroid, mean of top-2 enrollment cosines)
  float threshold = 0;
  std::string reason;
};
VerifyResult verify(const SpeakerProfile& p, const Embedding& probe, float threshold);

// Audio quality gate used by enrollment and the startup challenge.
struct QualityReport {
  bool ok = false;
  double duration_s = 0, rms_dbfs = -120, peak = 0, clipped_fraction = 0, snr_db = 0;
  std::string reason;
};
QualityReport assess_quality(const float* s, size_t n, double noise_floor_dbfs);

}  // namespace voiceos
