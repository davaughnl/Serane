// Shared snippets keep the landing page, guides and search index in sync.
const build = `cmake -S . -B build -DPIKACHU_EXEC=OFF
cmake --build build --target pikachu -j 4
export PATH="$PWD/build:$PATH"
pikachu --version`;
const firstTurn = `import { createPikachu } from 'libpikachu'

const agent = createPikachu({ provider: 'openai', model: 'gpt-6.2-sol' })
try {
  const session = await agent.session()
  for await (const event of session.prompt('Explain this project')) {
    if (event.type === 'text_delta') process.stdout.write(event.delta)
  }
} finally {
  await agent.close()
}`;
const guides = {
  overview: [
    'Getting started',
    'What is Pikachu?',
    'Pikachu is a coding agent written in C++20. Run it in a terminal or give your Node.js app the same agent through a typed JavaScript library.',
    '## How it works',
    'Start in a project folder and ask a question. Pikachu sends the prompt and relevant context to your model provider. The model can request tools to search files, read code, make edits and run commands. Pikachu checks permissions, runs the tools locally and returns results to the model.',
    'The engine runs on your machine. That does not mean your data stays there. Check your provider and workspace before sharing source code or tool output.',
    '## Pick an interface',
    'Use the [CLI](#cli) for an interactive conversation, a single prompt or a saved session. Start with [installation](#install) and [provider setup](#providers).',
    'Use [libpikachu](#library) to stream replies into your own UI, control permission decisions and register [application tools](#tools). Both interfaces need the native executable.',
    '## Project instructions',
    'Put build commands and repository conventions in `AGENTS.md` at the project root. For instructions that apply across projects, use `~/.pikachu/AGENTS.md`. Review instructions and tools before running in an unfamiliar project.',
  ],
  install: [
    'Getting started',
    'Installation',
    'Build from the repository root on macOS or Linux. You need a C++20 compiler, CMake 3.20 or later and libcurl development headers. The CLI itself does not require Node.js.',
    '## Build the CLI',
    { sh: build },
    'This puts the build directory on PATH for the current shell. The example disables the optional QuickJS `exec` tool to avoid fetching its source. To include it, configure with `-DPIKACHU_EXEC=ON` and rebuild. The JavaScript library works either way.',
    '## Run a prompt',
    'Set up a [provider](#providers) first. With `OPENAI_API_KEY` already in your environment, run:',
    { sh: `pikachu -p openai --approvals ask "How do I run the tests?"` },
    'If the executable is not found, run `./build/pikachu` from the checkout or set the library’s `binary` option to its absolute path.',
  ],
  providers: [
    'Getting started',
    'Providers & models',
    'Select the service with `-p` and a model ID with `-m`. The library passes its `provider` and `model` options to those same flags. Models and credentials depend on your account.',
    '## Connect an account',
    'Set `OPENAI_API_KEY` for `openai`, `ANTHROPIC_API_KEY` for `anthropic`, `AI_GATEWAY_API_KEY` for `vercel` or `XAI_API_KEY` for `xai`. Keep keys in the server environment, not in client JavaScript or source control.',
    {
      sh: `pikachu models -p openai
pikachu -p openai -m gpt-6.2-sol`,
    },
    'For ChatGPT sign-in, run `pikachu login`, then `pikachu -p chatgpt`. Availability depends on your account. Use `pikachu logout` to revoke the session.',
    '## Custom endpoints',
    'Set `OPENAI_BASE_URL` for a compatible Responses API. For a different protocol, define a provider in `~/.pikachu/models.json` or point `PIKACHU_MODELS_FILE` at your configuration. For example, replace the model ID with one served by your local Chat Completions server:',
    {
      json: `{
  "providers": {
    "local": {
      "api": "openai-completions",
      "baseUrl": "http://127.0.0.1:1234/v1",
      "requiresKey": false,
      "models": [{ "id": "my-model" }]
    }
  }
}`,
    },
    'Run `pikachu -p local -m my-model -e default` to leave reasoning effort to the provider.',
  ],
  cli: [
    'Command line',
    'CLI quick start',
    'After [building Pikachu](#install), open your project and start an interactive session. Omit the prompt to keep the terminal open for follow-ups.',
    { sh: `pikachu -p openai --approvals ask` },
    '## One-shot prompts',
    {
      sh: `pikachu -p openai "Where are CLI flags parsed?"
pikachu -p openai --max-turns 5 "Summarize the test suite"`,
    },
    'The CLI defaults to `auto` unless configured otherwise. For more control over edits and commands use `--approvals ask`. Read [permissions](#permissions) before automating prompts.',
    '## Interactive commands',
    'Use `/model` to choose a model and `/effort` to change reasoning effort. `/approvals` changes the approval mode. `/history` shows earlier conversations. Use `/compact` to summarize long context.',
    '## Connect other tools',
    'Run `pikachu mcp` to list configured MCP tools. Use `pikachu agents` to inspect ACP agents or `pikachu acp` to serve the native agent over standard input and output. Run `pikachu --help` for all flags.',
  ],
  history: [
    'Command line',
    'Saved sessions',
    'The CLI saves conversations under `~/.pikachu/sessions` unless you pass `--no-save`. This is separate from the in-memory sessions in the Node.js library.',
    '## Continue a conversation',
    {
      sh: `pikachu sessions
pikachu -c
pikachu -r`,
    },
    '`-c` continues the latest conversation in this folder. `-r` opens the session picker. To select a specific conversation, pass `--session` followed by its ID.',
    '## Try a different approach',
    'Run `pikachu -c --fork` to continue a copy. Add `--at 2` to keep only its first two turns. Forking copies conversation context, not the project files. Review your working tree before switching approaches.',
  ],
  library: [
    'Node.js library',
    'Library quick start',
    'Embed Pikachu in a Node.js application with `libpikachu`. The package is local to this checkout. It includes TypeScript declarations, has no runtime npm dependencies and does not bundle the native binary.',
    '## Build locally',
    'Use Node.js 22 or newer and npm. Follow [installation](#install) to add `pikachu` to PATH, then run these commands in the repository root:',
    {
      sh: `npm ci --prefix sdk
npm run build --prefix sdk
npm test --prefix sdk`,
    },
    'In a separate application, install the built package from its local directory. Replace the path below with your checkout path.',
    { sh: `npm install /absolute/path/to/checkout/sdk` },
    '## Stream your first reply',
    'Save this as `ask.mjs` in your app. Set `OPENAI_API_KEY`, choose an available model and run `node ask.mjs` from a trusted project directory.',
    { js: firstTurn },
    '## Runtime boundary',
    'One agent shares one native `pikachu acp` child across sessions. It speaks ACP v1 over newline-delimited JSON-RPC. This avoids a native addon or a second implementation of the model loop. Use a binary from the same checkout.',
    'Run on a host that allows subprocesses. Browsers and edge runtimes without Node.js process APIs cannot run this library. Keep the agent on your server and forward only the events your UI needs.',
  ],
  streaming: [
    'Node.js library',
    'Sessions & streaming',
    'Create a session per conversation. Reuse it to send follow-ups with context. Different sessions can run in parallel, but each session handles one prompt at a time.',
    '## Listen for tools',
    'Inside the quick start’s `try` block, replace the prompt loop with the following. Match tool calls to updates by `toolCallId`.',
    {
      js: `for (const prompt of ['Find the entry point', 'What calls it?']) {
  for await (const e of session.prompt(prompt)) {
    switch (e.type) {
      case 'text_delta': process.stdout.write(e.delta); break
      case 'tool_call': console.log(e.toolCallId, e.title); break
      case 'tool_update': console.log(e.toolCallId, e.status); break
      case 'done': console.log(e.stopReason); break
    }
  }
}`,
    },
    '## Stop and clean up',
    'Call `session.cancel()` to request cancellation of the active turn. Keep consuming the stream until it settles. Always `await agent.close()` in a `finally` block, including on startup or stream errors.',
    'The native ACP server does not load or individually dispose of sessions. Closing the agent ends all conversations and releases the process. Bound agent lifetimes in long-running services.',
  ],
  permissions: [
    'Node.js library',
    'Permissions',
    'The SDK starts Pikachu in `ask` mode. Reads and read-only commands in the workspace can run without a callback. When the engine requests permission, the SDK rejects by default.',
    '## Review a request',
    'Pass `onPermission` when creating the agent. Inspect the full input and any proposed diffs, not just the display title. Return `allow` for this request only or `reject` to decline.',
    {
      js: `import { createPikachu } from 'libpikachu'
import { createInterface } from 'node:readline/promises'

const ui = createInterface({ input: process.stdin, output: process.stdout })
const agent = createPikachu({
  provider: 'openai', model: 'gpt-6.2-sol',
  async onPermission({ toolCall }) {
    console.log(JSON.stringify(toolCall, null, 2))
    return await ui.question('Allow once? [y/N] ') === 'y' ? 'allow' : 'reject'
  }
})`,
    },
    'Use this with the quick start’s prompt loop. Close the interface with `ui.close()` in `finally` as well. Serialize requests when sharing a terminal between sessions.',
    '## Trust boundary',
    'Permissions are not a sandbox. The child inherits the host environment and may read login shell settings, user MCP configuration and trusted project configuration. Use isolated workspaces and separate OS credentials for untrusted workloads. Do not expose raw tool events or permission callbacks to unauthorized clients.',
  ],
  tools: [
    'Node.js library',
    'Application tools',
    'Register JavaScript functions through `tools`. The SDK serves them to the engine as the `app` MCP server on an authenticated loopback HTTP port. This requires permission to listen locally.',
    '## Define a tool',
    'This example returns a public build label. Validate inputs inside the function. The schema describes the interface to the model, not a runtime security check.',
    {
      js: `const agent = createPikachu({
  provider: 'openai', model: 'gpt-6.2-sol',
  tools: [{
    name: 'build_label',
    description: 'Return the public build label',
    inputSchema: { type: 'object', properties: {}, additionalProperties: false },
    execute() { return 'preview-42' }
  }]
})`,
    },
    'Add a [permission handler](#permissions) to approve the call when asked. See `sdk/examples/tools.mjs` for a complete example. The model decides which tools to call.',
    '## Limits',
    'Tools are shared across sessions and execute in your Node.js process. Return a string or a promise of one. Do not include secrets in results or errors. Cancelling a prompt cannot undo side effects or stop arbitrary JavaScript already running.',
    'For standalone MCP servers, use `mcpServers` instead. Only connect trusted servers: stdio commands run locally at session startup.',
  ],
  api: [
    'Node.js library',
    'API reference',
    'Import named exports from `libpikachu` in ESM. The build emits declarations alongside JavaScript in `sdk/dist`.',
    '## createPikachu(options)',
    'Returns a `Pikachu` agent. Pass `provider` and `model` as strings. Optional `binary` selects the executable (default `pikachu`), `cwd` sets the project directory, and `env` supplies child environment overrides.',
    '`onPermission` receives a `PermissionRequest` with `sessionId` and `toolCall`. Return `allow` or `reject`, synchronously or asynchronously. `tools` accepts [JavaScript tools](#tools). `mcpServers` accepts ACP server descriptions.',
    '## Agent and session',
    '`await agent.session()` creates a `Session` with a read-only `id`. Iterate `session.prompt(text)` with `for await`. Call `session.cancel()` to signal the active prompt. `await agent.close()` shuts down all sessions.',
    '## PromptEvent',
    '`text_delta` carries `delta`. `tool_call` provides `toolCallId`, `title`, `kind` and `rawInput`. `tool_update` reports `toolCallId`, `status` and optional `content`.',
    '`done` includes `stopReason`, for example `end_turn`, `max_tokens` or `cancelled`. The engine can report model errors as text and still finish with `end_turn`. Check the actual result before relying on changes. Handle thrown startup, RPC and transport errors with `try` / `catch`.',
  ],
};
