#include "ssh_scripts.hpp"

namespace ax {

// In a function, so the shell has read all of it before anything runs. /tmp may be mounted noexec, hence the try.
const char* const kSetupScript = R"SH(
setup() {
  umask 077
  dir=
  for base in "${TMPDIR:-/tmp}" /tmp /var/tmp "$HOME"; do
    case $base in
      /*) ;;
      *) continue ;;
    esac
    case $base in
      *[!A-Za-z0-9/._-]*) continue ;;
    esac
    made=$(mktemp -d "${base%/}/serane-ssh.XXXXXX" 2>/dev/null) || continue
    printf '#!/bin/sh\nexit 0\n' > "$made/try"
    chmod 700 "$made/try"
    if "$made/try" 2>/dev/null; then
      rm -f "$made/try"
      dir=$made
      break
    fi
    rm -rf "$made"
  done
  [ -n "$dir" ] || { echo "no temporary folder that programs can run from" >&2; exit 1; }
  (
    trap '' HUP INT TERM
    cd /
    waited=0
    while [ -d "$dir" ]; do
      sleep 5
      if [ -s "$dir/pid" ]; then
        kill -0 "$(cat "$dir/pid")" 2>/dev/null || break
      else
        waited=$((waited + 1))
        [ "$waited" -lt 120 ] || break
      fi
    done
    rm -rf "$dir"
  ) </dev/null >/dev/null 2>&1 &
  echo "serane-ssh:$(uname -s) $(uname -m) $dir"
}
setup </dev/null
)SH";

namespace {

// For the model, as the user's instructions.
constexpr const char* kNotes = R"MD(# Where you are

You are on a server that the user reached with `serane ssh`. You were copied to a temporary folder, and are deleted
when the session ends. Treat this as a production machine that others depend on.

- Find the cause before you change anything. Read logs, configuration and service status first.
- Make the smallest change that fixes the problem. Copy a configuration file beside itself before you edit it, and use
  the program's own check, such as `nginx -t`, before you reload or restart it.
- Nobody can type a password into your commands. If you need root and aren't root, use `sudo -n`, and if that fails, give
  the user the command to run.
- Never restart ssh, change the firewall or network, or reboot, unless the user asked for it: that can lock them out.
- Don't keep anything the user needs in the temporary folder. At the end, say what you changed and how to undo it.
)MD";

std::string save(const std::string& path, const std::string& text) {
  return "printf '%s' " + shell_quote(text) + " > " + shell_quote(path) + "\n";
}

}  // namespace

std::string shell_quote(const std::string& text) {
  std::string out = "'";
  for (const char c : text) {
    if (c == '\'') out += "'\\''";
    else if (c != '\0') out += c;
  }
  return out + "'";
}

std::string remote_files_script(const RemoteRun& run) {
  // Deletes the folder when serane ends, and when the connection does: the terminal then sends HUP. Ctrl-C is for
  // serane, not for this shell.
  std::string script = "dir=" + shell_quote(run.dir) + "\n" + R"SH(echo $$ > "$dir/pid"
trap 'cd /; rm -rf "$dir"' EXIT
trap 'exit 129' HUP
trap 'exit 143' TERM
trap : INT
)SH";
  if (!run.cwd.empty()) script += "cd -- " + shell_quote(run.cwd) + " || exit 1\n";
  for (const auto& [name, value] : run.env) script += "export " + name + "=" + shell_quote(value) + "\n";
  script += "\"$dir/serane\"";
  for (const std::string& a : run.args) script += " " + shell_quote(a);
  // Without a terminal nothing tells serane that the connection has ended, so remove_command() does, through this
  // shell, which has to be free to hear it.
  script += run.terminal ? "\nexit $?\n" : " </dev/null &\nchild=$!\ntrap 'kill \"$child\"; exit 143' HUP TERM\nwait \"$child\"\nexit $?\n";

  std::string out = "set -e\numask 077\nmkdir -p " + shell_quote(run.dir + "/.serane") + "\n";
  out += save(run.dir + "/run", script);
  out += save(run.dir + "/.serane/AGENTS.md", kNotes + ("\nThe temporary folder is " + run.dir + ". No other folder is deleted.\n"));
  if (!run.models.empty()) out += save(run.dir + "/.serane/models.json", run.models);
  return out + "printf 'serane-relay:'\n" + shell_quote(run.dir + "/serane") + " --relay-protocol </dev/null\n";
}

std::string receive_command(const std::string& dir) {
  return "/bin/sh -c 'umask 077; cat > " + dir + "/serane && chmod 700 " + dir + "/serane'";
}

std::string remove_command(const std::string& dir) {
  return "/bin/sh -c '[ -s " + dir + "/pid ] && kill $(cat " + dir + "/pid) 2>/dev/null; rm -rf " + dir + "; test ! -e " + dir + "'";
}

}  // namespace ax
