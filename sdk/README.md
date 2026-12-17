# Pikachu for Node.js

ESM, Node 20+, zero runtime dependencies. This private package drives the C++ agent over
ACP v1 (JSON-RPC lines on stdio). No native addon or bundled executable. Build on macOS
or Linux with CMake 3.20+, a C++20 compiler and libcurl development files. The default
build downloads QuickJS; add `-DPIKACHU_EXEC=OFF` at configure time to omit it.

From the repository root:

```sh
cmake -S . -B build
cmake --build build -j
export PATH="$PWD/build:$PATH"
npm ci --prefix sdk
npm run build --prefix sdk
npm test --prefix sdk
PIKACHU_TEST_BINARY="$PWD/build/pikachu" npm test --prefix sdk
```

The first test command uses a scripted executable; the second also runs a native
turn with a loopback model and a JS MCP tool. Neither needs credentials.
For real prompts [configure a provider](../docs/providers.md), e.g. set
`OPENAI_API_KEY` in your shell and `export PIKACHU_PROVIDER=openai`.

```sh
node sdk/examples/chat.mjs "Explain this project"
node sdk/examples/tools.mjs
npm run build:examples --prefix sdk
node sdk/dist/examples/session.js
```

From your app, `npm install /absolute/path/to/ax/sdk` **after building**. Use an
`.mjs` file or `"type": "module"`; TypeScript consumers should install `@types/node`.

```ts
import { Pikachu } from "@pikachu/sdk";

const client = await Pikachu.connect({ provider: "openai", model: "gpt-6.2-sol" });
try {
  const chat = await client.createSession({ cwd: ".", onPermission: () => "reject" });
  const reply = await chat.prompt("Explain this folder", {
    onEvent(event) {
      if (event.type === "text") process.stdout.write(event.text);
      if (event.type === "tool") console.error(event.toolCallId, event.status);
    }
  });
  console.log(reply.stopReason, reply.usage);
  console.log((await chat.prompt("Where should I start?")).text);
} finally {
  await client.close();
}
```

## Contract and limits

- `Pikachu.connect({ binary, provider, model, effort, approvals, env })` starts one
  `pikachu acp` process. All fields optional. `binary` defaults to `pikachu` on PATH.
  `env` overlays the host environment; ACP may load the login shell environment too.
  Use trusted workspaces and configuration. This is not a sandbox, browser SDK or tenant boundary.
- `createSession({ cwd, onPermission, mcpServers })` defaults to the current directory;
  authentication is checked here. Sessions can run concurrently; each accepts one
  prompt at a time. Use separate clients for different providers. No ACP resume
  or individual disposal: bound client lifetime to release sessions.
- SDK default `ask` still allows local reads and read-only commands. `auto` also allows
  ordinary local edits, builds and tests. `yolo` skips approvals. For requests the engine
  sends, show `toolCall` including its content and the offered `options`. Return `"allow"`
  once, `"always"` only for the offered session scope, or `"reject"` (default, also
  on handler failure). Async handlers supported. Treat model and tool data as untrusted.
- `prompt(text, { onEvent, signal })` takes text only. `onEvent` runs synchronously
  (no backpressure); correlate tool statuses by `toolCallId`. Text is accumulated
  separately from thoughts and tools. Tool output can be truncated or formatted as diffs.
  ACP includes notices and some provider failures in text even with `end_turn`.
  RPC failures reject with `RpcError`; process failure rejects outstanding calls.
- `session.cancel()` or aborting a live signal requests cooperative cancellation;
  wait for the prompt to settle before reuse. Already-aborted signals reject immediately.
  `await client.close()` rejects pending requests, closes stdin and waits for exit,
  escalating to TERM then KILL if necessary.
- [Application tools](examples/tools.mjs) are [stdio MCP servers](examples/warehouse.mjs)
  (`name`, `command`, `args`, `env`) or Streamable HTTP (`type: "http"`, `name`,
  `url`, `headers`). Environment entries and headers are arrays of `{name, value}`.
  ACP also loads user and trusted project MCP config. There is no ACP callback
  for direct JS functions; expose them through MCP. Authorize inputs server-side.

See [typed API](src/index.ts) and [local docs site](../site/README.md).
