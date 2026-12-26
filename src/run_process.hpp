// Running a program to completion and capturing its output.
#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "rpc.hpp"

namespace ax {

struct ProcResult {
  std::string output;  // stdout and stderr together; past the capture limit, the start and the end
  size_t dropped = 0;  // bytes missing from the middle of `output`
  int code = -1;
  bool timed_out = false, interrupted = false;
  std::string spawn_error;
};

// Takes the output as it arrives, instead of `output`; returning false kills the process.
using OutputSink = std::function<bool(std::string_view)>;

// Runs argv without a shell, in its own process group, which is killed on timeout or cancel. stdin is /dev/null
// and stderr joins stdout unless stdin_fd or stderr_fd is given.
ProcResult run_process(const std::vector<std::string>& argv, const std::string& cwd, long timeout_ms,
                       const std::atomic<bool>* cancel = nullptr, const EnvList& env = {},
                       const OutputSink& sink = {}, bool new_session = false, int stdin_fd = -1,
                       int stderr_fd = -1);

}  // namespace ax
