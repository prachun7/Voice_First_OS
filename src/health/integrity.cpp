// SHA-256 (FIPS 180-4) and manifest-based model verification.
#include "voiceos/integrity.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>

#include "voiceos/common.hpp"

namespace voiceos {
namespace fs = std::filesystem;

namespace {
constexpr std::array<uint32_t, 64> K = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

class Sha256 {
 public:
  void update(const uint8_t* p, size_t n) {
    len_ += n;
    while (n > 0) {
      const size_t take = std::min(n, 64 - fill_);
      std::memcpy(buf_ + fill_, p, take);
      fill_ += take;
      p += take;
      n -= take;
      if (fill_ == 64) {
        block(buf_);
        fill_ = 0;
      }
    }
  }
  std::string hex() {
    const uint64_t bits = len_ * 8;
    const uint8_t one = 0x80, zero = 0;
    update(&one, 1);
    while (fill_ != 56) update(&zero, 1);
    uint8_t lb[8];
    for (int i = 0; i < 8; ++i) lb[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
    update(lb, 8);
    static const char* hx = "0123456789abcdef";
    std::string s;
    for (uint32_t v : h_)
      for (int i = 28; i >= 0; i -= 4) s.push_back(hx[(v >> i) & 15]);
    return s;
  }

 private:
  void block(const uint8_t* b) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = (uint32_t(b[4 * i]) << 24) | (uint32_t(b[4 * i + 1]) << 16) | (uint32_t(b[4 * i + 2]) << 8) | b[4 * i + 3];
    for (int i = 16; i < 64; ++i) {
      const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h_[0], b2 = h_[1], c = h_[2], d = h_[3], e = h_[4], f = h_[5], g = h_[6], h = h_[7];
    for (int i = 0; i < 64; ++i) {
      const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      const uint32_t ch = (e & f) ^ (~e & g);
      const uint32_t t1 = h + S1 + ch + K[i] + w[i];
      const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      const uint32_t mj = (a & b2) ^ (a & c) ^ (b2 & c);
      const uint32_t t2 = S0 + mj;
      h = g; g = f; f = e; e = d + t1; d = c; c = b2; b2 = a; a = t1 + t2;
    }
    h_[0] += a; h_[1] += b2; h_[2] += c; h_[3] += d; h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
  }
  uint32_t h_[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  uint8_t buf_[64];
  size_t fill_ = 0;
  uint64_t len_ = 0;
};
}  // namespace

std::string sha256_bytes(const void* data, size_t n) {
  Sha256 s;
  s.update(static_cast<const uint8_t*>(data), n);
  return s.hex();
}

std::string sha256_file(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return {};
  Sha256 s;
  std::vector<char> buf(1 << 20);
  while (f) {
    f.read(buf.data(), static_cast<std::streamsize>(buf.size()));
    s.update(reinterpret_cast<const uint8_t*>(buf.data()), static_cast<size_t>(f.gcount()));
  }
  return s.hex();
}

IntegrityReport verify_models(const std::string& manifest_path, const std::string& model_root,
                              const std::vector<std::string>& files) {
  IntegrityReport r;
  const int64_t t0 = mono_ns();
  std::ifstream in(manifest_path);
  auto m = nlohmann::json::parse(in, nullptr, false);
  if (m.is_discarded()) {
    r.ok = false;
    r.failures.push_back(manifest_path + ": manifest missing or invalid");
    return r;
  }
  // Map absolute expected path -> checksum.
  std::map<std::string, std::string> expected;
  const fs::path root = fs::weakly_canonical(model_root);
  for (auto& e : m["models"]) {
    std::string dest = e.value("dest", "");
    if (dest.rfind("models/", 0) == 0) dest = dest.substr(7);
    const fs::path base = root / dest;
    if (e.contains("files") && e["files"].is_object()) {
      for (auto& [f, sha] : e["files"].items())
        if (sha.is_string()) expected[fs::weakly_canonical(base / f).string()] = sha.get<std::string>();
    } else {
      expected[fs::weakly_canonical(base).string()] = e.value("sha256", "");
    }
  }
  for (const auto& f : files) {
    const std::string p = fs::weakly_canonical(f).string();
    r.checked.push_back(p);
    auto it = expected.find(p);
    if (it == expected.end()) {
      r.ok = false;
      r.failures.push_back(p + ": not listed in the model manifest");
      continue;
    }
    const std::string got = sha256_file(p);
    if (got.empty()) {
      r.ok = false;
      r.failures.push_back(p + ": cannot read");
    } else if (got != it->second) {
      r.ok = false;
      r.failures.push_back(p + ": checksum mismatch");
    }
  }
  r.seconds = static_cast<double>(mono_ns() - t0) / 1e9;
  return r;
}

}  // namespace voiceos
