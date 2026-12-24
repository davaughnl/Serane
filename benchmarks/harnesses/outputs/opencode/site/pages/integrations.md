# ACP and MCP

Serane uses ACP for conversations with an editor or app, and MCP for tools supplied by other programs.

## Connect an editor

Configure an ACP client to start `serane` with the argument `acp`. Use an absolute executable path when the editor has a different PATH. Standard input and output carry newline-delimited JSON-RPC.

```bash
serane acp -s openai
```

The [Node library](/docs/library) handles initialization, sessions, updates, permissions, and shutdown for you.

## Drive another agent

```bash
serane agents
serane -a codex
```

Install and sign in to the external agent first. `-a` delegates the task to another agent with its own tools. `-s` selects a model provider for Serane's own agent.

## Connect tools

Configure MCP servers in `~/.serane/mcp.json` or a trusted project's `.mcp.json`. For a local stdio server, replace the path with your server script:

```json
{
  "mcpServers": {
    "inventory": { "command": "node", "args": ["/path/to/inventory.js"] }
  }
}
```

Run `serane mcp` to connect and inspect tools. Review the commands first: starting a server can execute code. In Node you can also [register tools directly](/docs/tools).
