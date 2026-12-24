// `pikachu ssh [user@]host [prompt]`: runs pikachu on a server, for as long as the session lasts. The user's own ssh
// makes one connection. Over it go a static Linux pikachu, into a temporary folder that is deleted afterwards, and the
// socket through which it reaches the model (see relay.hpp). No key is sent, and nothing is installed.
#pragma once

#include <string>
#include <vector>

namespace ax {

struct SshOptions {
  std::string host;                   // whatever ssh takes: a name from ~/.ssh/config, user@host, ssh://user@host:port
  std::vector<std::string> ssh_args;  // for every ssh command
  std::string provider, model, effort;
  std::string approvals = "read";
  std::string dir;                    // where to work there ("" for the login folder)
  std::string prompt;
  std::string max_turns;
  int max_requests = 500;
  bool web = true, thinking = true, help = false;
};
// The arguments after `pikachu ssh`. False with `error` if they can't be used.
bool parse_ssh_options(const std::vector<std::string>& args, SshOptions& out, std::string& error);

// What the setup script printed about the server, among whatever its login files print.
struct RemoteHost {
  std::string os, arch;  // arch as in the names of releases
  std::string dir;       // the temporary folder
};
bool parse_remote_host(const std::string& output, RemoteHost& out, std::string& error);

// The command. Returns the exit status.
int run_ssh(const std::vector<std::string>& args);

}  // namespace ax
