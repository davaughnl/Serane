// Parse-only adapters. Project executables and compiler plugins are never loaded.
#pragma once
#include <atomic>
#include <map>
#include <string>
#include <vector>
#include "workspace.hpp"

namespace ax {
enum class CheckStatus { Passed, Failed, Skipped, TimedOut, Cancelled, Stale };
const char* check_status_name(CheckStatus status);

struct CheckResult {
  CheckStatus status = CheckStatus::Skipped;
  std::string note;
  FileStamp version;
  int64_t elapsed_ms = 0;
  bool workspace_dependent = false;
};

class SyntaxChecks {
 public:
  CheckResult run(const std::string& path, const std::string& cwd,
                  const std::atomic<bool>* cancel, long timeout_ms = 10000);
  struct CompileEntry {
    std::string directory, file;
    std::vector<std::string> args;
  };
  const std::vector<CompileEntry>& compile_database(const std::string& cwd);
  void clear();

 private:
  std::string cwd_;
  std::map<std::string, FileStamp> database_files_;
  std::vector<CompileEntry> entries_;
};
std::vector<std::string> safe_compile_flags(const std::vector<std::string>& args);
}
