// Transcript normalization and WER / CER computation.
// WER = (Substitutions + Deletions + Insertions) / reference word count.
#include <algorithm>
#include <cctype>
#include <sstream>
#include <vector>

#include "voiceos/asr.hpp"

namespace voiceos {

std::string normalize_transcript(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  bool space = true;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '\'') {
      out.push_back(static_cast<char>(std::tolower(c)));
      space = false;
    } else if (!space) {
      out.push_back(' ');
      space = true;
    }
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

std::vector<std::string> split_words(const std::string& s) {
  std::vector<std::string> w;
  std::istringstream in(s);
  for (std::string t; in >> t;) w.push_back(t);
  return w;
}

namespace {
template <class Seq>
ErrorCounts align(const Seq& r, const Seq& h) {
  const size_t n = r.size(), m = h.size();
  // dp over (cost, S, D, I) choosing minimum total edits; ties prefer substitution.
  struct Cell { size_t cost, s, d, i; };
  std::vector<Cell> prev(m + 1), cur(m + 1);
  for (size_t j = 0; j <= m; ++j) prev[j] = {j, 0, 0, j};
  for (size_t i = 1; i <= n; ++i) {
    cur[0] = {i, 0, i, 0};
    for (size_t j = 1; j <= m; ++j) {
      if (r[i - 1] == h[j - 1]) {
        cur[j] = prev[j - 1];
        continue;
      }
      Cell sub = prev[j - 1]; sub.cost++; sub.s++;
      Cell del = prev[j];     del.cost++; del.d++;
      Cell ins = cur[j - 1];  ins.cost++; ins.i++;
      cur[j] = sub;
      if (del.cost < cur[j].cost) cur[j] = del;
      if (ins.cost < cur[j].cost) cur[j] = ins;
    }
    std::swap(prev, cur);
  }
  ErrorCounts e{prev[m].s, prev[m].d, prev[m].i, n};
  return e;
}
}  // namespace

ErrorCounts word_errors(const std::string& ref, const std::string& hyp) {
  return align(split_words(normalize_transcript(ref)), split_words(normalize_transcript(hyp)));
}

ErrorCounts char_errors(const std::string& ref, const std::string& hyp) {
  auto strip = [](const std::string& s) {
    std::string o;
    for (char c : normalize_transcript(s)) if (c != ' ') o.push_back(c);
    return o;
  };
  return align(strip(ref), strip(hyp));
}

double wer(const ErrorCounts& e) {
  if (e.ref_words == 0) return (e.ins > 0) ? 1.0 : 0.0;
  return static_cast<double>(e.sub + e.del + e.ins) / static_cast<double>(e.ref_words);
}

}  // namespace voiceos
