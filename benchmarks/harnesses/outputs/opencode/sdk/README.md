# libpikachu

An unpublished, dependency-free Node.js client for the Pikachu C++ coding agent. It ships as an ES module with TypeScript declarations. Use Node.js 20+ on macOS or Linux and the `pikachu` binary from this checkout.

## Run locally

From the repository root, with CMake 3.20+, a C++20 compiler, and libcurl development headers:

```sh
cmake -S . -B build -DPIKACHU_EXEC=OFF
cmake --build build --target pikachu -j 4
npm ci --prefix sdk
npm test --prefix sdk
npm run demo --prefix sdk
```

This build skips the optional QuickJS download. Enable `PIKACHU_EXEC` if you want the `exec` tool. The tests and demo use a temporary project, a scripted Chat Completions endpoint on loopback, and `build/pikachu`. Set `PIKACHU_BIN` to an absolute path to test another build.

## Use in an app

Run `npm run build --prefix sdk` in this repository. In your own Node project, run `npm install /absolute/path/to/this/repo/sdk`. Put `pikachu` on PATH or pass an absolute path as `binary`. Configure [provider credentials](../README.md#providers) in the environment. Save as `chat.mjs`:

```js
import { createPikachuAgent } from 'libpikachu'

const agent = createPikachuAgent({
  provider: 'openai',
  model: process.env.PIKACHU_MODEL,
  approvals: 'ask',
  onPermission: () => 'reject'
})

try {
  const session = await agent.session({ cwd: process.cwd() })
  for await (const event of session.prompt('Where are the integration tests?')) {
    if (event.type === 'text_delta') process.stdout.write(event.delta)
    if (event.type === 'tool_call') console.error(event.title, event.rawInput)
    if (event.type === 'tool_call_update') console.error(event.toolCallId, event.status)
    if (event.type === 'done') console.log(event.stopReason, event.usage)
  }
} finally {
  await agent.close()
}
```

Run `node chat.mjs` in a trusted project. To exercise the included examples from this repository after `npm test --prefix sdk`:

```sh
export PIKACHU_BIN="$PWD/build/pikachu"
export PIKACHU_PROVIDER=openai
node sdk/examples/chat.js "Explain the build"
node sdk/dist/examples/review.js
```

The [JavaScript chat](examples/chat.js) and [TypeScript reviewer](examples/review.ts) use a real provider and can incur charges. The [offline example](examples/offline.js) demonstrates an application tool without contacting a hosted model.

## Integration contract

- `createPikachuAgent(options)` configures future sessions. `await agent.session({ cwd })` spawns `pikachu acp`, negotiates ACP v1 over newline-delimited JSON-RPC, and creates an in-memory session. Provider and model pass through as CLI arguments. This keeps native builds and the tool loop in the CLI. No Node ABI binding is required.
- Each session owns a child because this engine has no individual ACP session disposal method. Budget one process per conversation. Use `await session.close()` when finished or `await agent.close()` to close all. Session IDs cannot resume a conversation after exit. Use a Node backend for web clients. The library requires subprocesses and accepts text prompts only.
- Iterate `session.prompt(text)` to begin a turn. Consume [events](../site/pages/events.md) promptly; the stream buffers in memory. Use one active prompt per session. `session.cancel()` requests cooperative cancellation. Breaking iteration cancels and waits up to two seconds before closing an unresponsive session. Transport and RPC failures throw. Engine errors can appear as text followed by `end_turn`.
- `onPermission` receives the tool input, display content, and options. Return `allow`, `reject`, `cancel`, or `always` when offered. Missing, invalid, or throwing handlers deny requests. The SDK defaults to `ask`; routine reads may run without a callback. The workspace and approvals are not a security boundary. The process inherits environment variables, loads login shell settings, and can start user or trusted project MCP servers. Isolate untrusted work at the OS level.
- `tools` exposes functions through a token-protected loopback HTTP MCP server per session. Reserve the server name `app`. Allow loopback connections. Validate model input and enforce permissions in each function; schemas describe input but do not validate it. Return text, honor the abort signal, and avoid exposing secrets. See [application tools](../site/pages/tools.md).

See [public types](src/types.ts), [API reference](../site/pages/api.md), and [permission handling](../site/pages/permissions.md).
