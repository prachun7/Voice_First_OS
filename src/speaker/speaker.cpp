#include "voiceos/speaker.hpp"

#include <fcntl.h>
#include <pwd.h>
#include <sherpa-onnx/c-api/c-api.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <fstream>
#include <nlohmann/json.hpp>
#include <stdexcept>

#include "voiceos/common.hpp"
#include "voiceos/integrity.hpp"
#include "voiceos/syscalls.hpp"

namespace voiceos {
using nlohmann::json;

float cosine_similarity(const Embedding& a, const Embedding& b) {
  if (a.size() != b.size() || a.empty()) return -1.0f;
  double dot = 0, na = 0, nb = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    dot += static_cast<double>(a[i]) * b[i];
    na += static_cast<double>(a[i]) * a[i];
    nb += static_cast<double>(b[i]) * b[i];
  }
  if (na <= 0 || nb <= 0) return -1.0f;
  return static_cast<float>(dot / (std::sqrt(na) * std::sqrt(nb)));
}

void l2_normalize(Embedding& e) {
  double n = 0;
  for (float v : e) n += static_cast<double>(v) * v;
  n = std::sqrt(n);
  if (n > 0)
    for (float& v : e) v = static_cast<float>(v / n);
}

using Ex = SherpaOnnxSpeakerEmbeddingExtractor;

SpeakerEmbedder::~SpeakerEmbedder() {
  if (ex_) SherpaOnnxDestroySpeakerEmbeddingExtractor(static_cast<const Ex*>(ex_));
}

bool SpeakerEmbedder::init() {
  SherpaOnnxSpeakerEmbeddingExtractorConfig cfg;
  std::memset(&cfg, 0, sizeof cfg);
  cfg.model = c_.model.c_str();
  cfg.num_threads = c_.num_threads;
  cfg.provider = "cpu";
  ex_ = SherpaOnnxCreateSpeakerEmbeddingExtractor(&cfg);
  if (!ex_) err_ = "cannot load speaker model " + c_.model;
  return ex_ != nullptr;
}

int SpeakerEmbedder::dim() const {
  return ex_ ? SherpaOnnxSpeakerEmbeddingExtractorDim(static_cast<const Ex*>(ex_)) : 0;
}

std::optional<Embedding> SpeakerEmbedder::embed(const float* s, size_t n) {
  if (!ex_) return std::nullopt;
  const Ex* ex = static_cast<const Ex*>(ex_);
  const SherpaOnnxOnlineStream* st = SherpaOnnxSpeakerEmbeddingExtractorCreateStream(ex);
  SherpaOnnxOnlineStreamAcceptWaveform(st, 16000, s, static_cast<int32_t>(n));
  SherpaOnnxOnlineStreamInputFinished(st);
  std::optional<Embedding> out;
  if (SherpaOnnxSpeakerEmbeddingExtractorIsReady(ex, st)) {
    const float* v = SherpaOnnxSpeakerEmbeddingExtractorComputeEmbedding(ex, st);
    if (v) {
      Embedding e(v, v + dim());
      SherpaOnnxSpeakerEmbeddingExtractorDestroyEmbedding(v);
      l2_normalize(e);
      out = std::move(e);
    }
  }
  SherpaOnnxDestroyOnlineStream(st);
  return out;
}

std::string profile_path(const SpeakerConfig& c, uid_t uid) {
  const std::string dir = c.profile_dir.empty() ? state_dir() + "/speaker" : c.profile_dir;
  if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) throw std::runtime_error("mkdir " + dir);
  ::chmod(dir.c_str(), 0700);
  return dir + "/profile-" + std::to_string(uid) + ".json";
}

void save_profile(const SpeakerConfig& c, const SpeakerProfile& p) {
  json j = {{"version", p.version}, {"user", p.user}, {"uid", p.uid}, {"model_sha256", p.model_sha256},
            {"dim", p.dim}, {"centroid", p.centroid}, {"enrollment", p.enrollment},
            {"created_unix", p.created_unix}, {"self_similarity_min", p.self_similarity_min}};
  const std::string path = profile_path(c, p.uid);
  const std::string tmp = path + ".tmp";
  const std::string s = j.dump();
  // Write-then-rename so a crash never leaves a half-written profile.
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) throw std::runtime_error("cannot write " + tmp + ": " + std::strerror(errno));
  const bool ok = write_full(fd, s.data(), s.size()) == static_cast<ssize_t>(s.size()) && ::fsync(fd) == 0;
  ::close(fd);
  if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
    ::unlink(tmp.c_str());
    throw std::runtime_error("cannot save speaker profile");
  }
}

std::optional<SpeakerProfile> load_profile(const SpeakerConfig& c, uid_t uid, std::string* err) {
  const std::string path = profile_path(c, uid);
  struct stat st{};
  if (::lstat(path.c_str(), &st) != 0) return std::nullopt;
  auto bad = [&](const std::string& why) -> std::optional<SpeakerProfile> {
    if (err) *err = why;
    return std::nullopt;
  };
  if (!S_ISREG(st.st_mode)) return bad("profile is not a regular file");
  if (st.st_uid != ::getuid()) return bad("profile not owned by the current user");
  if (st.st_mode & 077) return bad("profile permissions are too open (expected 0600)");
  std::ifstream in(path);
  json j = json::parse(in, nullptr, false);
  if (j.is_discarded() || !j.is_object()) return bad("profile is corrupted (invalid JSON)");
  try {
    SpeakerProfile p;
    p.version = j.at("version");
    p.user = j.at("user");
    p.uid = j.at("uid");
    p.model_sha256 = j.at("model_sha256");
    p.dim = j.at("dim");
    p.centroid = j.at("centroid").get<Embedding>();
    p.enrollment = j.at("enrollment").get<std::vector<Embedding>>();
    p.created_unix = j.at("created_unix");
    p.self_similarity_min = j.value("self_similarity_min", 0.0f);
    if (p.version != 1 || p.uid != uid || p.dim <= 0 || static_cast<int>(p.centroid.size()) != p.dim ||
        p.enrollment.empty())
      return bad("profile is corrupted (inconsistent fields)");
    for (auto& e : p.enrollment)
      if (static_cast<int>(e.size()) != p.dim) return bad("profile is corrupted (embedding size)");
    return p;
  } catch (const std::exception& e) {
    return bad(std::string("profile is corrupted: ") + e.what());
  }
}

bool delete_profile(const SpeakerConfig& c, uid_t uid) { return ::unlink(profile_path(c, uid).c_str()) == 0; }

VerifyResult verify(const SpeakerProfile& p, const Embedding& probe, float threshold) {
  VerifyResult r;
  r.threshold = threshold;
  if (threshold <= 0.0f) {
    r.reason = "speaker threshold not calibrated (speaker.threshold = 0)";
    return r;
  }
  if (static_cast<int>(probe.size()) != p.dim) {
    r.reason = "embedding dimension mismatch (profile from another model?)";
    return r;
  }
  std::vector<float> sims;
  for (const auto& e : p.enrollment) sims.push_back(cosine_similarity(e, probe));
  std::sort(sims.rbegin(), sims.rend());
  const float top2 = sims.size() >= 2 ? (sims[0] + sims[1]) / 2 : sims[0];
  r.score = std::max(cosine_similarity(p.centroid, probe), top2);
  r.accepted = r.score >= threshold;
  r.reason = r.accepted ? "speaker matched" : "speaker similarity below threshold";
  return r;
}

QualityReport assess_quality(const float* s, size_t n, double noise_floor_dbfs) {
  QualityReport q;
  q.duration_s = static_cast<double>(n) / 16000.0;
  double e = 0;
  size_t clipped = 0;
  for (size_t i = 0; i < n; ++i) {
    e += static_cast<double>(s[i]) * s[i];
    q.peak = std::max(q.peak, static_cast<double>(std::abs(s[i])));
    if (std::abs(s[i]) >= 0.99f) ++clipped;
  }
  q.rms_dbfs = 10 * std::log10(std::max(e / std::max<size_t>(n, 1), 1e-12));
  q.clipped_fraction = n ? static_cast<double>(clipped) / static_cast<double>(n) : 0;
  q.snr_db = q.rms_dbfs - noise_floor_dbfs;
  if (q.duration_s < 1.0) q.reason = "recording too short";
  else if (q.clipped_fraction > 0.01) q.reason = "recording is clipped (too loud)";
  else if (q.rms_dbfs < -50) q.reason = "recording too quiet";
  else if (q.snr_db < 10) q.reason = "too much background noise";
  else q.ok = true;
  return q;
}

}  // namespace voiceos
