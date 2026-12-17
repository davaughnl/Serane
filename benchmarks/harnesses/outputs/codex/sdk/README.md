# libpikachu

Embed this checkout's C++ coding agent in Node.js 20+ using ESM. The TypeScript build emits JavaScript and declarations. There are no runtime npm dependencies.

## Build and test

Run from the repository root on macOS or Linux with CMake 3.20+, a C++20 compiler, libcurl development files and npm.

```sh
cmake -S . -B build -DPIKACHU_PIXEL_UI=OFF
cmake --build build --target pikachu -j 4
export PATH="$PWD/build:$PATH"
cd sdk
npm ci
npm test
```

Tests build the package and the TypeScript example, run ../build/pikachu in temporary workspaces and serve scripted Chat Completions over loopback. No API credentials or provider login required. The package is private. After building, run `npm install /absolute/path/to/ax/sdk` in a consuming project.

## Run the examples

From sdk, with the executable on PATH, use `pikachu login` for ChatGPT or set PIKACHU_PROVIDER and the relevant [credentials](../README.md#providers). Optionally set PIKACHU_MODEL. Live prompts may incur provider costs.

```sh
node dist/examples/stream.js
node examples/chat.js
```

[stream.ts](examples/stream.ts) follows two turns in one session. [chat.js](examples/chat.js) starts a release lookup [tool server](examples/tools.js) and asks for interactive approval. Review the full input before accepting.

```js
import { createAgent } from 'libpikachu'

const agent = createAgent({
  provider: 'groq',
  model: 'openai/gpt-oss-120b',
  approvals: 'ask',
  onPermission: () => 'reject'
})

try {
  const session = await agent.session({ cwd: process.cwd() })
  for await (const event of session.prompt('Explain README.md')) {
    if (event.type === 'text') process.stdout.write(event.delta)
    if (event.type === 'tool') console.error(event.id, event.title)
    if (event.type === 'tool_update') console.error(event.id, event.status)
    if (event.type === 'done') console.error(event.stopReason, event.usage)
  }
} finally {
  await agent.close()
}
```

## Integration contract

- Each session launches `pikachu acp` with the selected provider, model and approval mode. Set binary to an absolute executable path to override PATH. The SDK uses ACP v1 JSON-RPC over pipes, so it needs no Node native ABI binding. Use the matching executable. Browsers and edge runtimes without subprocess support cannot host it.
- Each process owns one conversation. Session startup has a 30-second deadline. Reuse a session for follow-ups. Separate sessions can run concurrently, but can affect the same files. ACP does not restore chats. Prompts are text only.
- Consume prompt iterators promptly. Events buffer in memory. Match tools by id. The engine may truncate results and send notices or provider errors as text even with end_turn. Transport and RPC errors throw. Inspect changes independently.
- Call session.cancel() during a turn or break iteration to request cancellation. A stalled early return closes the session after 2.5 seconds. Await session.close() or agent.close() to reject pending work, end stdin and wait for exit with a 2.5-second kill fallback. Host callbacks must clean up their own resources.
- The SDK defaults to ask. Reads in the workspace may still run automatically. Return allow, reject or an offered always from onPermission. Missing or failing handlers reject. The CLI default auto allows edits, builds and tests. Yolo skips checks.
- Use trusted workspaces. The child inherits your environment plus env overrides, reads login shell settings and may start configured MCP servers. Permissions do not isolate files, secrets or network access. Model input and tool results may leave your machine.
- Pass mcpServers to session() for application tools. Use serveTools in a separate stdio worker, or provide a running HTTP MCP endpoint for shared state. Validate inputs yourself, reserve stdout for RPC and log to stderr. Direct in-process host callbacks would require a new engine bridge or a host MCP service.

Open [the static site](../website/index.html) directly in a browser for the CLI and API guides. No web server or build step is required.
