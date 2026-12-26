// Apps started from the macOS Dock or a Linux desktop get a bare environment, without the
// PATH your shell sets up, so commands like npm or cargo aren't found. `serane acp` is started
// by such apps, so it loads the login shell's environment once at startup.
#pragma once

#include <string>

#include "rpc.hpp"

namespace ax {

// PATH with the entries the editor added first, then the login shell's, then the rest.
// Unchanged if it already has every login entry.
std::string merge_path(const std::string& current, const std::string& login);

// Finds the NUL-separated NAME=value list between two copies of `marker`, ignoring
// anything the shell's startup files printed. Returns false if it isn't complete.
bool parse_env_dump(const std::string& output, const std::string& marker, EnvList& out);

// The variables to set, given the login shell's. Ones already set are kept, except PATH,
// which is merged. Model providers' keys and addresses are all taken or all left, so a key
// from the editor is never sent to an address from the shell's startup files, and those
// files can't change which provider is used.
EnvList login_env_changes(const EnvList& login);

// Runs the user's shell from the home folder (so no project hooks run) and applies the
// changes above. Call it before any thread starts. Returns false if the shell didn't
// answer in time; the environment is then unchanged.
bool load_login_env();

}  // namespace ax
