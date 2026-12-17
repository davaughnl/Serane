// The orchestrator's side of the `task` tool: checks the call, runs the group, and reports what changed.
#include "agent.hpp"
#include "task_group.hpp"
#include "tags.hpp"

namespace ax {
using json::Value;

ToolResult Agent::run_tasks(const json::Value& input) {
  if (!cfg_.team || cfg_.policy)
    return {"Not run: team mode is off in this session. Do the work yourself, or ask the user to start pikachu with --team.", true,
            Value()};
  TaskRequest request;
  std::string error;
  if (!parse_task_request(input, *cfg_.team, cfg_.cwd, request, error)) return {"Not run: " + error, true, Value()};
  // Children write through their own agents, so watch the project as for a command that changes it.
  feedback_.before("task", input, cfg_.feedback, false, true, cancel_);
  Usage used;
  ToolResult res = run_task_group(request, *cfg_.team, cfg_, *fe_, *cancel_, used);
  totals_ += used;
  ToolResult notes;
  feedback_.after("task", input, notes, cancel_, cfg_.feedback, true);
  hide_code(res.text);
  const size_t start = notes.text.find_first_not_of('\n');
  if (start != std::string::npos) append_note(res, tagged(kNoteTag, notes.text.substr(start)));
  return res;
}

}  // namespace ax
