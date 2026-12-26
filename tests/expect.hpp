// What the unit tests share: checks that report where they failed and carry on, and a runner for named cases.
#pragma once

#include <cstdio>
#include <exception>
#include <initializer_list>
#include <source_location>
#include <stdexcept>
#include <string>
#include <string_view>

namespace expect {

inline int failures = 0;

inline bool has(std::string_view text, std::string_view part) { return text.find(part) != text.npos; }

inline bool ok(bool passed, std::string_view what, std::source_location at = std::source_location::current()) {
  if (!passed) {
    ++failures;
    std::fprintf(stderr, "FAIL %s:%u: %.*s\n", at.file_name(), static_cast<unsigned>(at.line()),
                 static_cast<int>(what.size()), what.data());
  }
  return passed;
}

// For what later lines depend on: ends the case.
inline void require(bool passed, std::string_view what, std::source_location at = std::source_location::current()) {
  if (!ok(passed, what, at)) throw std::runtime_error("the rest of this case was skipped");
}

struct Case {
  const char* name;
  void (*run)();
};

inline int run(const char* suite, std::initializer_list<Case> cases) {
  for (const Case& test : cases) {
    try {
      test.run();
    } catch (const std::exception& e) {
      ++failures;
      std::fprintf(stderr, "FAIL in %s: %s\n", test.name, e.what());
    }
  }
  if (failures) return 1;
  std::printf("all %s tests passed\n", suite);
  return 0;
}

}  // namespace expect

// Carries on after a failure, which it reports with the expression that failed.
#define CHECK(c) expect::ok(static_cast<bool>(c), "CHECK(" #c ")")
