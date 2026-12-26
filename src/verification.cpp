#include "verification.hpp"

#include <algorithm>
#include <cstddef>
#include <string>

#include "tools.hpp"

namespace ax {
namespace {

constexpr size_t kMaxLine = 4096, kMaxFindings = 32, kMaxShown = 5, kMaxRuns = 16;
constexpr size_t kMaxCommand = 8192;  // a longer one isn't remembered for comparison

bool digits(std::string_view s) {
  return !s.empty() && s.find_first_not_of("0123456789") == s.npos;
}

// Whether the text before `mark` ends in a line number: file:line or file:line:column.
bool located(std::string_view s, std::string_view mark) {
  const auto at = s.find(mark);
  if (at == s.npos) return false;
  const auto location = s.substr(0, at);
  const auto colon = location.rfind(':');
  return colon != s.npos && colon != 0 && digits(location.substr(colon + 1));
}

bool diagnostic(std::string_view s) {
  constexpr std::string_view cmake[] = {"CMake Error at ", "CMake Error in ", "CMake Error: "};
  return std::any_of(std::begin(cmake), std::end(cmake), [s](std::string_view start) { return s.starts_with(start); }) ||
         located(s, ": error:") || located(s, ": fatal error:");
}

// "90% tests passed, 1 tests failed out of 10"
bool ctest_summary(std::string_view s) {
  constexpr std::string_view passed = "% tests passed, ", out_of = " tests failed out of ";
  const auto p = s.find(passed), f = s.find(out_of);
  if (p == s.npos || f == s.npos || f < p + passed.size()) return false;
  const auto failed = s.substr(p + passed.size(), f - p - passed.size());
  return digits(s.substr(0, p)) && digits(failed) && digits(s.substr(f + out_of.size()));
}

// The name in a line of CTest's failed-test list, "  3 - name (Failed)", or "". Its progress lines,
// which contain elapsed time, don't look like this.
std::string_view failed_test(std::string_view s) {
  const auto start = s.find_first_not_of(" \t");
  if (start == s.npos) return {};
  s.remove_prefix(start);
  const auto dash = s.find(" - ");
  if (dash == s.npos || !digits(s.substr(0, dash)) || !s.ends_with(')')) return {};
  return s.substr(dash + 3);
}

// How many of `these` aren't in `those`.
size_t missing_from(const std::set<std::string>& these, const std::set<std::string>& those) {
  return static_cast<size_t>(
      std::count_if(these.begin(), these.end(), [&](const std::string& s) { return !those.contains(s); }));
}

std::string quoted(const std::vector<std::string>& findings) {
  if (findings.empty()) return "";
  std::string out = ". First findings (quoted command output):";
  for (const auto& finding : findings) {
    const auto text = clip_text(finding, 360);
    out += "\n- " + text + (text.size() < finding.size() ? " …" : "");
  }
  return out;
}

}  // namespace

// Splits the stream into lines; one too long to keep is skipped whole.
void VerificationOutput::feed(std::string_view chunk) {
  while (!chunk.empty()) {
    const auto newline = chunk.find('\n');
    const auto part = chunk.substr(0, newline);
    overlong_ = overlong_ || part.size() > kMaxLine - partial_.size();
    if (!overlong_) partial_.append(part);
    if (newline == chunk.npos) return;
    finish();
    chunk.remove_prefix(newline + 1);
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
  capped_ = capped_ || findings_.size() == kMaxFindings;
  if (findings_.size() == kMaxFindings) return;
  findings_.insert(item);
  if (first_.size() < kMaxShown) first_.push_back(std::move(item));
}

void VerificationOutput::line(std::string_view s) {
  if (s.ends_with('\r')) s.remove_suffix(1);
  if (diagnostic(s)) {
    record(s, "");
  } else if (ctest_summary(s) || s == "No tests were found!!!") {
    tests_ = s;
  } else if (!tests_.empty()) {
    if (const auto name = failed_test(s); name.data()) record(name, "CTest: ");
  }
}

std::string VerificationHistory::report(const std::string& command, int exit_code, const VerificationOutput& output) {
  const auto old = previous_.find(command);
  const bool seen = old != previous_.end();
  const auto& findings = output.findings_;
  if (findings.empty() && output.tests_.empty() && !seen) return "";

  std::string note = "[serane verification] Exit " + std::to_string(exit_code);
  if (!output.tests_.empty()) note += "; CTest: " + output.tests_;
  if (!findings.empty())
    note += std::string(output.capped_ ? "; at least " : "; ") + std::to_string(findings.size()) + " distinct findings";
  // Only complete sets can be compared.
  if (seen && !output.capped_ && !old->second.capped)
    note += "; vs. the previous identical command: " + std::to_string(missing_from(findings, old->second.findings)) +
            " new, " + std::to_string(missing_from(old->second.findings, findings)) + " not reported this run";
  note += quoted(output.first_);

  if (command.size() <= kMaxCommand) {
    if (!seen && previous_.size() == kMaxRuns) previous_.erase(previous_.begin());
    previous_.insert_or_assign(command, Baseline{findings, output.capped_});
  }
  return note;
}

}  // namespace ax
