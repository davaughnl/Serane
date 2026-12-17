// Programs, and their options, that only read: what runs without asking in every mode.
#pragma once

#include <string>
#include <vector>

namespace ax {

// Whether one command's words (no pipes or chaining; see shell_policy.cpp) only read: a known program with only
// options known to be safe, read-only git subcommands, sed scripts that only print, and cd (whose target the caller
// checks). An option that isn't listed asks, so one we don't know about can never run a program or write a file.
bool read_only_segment(const std::vector<std::string>& words);

}  // namespace ax
