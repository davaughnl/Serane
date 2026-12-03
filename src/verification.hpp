// Bounded, streaming feedback for compiler, CMake and CTest output.
#pragma once

#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ax {

class VerificationOutput {
 public:
  void feed(std::string_view chunk);
  void finish();
  bool has_diagnostics() const { return !findings_.empty() || !tests_.empty(); }

 private:
  friend class VerificationHistory;
  void line(std::string_view s);
  void record(std::string_view s, std::string_view kind);

  std::string partial_;
  bool overlong_ = false, capped_ = false;
  std::string tests_;
  std::set<std::string> findings_;
  std::vector<std::string> first_;
};

class VerificationHistory {
 public:
  std::string report(const std::string& command, int exit_code, const VerificationOutput& output);
  void clear() { previous_.clear(); }

 private:
  struct Baseline {
    std::set<std::string> findings;
    bool capped;
  };
  std::map<std::string, Baseline> previous_;
};

}  // namespace ax
