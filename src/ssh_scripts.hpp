// The shell scripts and commands that `pikachu ssh` runs on the server. They need nothing but a POSIX shell and the
// usual small programs, and their input is never the user's words unquoted.
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace ax {

// Makes the temporary folder, prints "pikachu-ssh:<os> <arch> <folder>", and leaves a watcher behind that deletes the
// folder once the session has ended, however it ended, or if none starts within ten minutes.
extern const char* const kSetupScript;

struct RemoteRun {
  std::string dir;  // the temporary folder
  std::string cwd;  // "" for the login folder
  std::vector<std::pair<std::string, std::string>> env;
  std::vector<std::string> args;
  std::string models;  // models.json, or ""
  bool terminal = false;
};
// Writes the session's files to the folder, and prints "pikachu-relay:<version>" if the program there can run.
std::string remote_files_script(const RemoteRun& run);

// Saves its input as the program.
std::string receive_command(const std::string& dir);
// Ends the session if it's still going, deletes the folder, and fails if it's still there.
std::string remove_command(const std::string& dir);

std::string shell_quote(const std::string& text);

}  // namespace ax
