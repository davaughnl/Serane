# libpikachu

Run Pikachu from TypeScript or JavaScript in Node.js (ESM). The package is private to this checkout. It contains no API client or second agent loop: the installed C++ executable handles model requests, context, permissions, built-in tools and MCP.

## Build and try it

Use Node.js 22+, npm, and macOS or Linux. From the repository root:

```sh
npm ci --prefix sdk
npm run build --prefix sdk
node sdk/examples/offline.mjs
```

The offline example uses the scripted ACP test peer to echo a prompt and simulate a denied write. No credentials, native binary or network service are needed after installation.

For the native engine, install CMake 3.20+, a C++20 compiler and libcurl development headers. This build leaves out the optional QuickJS `exec` tool so CMake doesn't need to download it:

```sh
cmake -S . -B build -DPIKACHU_EXEC=OFF
cmake --build build --target pikachu -j 4
export PIKACHU_BIN="$PWD/build/pikachu"
```

Set `OPENAI_API_KEY` in your environment or configure another [provider and model](../docs/providers.md) with `PIKACHU_PROVIDER` and `PIKACHU_MODEL`. The live examples read those variables and `PIKACHU_BIN` explicitly. They run in the current folder and may incur provider charges.

```sh
# Node 22.6+ with type stripping, or run the TypeScript through your own compiler
node --experimental-strip-types sdk/examples/stream.ts 'Where is the entry point?'
node sdk/examples/tools.mjs
```

In another application, after building the package, run `npm install /absolute/path/to/checkout/sdk`. Use ESM (`.mjs` or `"type": "module"`); for TypeScript use NodeNext or another resolution mode that supports package exports. Rebuild the local dependency after source changes.

```js
import { createPikachu } from 'libpikachu';

const agent = createPikachu({
  provider: 'openai', model: 'gpt-6.2-sol',
  binary: process.env.PIKACHU_BIN, // otherwise looks up pikachu on PATH
});
try {
  const session = await agent.session();
  for await (const event of session.prompt('Explain this project.')) {
    if (event.type === 'text_delta') process.stdout.write(event.delta);
    if (event.type === 'tool_call') console.error(event.toolCallId, event.title);
    if (event.type === 'tool_update') console.error(event.toolCallId, event.status);
    if (event.type === 'done') console.error(event.stopReason);
  }
} finally {
  await agent.close();
}
```

## API and lifecycle

See [the public types](src/index.ts) or `dist/index.d.ts` after building. `createPikachu(options)` returns a `Pikachu` immediately. `provider` and `model` are required. `cwd` defaults to the current folder; `env` overrides inherited variables. Use trusted executable paths, directories and configuration.

- `await agent.session()` lazily starts one `pikachu acp` subprocess per agent, negotiates ACP v1 over newline-delimited JSON-RPC on stdio, and opens a conversation. Reuse the session for follow-ups. Independent sessions may run concurrently but **share the same workspace, tools and OS identity**.
- `session.prompt(text)` is an async iterable of `PromptEvent`. Iteration starts the turn. Only one turn per session may run at a time. `tool_call` includes `kind` and `rawInput`; `tool_update` can carry text or diffs in `content`. Correlate by `toolCallId`. Thinking, configuration and other ACP notifications are not exposed. Consume promptly: events can queue in memory.
- `session.cancel()` signals the active turn. Breaking iteration also requests cancellation. Cancellation is cooperative; it doesn't reverse changes. A `done` event reports the native `stopReason`, not proof that a task succeeded: some provider errors are returned as text with `end_turn`. Startup, transport and RPC failures reject the operation.
- Always `await agent.close()` in `finally`. Closing is idempotent, rejects pending operations, closes stdin and waits for the child, with forced termination after one second. Recreate the agent after disconnection. ACP has no individual session disposal or resume here; rotate agents to bound session memory. CLI history is separate.

This integration avoids addon ABI coupling. Use a matching binary from this checkout; the engine is not bundled. Browser, edge and other runtimes without subprocess access are unsupported.

## Permissions and tools

The SDK passes `--approvals ask`. Workspace reads and some read-only commands can run without asking. When Pikachu asks, `onPermission({ sessionId, toolCall, options })` may return `'allow'` once or `'reject'`, or a promise of either. Missing, throwing or invalid handlers fail closed. Inspect `toolCall.rawInput` and `toolCall.content` before deciding. Don't authorize based on a title alone.

[The interactive JS example](examples/tools.mjs) registers an application tool and asks before granting a request. A `Tool` has a unique `name`, `description`, JSON `inputSchema` and `execute(input)` returning a string or promise of a string. When `tools` is nonempty, a bearer-authenticated MCP adapter listens on an ephemeral `127.0.0.1` port as server `app`. The native engine discovers and invokes tools via MCP. Requests are limited to 1 MiB. Avoid conflicting server names. For existing servers use `mcpServers`, e.g. `[{ name: 'catalog', command: '/absolute/path/to/server', args: [] }]` or `[{ name: 'catalog', type: 'http', url: 'http://127.0.0.1:8080/mcp' }]`.

Validate arguments and enforce authorization **in the tool**; the schema is descriptive. Tool results and error messages go to the model. Tool functions run in your process and may outlive cancellation or shutdown. Apply your own timeouts. The engine can load login shell settings, user MCP servers and trusted project settings. Stdio servers run at startup. Permissions are not a sandbox; isolate untrusted work in a separate OS environment and avoid forwarding sensitive events to clients.

## Tests

```sh
npm test --prefix sdk
PIKACHU_BIN="$PWD/build/pikachu" npm test --prefix sdk
```

Both build with TypeScript and run Node's test runner without API keys. With `PIKACHU_BIN` unset, the native tests skip. With it set, they use the real binary, temporary workspaces and an Anthropic-compatible loopback fixture. See also the [local documentation site](../site/README.md).
