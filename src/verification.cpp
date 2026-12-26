#include "verification.hpp"

#include <algorithm>

#include "tools.hpp"

namespace ax {
namespace {
constexpr size_t kMaxLine = 4096, kMaxFindings = 32, kMaxShown = 5, kMaxRuns = 16;

bool digits(std::string_view s) {
  return !s.empty() && s.find_first_not_of("0123456789") == s.npos;
}

bool compiler_error(std::string_view s) {
  for (std::string_view mark : {": error:", ": fatal error:"}) {
    const auto i = s.find(mark);
    if (i == s.npos) continue;
    const auto location = s.substr(0, i);  // file:line or file:line:column
    const auto colon = location.rfind(':');
    if (colon != s.npos && colon != 0 && digits(location.substr(colon + 1))) return true;
  }
  return false;
}

bool ctest_summary(std::string_view s) {
  constexpr std::string_view passed = "% tests passed, ", out_of = " tests failed out of ";
  const auto p = s.find(passed);
  const auto f = s.find(out_of);
  return p != s.npos && f != s.npos && f >= p + passed.size() && digits(s.substr(0, p)) &&
         digits(s.substr(p + passed.size(), f - p - passed.size())) && digits(s.substr(f + out_of.size()));
}
}  // namespace

void VerificationOutput::feed(std::string_view chunk) {
  while (!chunk.empty()) {
    const auto nl = chunk.find('\n');
    const auto part = chunk.substr(0, nl);
    if (!overlong_ && part.size() <= kMaxLine - partial_.size()) partial_.append(part);
    else overlong_ = true;
    if (nl == chunk.npos) break;
    finish();
    chunk.remove_prefix(nl + 1);
  }
}

void VerificationOutput::finish() {
  if (!overlong_) line(partial_);
  partial_.clear();
  overlong_ = false;
}

void VerificationOutput::record(std::string_view s, std::string_view kind) {
  std::string item = std::string(kind) + visible(s);
  if (findings_.contains(item)) return;
  if (findings_.size() == kMaxFindings) {
    capped_ = true;
    return;
  }
  findings_.insert(item);
  if (first_.size() < kMaxShown) first_.push_back(std::move(item));
}

void VerificationOutput::line(std::string_view s) {
  if (!s.empty() && s.back() == '\r') s.remove_suffix(1);
  if (s.starts_with("CMake Error at ") || s.starts_with("CMake Error in ") ||
      s.starts_with("CMake Error: ") || compiler_error(s)) {
    record(s, "");
  } else if (ctest_summary(s) || s == "No tests were found!!!") {
    tests_ = s;
  } else if (!tests_.empty()) {
    // CTest's failed-test list (not its progress lines, which contain elapsed time).
    const auto i = s.find_first_not_of(" \t");
    if (i == s.npos) return;
    s.remove_prefix(i);
    const auto dash = s.find(" - ");
    if (dash != s.npos && digits(s.substr(0, dash)) && s.ends_with(')')) record(s.substr(dash + 3), "CTest: ");
  }
}

std::string VerificationHistory::report(const std::string& command, int exit_code, const VerificationOutput& output) {
  const auto old = previous_.find(command);
  if (output.findings_.empty() && output.tests_.empty() && old == previous_.end()) return "";
  std::string note = "[serane verification] Exit " + std::to_string(exit_code);
  if (!output.tests_.empty()) note += "; CTest: " + output.tests_;
  if (!output.findings_.empty())
    note += std::string(output.capped_ ? "; at least " : "; ") + std::to_string(output.findings_.size()) + " distinct findings";
  if (old != previous_.end() && !output.capped_ && !old->second.capped) {
    size_t added = 0, absent = 0;
    for (const auto& s : output.findings_) added += !old->second.findings.contains(s);
    for (const auto& s : old->second.findings) absent += !output.findings_.contains(s);
    note += "; vs. the previous identical command: " + std::to_string(added) + " new, " +
            std::to_string(absent) + " not reported this run";
  }
  if (!output.first_.empty()) note += ". First findings (quoted command output):";
  for (const auto& s : output.first_) {
    const auto text = clip_text(s, 360);
    note += "\n- " + text + (text.size() < s.size() ? " …" : "");
  }
  if (command.size() <= 8192) {
    if (old == previous_.end() && previous_.size() == kMaxRuns) previous_.erase(previous_.begin());
    previous_.insert_or_assign(command, Baseline{output.findings_, output.capped_});
  }
  return note;
}
}  // namespace ax
