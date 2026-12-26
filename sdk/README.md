<img src="../docs/assets/logo-readme.png" alt="serane" width="220">

# Serane for Node.js

Drive the [Serane coding agent](https://github.com/davaughnl/Serane) from Node.js 20 or later. The SDK runs a
separately installed `serane` over ACP v1 (JSON-RPC on stdio). It is ESM, with no runtime dependencies or native addon.

## Install

The npm package ships with the SDK release. Until then, build the SDK from a repository checkout (see
[Development](#development)) and depend on the local `sdk` folder.

The SDK does not include the executable: [set up the Serane CLI](https://github.com/davaughnl/Serane#quick-start), put
`serane` on your `PATH` and configure a [model provider](https://github.com/davaughnl/Serane/blob/master/docs/providers.md).
TypeScript projects also need `@types/node`.

Serane is free and open source under the Apache License, Version 2.0. You bring your own provider API key or plan and
pay that provider for model use, not Serane.

## Use

Use an `.mjs` file or set `"type": "module"` in your project. The example below uses the OpenAI provider; set `OPENAI_API_KEY` first.

```ts
import { Serane } from "serane-sdk";

const client = await Serane.connect({ provider: "openai", model: "gpt-6.2-sol" });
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

## Development

From the repository root:

```sh
cmake -S . -B build
cmake --build build -j
npm ci --prefix sdk
npm test --prefix sdk
SERANE_TEST_BINARY="$PWD/build/serane" npm test --prefix sdk
```

The first test uses a scripted executable; the second also runs a native turn with a loopback model and a JavaScript MCP tool. Neither needs credentials. See the [examples](https://github.com/davaughnl/Serane/tree/master/sdk/examples) for more.

## Contract and limits

- `Serane.connect({ binary, provider, model, effort, approvals, env })` starts one `serane acp` process. All fields
  are optional; `binary` defaults to `serane` on `PATH`. `env` overlays the host environment, and ACP may also load the
  login shell's. Use trusted workspaces and configuration: this is not a sandbox, browser SDK or tenant boundary.
- `createSession({ cwd, onPermission, mcpServers })` defaults to the current directory and checks authentication.
  Sessions run concurrently, one prompt at a time each. Use separate clients for different providers. There is no ACP
  resume or per-session disposal, so close the client to release its sessions.
- Approvals default to `auto`, which allows ordinary local edits, builds and tests. `ask` still allows local reads and
  read-only commands; `read` also allows reads outside the workspace; `sudo` skips approvals.
- When the engine asks permission, show the `toolCall` (with its content) and the offered `options`. Return `"allow"`
  for once, `"always"` only for the offered session scope, or `"reject"`, which is the default and also applies when the
  handler fails. Handlers may be async. Treat model and tool data as untrusted.
- `prompt(text, { onEvent, signal })` takes text only. `onEvent` runs synchronously (no backpressure); match tool
  statuses by `toolCallId`. `reply.text` holds text, not thoughts or tools. Tool output can be truncated or formatted as
  diffs. ACP puts notices and some provider failures in the text, even with `end_turn`. RPC failures reject with
  `RpcError`, and a process failure rejects outstanding calls.
- `session.cancel()` or aborting the signal requests cooperative cancellation; wait for the prompt to settle before
  reusing the session. An already-aborted signal rejects immediately. `await client.close()` rejects pending requests,
  closes stdin and waits for exit, escalating to TERM then KILL.
- [Application tools](https://github.com/davaughnl/Serane/blob/master/sdk/examples/tools.mjs) are
  [stdio MCP servers](https://github.com/davaughnl/Serane/blob/master/sdk/examples/warehouse.mjs) (`name`, `command`,
  `args`, `env`) or Streamable HTTP ones (`type: "http"`, `name`, `url`, `headers`); `env` and `headers` are arrays of
  `{name, value}`. ACP also loads user and trusted project MCP config. It has no callback for plain JS functions, so
  expose them through MCP and authorize their inputs server-side.

See [typed API](https://github.com/davaughnl/Serane/blob/master/sdk/src/index.ts) and [SDK docs](https://serane.vercel.app/docs/sdk).

## License

Licensed under the Apache License, Version 2.0; see LICENSE and NOTICE.
