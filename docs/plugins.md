# Plugins

A plugin is a folder that adds skills, commands, MCP servers and hooks to serane. serane only reads the folder's files; any
code runs in the plugin's own processes, in any language.

```text
my-plugin/
├── plugin.json
├── skills/changelog/SKILL.md     instructions the model reads when a task needs them
├── commands/review.md            /review
└── server.js                     optional: an MCP server, for tools and hooks
```

## Installing

```sh
serane plugin add ./my-plugin                             # a folder
serane plugin add https://github.com/you/my-plugin#v1     # a git repository, at a tag or branch
serane plugin list
serane plugin remove my-plugin
```

`add` shows what the plugin brings, asks (unless `-y`) and copies it to `~/.serane/plugins/<name>`. It runs nothing, so if a
server needs npm packages, run `npm install` there. To update a plugin, remove it and add it again. While writing one, link
its folder instead: `ln -s "$PWD/my-plugin" ~/.serane/plugins/my-plugin`.

A project can ship plugins in `.serane/plugins/<name>`. serane asks before using one, and **asks again whenever any file in
it changes**, for example after `git pull`. Without a terminal to ask in, unapproved ones are skipped with a warning, even
with `-y`. Your own plugin wins over a project one of the same name.

Plugins load when serane starts. `/plugins` shows those in use, and `--no-plugins` turns them all off.

## plugin.json

```json
{
  "name": "my-plugin",
  "version": "1.0.0",
  "description": "What it is for",
  "mcpServers": {
    "my-plugin": { "command": "node", "args": ["server.js"] }
  }
}
```

Only `name` is required: up to 40 lowercase letters, digits and dashes, matching the folder's name.

`mcpServers` has the [same format as `mcp.json`](../README.md#mcp-servers). A server starts in the plugin's folder, gets the
project's folder in `SERANE_PROJECT_DIR`, and is named `<plugin>-<server>`, or just `<plugin>` if both names match. Its tools
work like any MCP server's: the model finds them on demand, and calls follow your approval mode.

## Skills

`skills/<name>/SKILL.md` has a header, then the instructions:

```markdown
---
name: changelog
description: Writes changelog entries. Use it when asked to prepare a release.
---
Read the commits since the last tag, then ...
```

The model is told only the name and description, and reads the file when a task fits. It can use files next to it too.
Reading them needs no approval; running them does, as usual.

Skills also work without a plugin: see [Skills](../README.md#skills).

## Commands

`commands/review.md` makes `/review`, which sends the file's text as your message:

```markdown
---
description: Review a file for bugs
---
Review $1 for bugs. Extra instructions: $ARGUMENTS
```

`$ARGUMENTS` is everything typed after the command, and `$1` to `$9` are its words. If the text uses neither, what you typed
is appended. If the name is taken, the command is `/<plugin>:<name>`. Commands also work in single prompts
(`serane "/review main.c"`) and for ACP clients.

### Commands that the plugin answers

A command can go to one of the plugin's servers instead of the model, costing no tokens. `plugin.json` lists them:

```json
"commands": [{ "name": "diff", "description": "Show the changes", "server": "my-plugin" }]
```

`server` is needed only if there are several, and must be one with a `command`. It gets a `serane/command` request on its
existing connection and has 30 seconds to answer:

```json
{"jsonrpc": "2.0", "id": 8, "method": "serane/command", "params": {"command": "diff", "arguments": "src", "cwd": "/work/app"}}
{"jsonrpc": "2.0", "id": 8, "result": {"text": "opened"}}
```

`text` is shown to you, and so is `error`, as a warning. `prompt` is sent as your message, and `{}` shows nothing. These
commands work in interactive sessions, not in single prompts or for ACP clients, and need MCP servers on (no `--no-mcp`).

## Asking about processes

In a terminal session, a plugin's server can ask at any time which background processes the model has started, with a
`serane/processes` request:

```json
{"jsonrpc": "2.0", "id": "a", "method": "serane/processes", "params": {}}
{"jsonrpc": "2.0", "id": "a", "result": {"processes": [
  {"id": 1, "command": "npm run dev", "running": true, "status": "still running", "log": "/tmp/serane-x/1.log"}]}}
```

`log` is a plain-text file of the output so far, which grows while the process runs; once it ends, `<log>.end` says how. The
logs are deleted when the conversation ends. The last 20 ended processes are listed too. Other MCP servers can't ask.

When serane exits, even after a crash, a server's input ends: that is its time to clean up. [plugins/rex](../plugins/rex)
uses all of this.

## Hooks

With hooks, a plugin's server is asked about things as they happen, and can stop some of them. `plugin.json` says which:

```json
"hooks": [
  { "on": "pre_tool", "tools": ["bash", "mcp__github__*"], "timeout": 10 },
  { "on": "stop" }
]
```

| `on` | When | What it can answer |
| --- | --- | --- |
| `session_start` | Before a conversation's first message, and after a resume or compaction | `note` |
| `user_prompt` | You sent a message, also while serane is working | `block`, `note` |
| `pre_tool` | Before a tool call | `block`, `ask` |
| `post_tool` | After a tool call, failed ones included | `note` |
| `stop` | The model is done | `continue` |

- `tools` limits the two tool events to some tools: `bash`, `read_file`, `write_file`, `edit_file`, `apply_patch`, `search`,
  `web_search`, `web_fetch`, `exec`, `mcp__<server>__<tool>` and so on, with `*` for anything.
- `timeout` is in seconds: 30 by default, at most 600.
- `server` names the one that answers, if the plugin has several. It must be one with a `command`.

The server gets a `serane/hook` request on its existing connection and answers with an object:

```json
{"jsonrpc": "2.0", "id": 7, "method": "serane/hook",
 "params": {"event": "pre_tool", "tool": "bash", "input": {"command": "git push -f"}, "cwd": "/work/app"}}
{"jsonrpc": "2.0", "id": 7, "result": {"decision": "block", "reason": "Push to a branch instead."}}
```

`{}` means it has nothing to say, and `{"note": "..."}` tells the model something. `{"decision": ..., "reason": ...}` gives
one of the decisions above: `block` stops it, `ask` has the user asked whatever the approval mode, and `continue` has the
model go on, at most 5 times in a turn. No answer approves a call: what needs your approval still does.

Besides `event` and `cwd`, requests carry: `reason` for `session_start` (`start`, `resume` or `compact`); `text` for
`user_prompt`; `tool` and `input` for `pre_tool`; those plus `output` and `failed` for `post_tool`; and `reply` and
`continued` (how often it already went on) for `stop`. Calls by a team's child agent also carry its `role`.

**If a `pre_tool` hook fails, the call isn't run.** That covers a server that didn't start, crashed, timed out or gave an
invalid answer. When any other hook fails, serane warns and goes on. `--no-mcp` doesn't stop servers that answer hooks;
`--no-plugins` does.

A `pre_tool` hook sees every call: reads, calls in `exec` scripts, `mcp call` in a shell command and those of child agents.
When a team role runs on another agent, hooks check the commands that agent asks about and each change brought back into your
project, as `write_file` or `apply_patch`. They don't see what else it does in its private copy.

A hook sees a shell command as text, so it can't know everything the command will do. Reads that a hook wants to see run one
at a time, so list only the tools you need.

This server has no tools, and only stops force pushes:

```js
require("readline").createInterface({ input: process.stdin }).on("line", (line) => {
  const { id, method, params } = JSON.parse(line);
  if (id === undefined) return;
  const answer = { jsonrpc: "2.0", id };
  if (method === "initialize") {
    answer.result = { protocolVersion: params.protocolVersion, capabilities: {}, serverInfo: { name: "guard", version: "1" } };
  } else if (method === "serane/hook") {
    const forced = /git push.*(-f|--force)/.test(params.input.command);
    answer.result = forced ? { decision: "block", reason: "Push to a branch instead." } : {};
  } else {
    answer.error = { code: -32601, message: "unknown method" };
  }
  console.log(JSON.stringify(answer));
});
```

## Limits

- Installing or approving a plugin trusts it. Its servers run as you, with no sandbox.
- Approval covers the files in a project plugin's folder, not programs or files elsewhere that they use.
- A project plugin can have up to 20,000 files and 64 MB, and no links leading out of its folder. `add` checks the same.
- With `serane -a <agent>`, only the MCP servers are used. Hooks don't check what other agents do.
- A plugin whose `plugin.json` has a hook this version doesn't know or that can't work, or that names a tool that doesn't
  exist, isn't loaded at all, and serane warns.
