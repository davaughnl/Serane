# Serane in Zed over ACP

SERANE can run as an Agent Client Protocol (ACP) agent with `serane acp`.
Zed can launch it as a custom external agent. During private preview, build
SERANE from source first if you have repository access; there is no public
download yet.

## 1. Verify the binary and provider

Use the same executable Zed will launch:

```sh
command -v serane
serane --version
serane
```

In the terminal session, run `/login` and `/model` so a provider is ready.
Do not copy provider secrets into Zed settings merely to make ACP start;
SERANE reads its saved configuration from `~/.serane/` and supported
environment variables.

## 2. Add the Zed agent server

In Zed, open Agent Settings, choose **External Agents**, then **Add Agent**
and **Add Custom Agent**. Zed opens `settings.json` with an `agent_servers`
entry. Make it look like this, using an absolute path if `serane` is not on
the PATH Zed inherits:

```json
{
  "agent_servers": {
    "SERANE": {
      "command": "/absolute/path/to/serane",
      "args": ["acp"],
      "env": {}
    }
  }
}
```

Save the file, open Zed's Agent Panel, and choose **SERANE** for a new
thread. SERANE exposes approval modes `ask`, `auto`, and `yolo`, with model
and effort as ACP config options.

At startup, `serane acp` loads your login shell environment so tools such as
`npm` are found when the editor was launched from a desktop. Variables set by
the editor win. If the editor sets any provider key or address, provider
settings are not taken from the shell.

## Troubleshooting

- **Zed cannot start SERANE:** replace `command` with the absolute path from
  `command -v serane`. Desktop-launched editors often inherit a smaller PATH
  than an interactive shell.
- **No model is available:** run `serane` in a terminal, complete `/login`,
  and choose a model with `/model`. Provider selection uses `-s`, not `-p`,
  when testing from the CLI.
- **Tools cannot find project commands:** confirm the project folder is the
  ACP session's working directory and that the commands work in your login
  shell.
- **Protocol errors:** do not wrap `serane acp` in a script that prints
  banners or status text to stdout; ACP uses stdout for protocol messages.
- **Team mode is missing:** team mode is not offered in `serane acp` yet.
  Use the terminal interface for team sessions.

For general setup problems, see the [FAQ](faq.md). For command and config
mapping from other agents, see [Migration](migration.md).
