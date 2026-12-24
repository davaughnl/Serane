// Which shell commands only read, or may run without asking.
#pragma once

#include <string>

#include "approvals.hpp"
#include "rpc.hpp"

namespace ax {

// True for shell commands that only read: a known read-only program (ls, rg,
// git status, ...), or several joined by | || && ; or newlines, with no substitution
// and no redirection except to /dev/null or between stdout and stderr.
bool is_read_only_command(const std::string& command);
// Whether a command may run unprompted in cwd: read-only and, if it uses git, the
// repository's config has only known-harmless keys (filters, textconv and similar
// settings run programs even for `git status`) and there are no submodules. Commands
// that name a secret file, or a path outside cwd and downloaded dependencies' source, ask,
// and so does cd to anywhere but cwd. This is not a sandbox: a
// recursive search can still read a secret file it isn't given by name.
// A `policy` can also let through reads outside cwd and development commands (dev_command).
bool can_auto_run(const std::string& command, const std::string& cwd, const std::string& log_dir = "",
                  const AutoPolicy& policy = {});

// Environment for git commands that run without approval: no fsmonitor, hooks,
// index writes or network, whatever the repository's own config says.
EnvList git_safe_env();

// What "always allow" remembers for a bash command: `git add`/`git commit` as a kind, else the exact command; "" for none.
std::string bash_always_key(const std::string& command);

}  // namespace ax
