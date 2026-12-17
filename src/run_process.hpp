// Running a program to completion and capturing its output.
#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "rpc.hpp"

namespace ax {

// Runs argv (no shell) with stdin from /dev/null and stdout+stderr captured
// together, in its own process group; killed on timeout or cancel. stdin_fd and stderr_fd, if given,
// are used for those instead.
// With more output than the capture limit, the start and end are kept.
struct ProcResult {
  std::string output;
  size_t dropped = 0;  // bytes missing from the middle of `output`
  int code = -1;
  bool timed_out = false, interrupted = false;
  std::string spawn_error;
};
// When given, receives the output instead of it being captured; return false to kill the process.
using OutputSink = std::function<bool(std::string_view)>;
ProcResult run_process(const std::vector<std::string>& argv, const std::string& cwd, long timeout_ms,
                       const std::atomic<bool>* cancel = nullptr, const EnvList& env = {},
                       const OutputSink& sink = {}, bool new_session = false, int stdin_fd = -1,
                       int stderr_fd = -1);

}  // namespace ax
