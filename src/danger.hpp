// A fixed list of commands that always ask, whatever "always" rules allow. It explains a prompt and keeps such a
// command from being remembered; it is not what makes commands run without asking (that is an allowlist, in
// shell_policy.cpp), since a shell has too many ways to say the same thing for a denylist to be complete.
#pragma once

#include <string>

namespace ax {

// Why this command is dangerous, in a few words ("runs as another user"), or "" if it isn't on the list.
std::string dangerous_reason(const std::string& command);

}  // namespace ax
