# libpikachu

An ESM library for Node.js 20+ on macOS and Linux. Includes TypeScript declarations and has no runtime npm dependencies. This package is local to the checkout; there is no registry install or bundled executable.

## Try it without credentials

From the **repository root**, with a C++20 compiler, CMake, libcurl development files, Node.js and npm:

```sh
cmake -S . -B build -DPIKACHU_EXEC=OFF
cmake --build build --target pikachu -j
npm ci --prefix sdk
npm test --prefix sdk
PIKACHU_BIN="$PWD/build/pikachu" node sdk/examples/offline.mjs
PIKACHU_BIN="$PWD/build/pikachu" npm test --prefix sdk
```

The default suite uses an ACP fixture. Setting PIKACHU_BIN adds a real-engine test. The [offline demo](examples/offline.mjs) uses a temporary workspace and a loopback Anthropic-format fixture. It asks the engine to call an application-defined price lookup tool and checks that the result reaches the next model request. It doesn't test model quality. The build flag omits the optional QuickJS exec tool; omit the flag for a standard build.

## Use in a project

Build as above, then run `npm install /absolute/path/to/checkout/sdk` **in your Node application**. Use ESM (.mjs or type: module). Install pikachu on PATH or specify the path to the executable. Set the provider credential, e.g. ANTHROPIC_API_KEY, in your environment.

```js
import { createAgent } from "libpikachu";

const agent = await createAgent({
  executable: process.env.PIKACHU_BIN,
  provider: "anthropic",
  model: process.env.PIKACHU_MODEL, // omit for the configured default
  approvals: "ask"
});
try {
  const session = await agent.session({
    cwd: process.cwd(),
    onPermission({ toolCall }) {
      console.error("Denied", JSON.stringify(toolCall));
      return "reject";
    }
  });
  for await (const event of session.stream("Explain this repository.")) {
    if (event.type === "text") process.stdout.write(event.delta);
    if (event.type === "tool_call") console.error(event.title);
    if (event.type === "tool_update") console.error(event.toolCallId, event.status);
    if (event.type === "done") console.error(event.stopReason, event.usage);
  }
  const reply = await session.prompt("Where are the tests?");
  console.log(reply.text);
} finally {
  await agent.close();
}
```

For live examples from the checkout, put pikachu on PATH, then run `node sdk/examples/stream.mjs` or `npm run review --prefix sdk` ([TypeScript](examples/review.ts)). They default to anthropic; use PIKACHU_PROVIDER and PIKACHU_MODEL to select another configured provider/model. See [providers](../README.md#providers).

## Integration contract

- **One subprocess per agent.** The client speaks newline-delimited JSON-RPC to [pikachu acp](../src/acp_agent.cpp), protocol v1. No C++ ABI coupling, native Node addon, browser support or separate daemon. Use a matching checkout. The process inherits the Node environment with optional `env` overrides. Pikachu also loads login shell settings. Initialization times out after 15 seconds; authentication is checked at session creation.
- **One turn per session.** Reuse a session for follow-ups; separate sessions can run concurrently but can still mutate the same files. ACP does not expose session disposal, persistence or resume. Rotate agents to limit retained sessions. A session binds a working directory, not a sandbox.
- **Streaming.** See [event types](src/types.ts). Iteration starts the request. Consume promptly: updates buffer in memory. Text can include engine diagnostics; a successful RPC with end_turn does not guarantee the task succeeded. Tool output may be truncated by ACP. RPC errors throw RpcError; transport failures reject pending requests.
- **Cancellation and shutdown.** Call `session.cancel()` and wait for the turn to settle. Breaking the stream early also requests cooperative cancellation. It cannot undo side effects. Await `agent.close()` in finally: it rejects outstanding requests, closes stdin, waits for exit and forces termination after two seconds. Calls are idempotent.
- **Permissions.** The SDK sets ask explicitly (CLI default: auto). Reads and certain commands still run without prompting. For engine requests, return allow, reject, cancel, or always if offered, synchronously or asynchronously. Inspect toolCall and the offered scope in options. No handler, errors and unsupported choices deny access. Do not use yolo for untrusted work. Use OS-level isolation and restrict credentials for server deployments.
- **Tools.** Pass `mcpServers` to session. For stdio, use an absolute command and script path as in [stream.mjs](examples/stream.mjs). [tools.mjs](examples/tools.mjs) uses serveTools in a separate process. This minimal MCP helper processes text tool calls serially. Validate arguments in run; schemas are descriptive, stdout is protocol-only, and thrown messages reach the model. The engine may also start configured user and trusted project servers. Only use trusted configurations.
- **Live app state.** ACP accepts MCP server descriptors, not JavaScript closures. For shared state expose an authenticated MCP HTTP endpoint with `{ type: "http", name, url, headers: [{ name, value }] }`. Direct callbacks would need an RPC bridge or an additional engine protocol.

For searchable CLI documentation, examples and the API reference, [run the local site](../README.md#nodejs-library-and-docs).
