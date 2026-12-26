// The programs and options known only to read, which run without asking in every mode.
#pragma once

#include <string>
#include <vector>

namespace ax {

// Takes the words of a single command (shell_policy.cpp splits pipes and chains). True only for a listed program,
// read-only git subcommand, print-only sed script or cd (the caller checks its target). Anything unlisted asks,
// so an unknown option can never run a program or write a file.
bool read_only_segment(const std::vector<std::string>& words);

}  // namespace ax
