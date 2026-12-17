# JS / TS library

Embed Pikachu in a Node.js application with libpikachu. The package includes TypeScript declarations and uses the same C++ agent as the CLI.

## Local installation

Use Node.js 20+ with ES modules and [build Pikachu](/docs/installation) first. From the repository root:

```bash
npm ci --prefix sdk
npm run build --prefix sdk
export PATH="$PWD/build:$PATH"
```

The package is local and unpublished. From your Node project, install the built folder:

```bash
npm install /absolute/path/to/this/repo/sdk
```

## First prompt

Configure `OPENAI_API_KEY` or choose another [provider](/docs/providers). Save this as `chat.mjs` and run `node chat.mjs` in a trusted workspace.

```js
import { createPikachuAgent } from 'libpikachu'

const agent = createPikachuAgent({ provider: 'openai' })
try {
  const session = await agent.session()
  for await (const event of session.prompt('Explain this project')) {
    if (event.type === 'text_delta') process.stdout.write(event.delta)
  }
} finally {
  await agent.close()
}
```

The session keeps context between prompts. Requests that require approval are declined unless you provide a [permission handler](/docs/permissions).

## Offline demo

From the repository root, with `build/pikachu` and SDK dependencies installed:

```bash
npm run demo --prefix sdk
npm test --prefix sdk
```

The demo runs a scripted HTTP model on loopback and a JavaScript score lookup. The real engine calls the tool and streams a reply. No provider credentials are required.

## Runtime limits

Each session launches a local `pikachu acp` subprocess. This keeps native dependencies in the CLI and avoids a Node ABI binding. The host must support child processes, pipes, and the executable. Use a Node backend for browser clients. There is no WebAssembly build, persisted ACP resume, or image input here.
