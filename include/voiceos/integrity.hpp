// Model integrity verification against models/manifest.json.
#pragma once

#include <string>
#include <vector>

namespace voiceos {

// SHA-256 of a file (streamed, 1 MiB buffer). Returns empty string on I/O error.
std::string sha256_file(const std::string& path);
std::string sha256_bytes(const void* data, size_t n);

struct IntegrityReport {
  bool ok = true;
  std::vector<std::string> checked;
  std::vector<std::string> failures;  // "path: reason"
  double seconds = 0;
};

// Verifies every file that `files_to_load` names (absolute paths) against the
// per-file or per-artifact checksums in the manifest. A file absent from the
// manifest is a failure: unknown models are never loaded.
IntegrityReport verify_models(const std::string& manifest_path, const std::string& model_root,
                              const std::vector<std::string>& files_to_load);

}  // namespace voiceos
