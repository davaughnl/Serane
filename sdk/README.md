# SERANE for Node.js

A Node.js SDK for the [Serane coding agent](https://github.com/davaughnl/Serane). It drives a separately installed `serane` executable over ACP v1 (JSON-RPC over stdio). The SDK is ESM, requires Node.js 20 or later, and has no runtime dependencies or native addon.

## Install

> **Private preview: the SDK is not published to npm yet.** Do not expect `npm install serane-sdk` to work today.
> It will be published when it is ready for customers and users. Until then, use it from a checkout of this private
> repository (which requires access), as shown under [Development](#development), and depend on the local `sdk`
> folder from your application if you need to try it.

Build and configure the [Serane CLI](https://github.com/davaughnl/Serane#quick-start) separately and make sure `serane` is on your `PATH`. The SDK does not include the executable. Configure a [model provider](https://github.com/davaughnl/Serane/blob/master/docs/providers.md) before starting a session. TypeScript consumers also need `@types/node`.

SERANE is free and open source under the Apache License, Version 2.0. Bring your own provider API key or plan; you
pay that provider for model use, not SERANE.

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

- `Serane.connect({ binary, provider, model, effort, approvals, env })` starts one
  `serane acp` process. All fields optional. `binary` defaults to `serane` on PATH.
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
- [Application tools](https://github.com/davaughnl/Serane/blob/master/sdk/examples/tools.mjs) are [stdio MCP servers](https://github.com/davaughnl/Serane/blob/master/sdk/examples/warehouse.mjs)
  (`name`, `command`, `args`, `env`) or Streamable HTTP (`type: "http"`, `name`,
  `url`, `headers`). Environment entries and headers are arrays of `{name, value}`.
  ACP also loads user and trusted project MCP config. There is no ACP callback
  for direct JS functions; expose them through MCP. Authorize inputs server-side.

See [typed API](https://github.com/davaughnl/Serane/blob/master/sdk/src/index.ts) and [local docs site](https://github.com/davaughnl/Serane/tree/master/site).

## License

Copyright 2026 Govijr and Pikachu contributors; SERANE modifications copyright 2026 davaughnl. Licensed under the Apache License, Version 2.0.
