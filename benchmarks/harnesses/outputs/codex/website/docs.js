const build = `cmake -S . -B build -DPIKACHU_PIXEL_UI=OFF
cmake --build build --target pikachu -j 4
export PATH="$PWD/build:$PATH"
pikachu --help`
const install = `cd sdk
npm ci
npm run build
npm test`
const sample = `import { createAgent } from 'libpikachu'

const agent = createAgent({ provider: 'chatgpt' })
try {
  const session = await agent.session()
  for await (const event of session.prompt('Explain this project')) {
    if (event.type === 'text') process.stdout.write(event.delta)
  }
} finally {
  await agent.close()
}`
const cli = `pikachu login
pikachu -p chatgpt --approvals ask "Explain this project"`
const tools = `import { serveTools } from 'libpikachu'

await serveTools({
  status: {
    description: 'Get the current build status',
    inputSchema: { type: 'object', properties: {} },
    run() { return 'Passing' }
  }
})`
const pages = {
 overview: ['Getting started', 'What is Pikachu?',
  'Pikachu is a coding agent written in C++20. Ask a question about a repository or give it a change to make. It can read files, edit code and run commands while you work.',
  ['Two ways to use it','Start the CLI in a project, or use libpikachu to give a Node.js application its own conversations. Both run the same native agent. The library starts the executable for you and streams structured events over standard I/O.'],
  ['Your first prompt','After building the binary, sign in with a supported ChatGPT plan and ask for a tour. For an API key or a local endpoint, see [providers].',cli],
  ['Where code goes','The agent works on local files. Prompts, tool results and context can go to your chosen provider. Work in a trusted checkout and review [permissions] before letting the agent make changes.']],
 setup: ['Getting started','Installation',
  'Start in the repository root on macOS or Linux. Install CMake 3.20 or later, a C++20 compiler and libcurl development headers. Use a recent toolchain with C++20 standard library support.',
  ['Build the CLI','This builds the text interface. The PATH change lasts for the current shell. The optional pixel interface requires macOS, AXTUI sources, zlib and a compatible terminal.',build],
  ['Connect a provider','Use [providers] to choose credentials. For ChatGPT, the login command opens a browser.',cli],
  ['Build the library','From the same repository root, use Node.js 20+ and npm. The integration tests use build/pikachu and an ephemeral HTTP server on loopback. You can skip login to run them.',install]],
 cli: ['Command line','Using the CLI',
  'Start Pikachu in the folder you want it to work in. Pass a quoted prompt for a single task, or leave it out for an interactive conversation.',
  ['Interactive mode','Sign in first or configure an API key. In the session use /model to select a model, /usage for token counts, /compact to summarize context and /exit to leave.', 'pikachu -p chatgpt --approvals ask'],
  ['One task','Limit the number of model requests per prompt with --max-turns. The CLI defaults to auto, which allows edits without a prompt.', 'pikachu -p chatgpt --approvals ask --max-turns 5 "Review the tests"'],
  ['Project history','List saved conversations, continue the latest or choose one to resume. Use --no-save to skip conversation storage. Undo and redo concern file changes, and cannot reverse external effects.', 'pikachu sessions\npikachu --continue\npikachu --resume\npikachu undo\npikachu redo'],
  ['Other agents and tools','List available agents, drive one through ACP, or inspect configured MCP servers. The acp subcommand reserves stdout for JSON-RPC.', 'pikachu agents\npikachu -a codex\npikachu mcp\npikachu --help']],
 providers: ['Command line','Models & providers',
  'Select the provider with -p and the model with -m. The corresponding environment variables are PIKACHU_PROVIDER and PIKACHU_MODEL. Omit the model to use the provider default.',
  ['ChatGPT','Use pikachu logout to clear the saved login. The codex provider alias also uses this login.', 'pikachu login\npikachu models -p chatgpt'],
  ['API keys','Set OPENAI_API_KEY for openai, ANTHROPIC_API_KEY for anthropic or GROQ_API_KEY for groq in the launching environment. Keep credentials out of source control.', 'pikachu models -p groq\npikachu -p groq -m openai/gpt-oss-120b "Explain the build"'],
  ['Custom endpoints','Add a provider to ~/.pikachu/models.json or point PIKACHU_MODELS_FILE at your own file. This example requires a running Chat Completions server that serves coder and supports streaming and tools. Select it with -p local.', `{
  "providers": {
    "local": {
      "api": "openai-completions",
      "baseUrl": "http://127.0.0.1:8000/v1",
      "requiresKey": false,
      "models": [{ "id": "coder", "contextWindow": 32768 }]
    }
  }
}`]],
 library: ['Node.js library','Quick start',
  'libpikachu is a local ESM package for JavaScript and TypeScript. It includes declarations and has no runtime npm dependencies. You need the matching Pikachu executable on PATH or an explicit binary path.',
  ['Local installation','Follow [setup] first. In your consuming Node project install the built directory by path. The package is unpublished.', 'npm install /absolute/path/to/ax/sdk'],
  ['Stream a reply','Run pikachu login first. Save this as demo.mjs and run node demo.mjs in a trusted project. A session starts a native process. Always close the agent, including on failure.',sample],
  ['Choose a model','Here is the configuration for a specific Groq model. Export GROQ_API_KEY first. The env option overlays the child environment.',`const agent = createAgent({
  provider: 'groq',
  model: 'openai/gpt-oss-120b',
  binary: '/absolute/path/to/build/pikachu',
  approvals: 'ask'
})`]],
 sessions: ['Node.js library','Sessions & events',
  'Reuse a session for follow-up prompts. Each session has a distinct id and its own process. Sessions can run in parallel, but share files if you point them at the same folder.',
  ['Run a turn','Inside the quick start try block, replace the session and loop with the following. Iteration starts the prompt. Only one prompt can run at a time per session.',`const session = await agent.session({ cwd: process.cwd() })
for (const question of ['Find the entry point', 'What calls it?']) {
  for await (const event of session.prompt(question)) {
    switch (event.type) {
      case 'text': process.stdout.write(event.delta); break
      case 'thought': console.debug(event.delta); break
      case 'tool': console.log(event.id, event.title, event.input); break
      case 'tool_update': console.log(event.id, event.status, event.content); break
      case 'done': console.log(event.stopReason, event.usage); break
    }
  }
}`],
  ['Reading the stream','Match tool and tool_update by id. Updates carry in_progress, completed or failed and ACP content blocks, including diffs or truncated text. The done event reports usage in tokens. ACP sends some provider errors and warnings as text, so end_turn alone does not prove success. Transport and RPC errors throw.'],
  ['Cancellation and cleanup','Call session.cancel() during a turn and keep reading for the stop reason. Breaking the loop requests cancellation and closes the process if the turn stalls. Await session.close() to release one process or agent.close() to release all. Conversations cannot resume after shutdown.']],
 permissions: ['Node.js library','Permissions',
  'The SDK explicitly selects ask. The engine can still read inside the workspace. The CLI defaults to auto, which also permits edits, builds and tests. The yolo mode bypasses approval prompts.',
  ['Decide each request','Return allow for one action or reject to decline. Return always only if offered and you understand its session scope. Missing callbacks, thrown errors and unsupported answers deny the request.',`const agent = createAgent({
  provider: 'chatgpt',
  approvals: 'ask',
  async onPermission({ sessionId, toolCall, options }) {
    console.error(sessionId, toolCall.title, toolCall.rawInput)
    return 'reject'
  }
})`],
  ['Trust boundary','Show the full input and content to reviewers. Titles are for display. Approval modes are not an OS sandbox. The process inherits environment variables, loads login shell settings and can launch user-configured or trusted project MCP servers. Isolate untrusted workloads separately.']],
 tools: ['Node.js library','Custom tools',
  'Pikachu accepts MCP servers over stdio or HTTP. Application tools run in a separate process or service. ACP does not register callbacks in the host process.',
  ['Define a tool','Save as tools.mjs in your Node project. Reserve stdout for JSON-RPC and log to stderr. Validate arguments in run before using them. The schema describes inputs to the model.',tools],
  ['Attach it','In the quick start, replace the session creation with this snippet and ask for the build status. Supply an onPermission handler to review requests. The default rejects requests that require approval.',`const session = await agent.session({
  mcpServers: [{
    name: 'build',
    command: process.execPath,
    args: [process.cwd() + '/tools.mjs']
  }]
})`],
  ['Run the example','From sdk after building, use a configured provider. The example connects a release lookup tool. For access to live application state, supply an HTTP MCP endpoint with type, name, url and optional headers.', 'node examples/chat.js']],
 api: ['Node.js library','API reference',
  'Import createAgent and serveTools from libpikachu. TypeScript exports Agent, AgentOptions, Session, SessionOptions, AgentEvent, Usage, Permission, Decision and Tool.',
  ['createAgent(options)','Returns an Agent immediately. provider is required. model, binary, env, approvals and onPermission are optional. Credentials are resolved by the CLI. See [permissions].'],
  ['agent.session(options?)','Returns Promise<Session>. cwd defaults to the Node working directory. mcpServers accepts stdio or HTTP entries. Startup times out after 30 seconds. Each process uses newline-delimited JSON-RPC over ACP version 1.'],
  ['session.prompt(text)','Returns AsyncGenerator<AgentEvent, void>. Supply nonempty text. Stop reasons are end_turn, cancelled, max_tokens, max_turn_requests and refusal. Usage includes inputTokens, outputTokens, cachedReadTokens, cachedWriteTokens and totalTokens. See [sessions].'],
  ['session.cancel() and close()','cancel() returns void. session.close() and agent.close() return Promise<void> and are idempotent. Closing rejects outstanding requests and ends stdin, with forced termination after 2.5 seconds.'],
  ['serveTools(tools)','Accepts a record of tool names to description, inputSchema and run. Returns Promise<void>. A handler receives an object and returns a string or Promise<string>. See [tools].'],
  ['Runtime limits','Requires Node.js subprocess support and the binary from this checkout. Browser runtimes and edge workers cannot run the SDK directly. ACP sessions are in memory and prompts are text only.']]
}
