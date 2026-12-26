# Serane in Zed over ACP

`serane acp` runs Serane as an Agent Client Protocol (ACP) agent, which Zed can launch as a custom external agent. First
install Serane (`brew install davaughnl/tap/serane`) and connect a provider.

## 1. Verify the binary and provider

Use the same executable Zed will launch:

```sh
command -v serane
serane --version
serane
```

In the session, run `/login` and `/model` so a provider is ready. Don't copy provider secrets into Zed settings just to make
ACP start: Serane reads its saved configuration in `~/.serane/` and the supported environment variables.

## 2. Add the Zed agent server

In Zed, open Agent Settings, choose **External Agents**, then **Add Agent** and **Add Custom Agent**. Zed opens
`settings.json` at an `agent_servers` entry. Make it look like this, with an absolute path if `serane` isn't on the PATH Zed
inherits:

```json
{
  "agent_servers": {
    "Serane": {
      "command": "/absolute/path/to/serane",
      "args": ["acp"],
      "env": {}
    }
  }
}
```

Save, open Zed's Agent Panel and choose **Serane** for a new thread. The approval modes `auto`, `ask`, `read` and `sudo` are
available, and model and effort are ACP config options.

At startup, `serane acp` loads your login shell's environment, so tools such as `npm` are found even when the editor was
launched from a desktop. The editor's variables win. If it sets any provider key or address, no provider settings are taken
from the shell.

## Troubleshooting

- **Zed can't start Serane:** set `command` to the absolute path from `command -v serane`. Editors launched from a desktop
  often have a smaller PATH than a shell.
- **No model is available:** run `serane` in a terminal, complete `/login` and choose a model with `/model`. When testing
  from the CLI, select a provider with `-s`, not `-p`.
- **Tools can't find project commands:** check that the ACP session's working directory is the project folder, and that the
  commands work in your login shell.
- **Protocol errors:** don't wrap `serane acp` in a script that prints banners or status text to stdout, which carries the
  protocol.
- **Team mode is missing:** `serane acp` doesn't offer it yet. Use the terminal interface for team sessions.

See also the [FAQ](faq.md) for general setup problems, and [Migration](migration.md) for how other agents' commands and
config map to Serane.

The editor session exposes `/compact` and supported plugin prompt commands. Serane's native terminal commands are not
ACP editor commands. In a terminal driving another agent with `serane -a <id>`, type `/help` to list Serane's local
commands, including `/mode` for that agent's modes and `/model` for its model selection.
