// Bounded evidence retained independently of model conversation compaction.
#pragma once

#include <map>
#include <string>

#include "json.hpp"
#include "syntax_checks.hpp"

namespace ax {

struct FeedbackEvidence {
  std::string key, path, note, revision;
  CheckStatus status = CheckStatus::Skipped;
  FileStamp version;
  bool stale = false;
  uint64_t sequence = 0;
  std::string last_failure;
};

class FeedbackState {
 public:
  void record(FeedbackEvidence evidence);
  void invalidate(const std::string& path = "");  // workspace checks, plus this file
  std::string summary(const std::string& cwd);
  json::Value save() const;
  void restore(const json::Value& value);  // restored results require revalidation
  void clear() {
    entries_.clear();
    sequence_ = 0;
  }

 private:
  std::map<std::string, FeedbackEvidence> entries_;
  uint64_t sequence_ = 0;
};
std::string snapshot_revision(const Snapshot& snapshot);

}  // namespace ax
