const cli = "Command line";
const sdk = "Node.js SDK";
const intro = "Getting started";

export const brew = "brew install govijr/tap/pikachu";
export const build = `cmake -S . -B build
cmake --build build -j
export PATH="$PWD/build:$PATH"
pikachu --help`;
const install = `npm install @govijr/pikachu-sdk`;
const connect = `import { Pikachu } from "@govijr/pikachu-sdk";

const client = await Pikachu.connect({
  provider: "openai",
  model: "gpt-6.2-sol"
});`;
const example = `${connect}

try {
  const chat = await client.createSession();
  const reply = await chat.prompt("Explain this project.");
  console.log(reply.text);
} finally {
  await client.close();
}`;

// Sections contain paragraphs, [language, source] listings and short callouts.
export const pages = [
  [intro, "overview", "What is Pikachu?",
    "Pikachu is a fast, minimal coding agent written in C++20. Run it in your terminal or embed it in a Node.js app.",
    ["How it works", "Give Pikachu a task and a working directory. The model can search files, inspect code, propose edits and run commands. Pikachu sends the results back to the model until it can answer.",
      ["Shell", `pikachu "Find where the CLI parses arguments"`],
      "The terminal and SDK use the same engine. Your provider handles inference, while file operations and commands run on your machine."],
    ["Choose an interface", "Use the [command line](cli) for interactive work or a single task. Use the [Node.js SDK](sdk) to manage conversations, stream responses and build your own approval UI.",
      "Already building an editor? Run `pikachu acp` to speak Agent Client Protocol directly. To extend what the agent can do, connect [MCP tools](tools)."],
    ["Before you start", "Use a trusted project. Model requests can include code, tool output and instructions from your workspace. Approval rules are not a sandbox.",
      "Start with [installation](installation), then choose a [model provider](providers)."]],
  [intro, "installation", "Installation",
    "Install the native executable with Homebrew or build it from source. Both the CLI and the SDK need it.",
    ["Homebrew", "On macOS 13 or newer, or on Linux:", ["Shell", `${brew}
pikachu --help`],
      "This installs a prebuilt release, so you can skip the build steps below. Next, configure a [provider](providers)."],
    ["Prerequisites", "To build from source on macOS or Linux, install CMake 3.20 or newer, a C++20 compiler and the libcurl development files. The default build fetches QuickJS for the `exec` tool."],
    ["Build from source", "From the repository root:", ["Shell", build],
      "The PATH change lasts for this shell. For a build without QuickJS, add `-DPIKACHU_EXEC=OFF` to the configure command. Without AXTUI the CLI uses its text interface."],
    ["Install locally", "Optional: install to your home directory and add `~/.local/bin` to your shell’s PATH.", ["Shell", "cmake --install build --prefix ~/.local --strip"],
      "Next, configure a [provider](providers). For application development, install the [Node.js SDK](sdk) from npm."]],
  [intro, "providers", "Models & providers",
    "Select who receives your prompts and which model handles the conversation.",
    ["Hosted models", "Set the provider credential in your environment, not in source code. OpenAI uses `OPENAI_API_KEY`, Anthropic uses `ANTHROPIC_API_KEY` and Vercel AI Gateway uses `AI_GATEWAY_API_KEY`.",
      ["Shell", `export PIKACHU_PROVIDER=openai
pikachu models -p openai
pikachu -p openai -m gpt-6.2-sol "Explain the tests"`],
      "Choose an ID available to your account. The SDK accepts the same provider and model names. Without an explicit provider, Pikachu prefers an available Anthropic key or a single configured alternative."],
    ["ChatGPT login", "If your plan supports it, sign in locally instead of using an API key.", ["Shell", `pikachu login
pikachu -p codex
pikachu logout`]],
    ["Local models", "Run a tool-capable Chat Completions server, then add an entry to `~/.pikachu/models.json`. Replace the sample model ID with the one your server exposes.",
      ["JSON", JSON.stringify({ providers: { local: { api: "openai-completions", baseUrl: "http://127.0.0.1:1234/v1", requiresKey: false, models: [{ id: "local-coder", contextWindow: 32768 }] } } }, null, 2)],
      ["Shell", `pikachu -p local "Summarize this folder"`],
      "Use `PIKACHU_MODELS_FILE` for a different config path. Other supported adapters are `anthropic-messages` and `openai-responses`."]],
  [cli, "cli", "CLI quickstart",
    "Work in the directory you want Pikachu to inspect. Start with a single question or open a conversation.",
    ["One task", "After [configuring a provider](providers), put your task in quotes. Start with `ask` to review edits and non-read-only commands.",
      ["Shell", `pikachu --approvals ask "How do I run the tests?"`]],
    ["Interactive mode", ["Shell", "pikachu --approvals ask"],
      "Type your request and press Enter. Use `/model` or `/effort` to change settings for the next request. `/approvals` changes how often the agent asks before acting.",
      "Use `/history` to browse saved conversations and `/resume` to continue one. `/undo` reviews changes you can revert. Leave with `/exit` or Ctrl-D."],
    ["Specify a model", ["Shell", `pikachu -p openai -m gpt-6.2-sol -e high "Review my diff"`],
      "Reasoning settings depend on the model. Use `-e default` when the provider does not support effort levels."]],
  [cli, "commands", "Commands & flags",
    "Use flags for one invocation, environment variables for defaults and slash commands inside a conversation.",
    ["Model selection", "`-p` selects the provider, `-m` the model and `-e` the reasoning effort. Use `pikachu models -p openai` to list models or `pikachu --help` for all flags."],
    ["Approval modes", "`--approvals ask` allows reads and read-only commands in the workspace. The CLI default, `auto`, also allows ordinary edits, builds and tests. Set `PIKACHU_APPROVALS` to change the CLI default.",
      ["Note", "`-y` selects `yolo`, which runs tools without approval prompts. Use only in an appropriately isolated environment."]],
    ["Other agents", ["Shell", `pikachu agents
pikachu -a claude
pikachu acp`],
      "`agents` lists configured ACP agents. `-a` delegates to another installed agent with its own sign-in and tools. Conversely, `acp` runs Pikachu itself as an agent on stdio."],
    ["External tools", "`pikachu mcp` lists tools from configured MCP servers. In a conversation, `/mcp` shows server status. See [application tools](tools)."]],
  [sdk, "sdk", "SDK quickstart",
    "Embed the same C++ agent in TypeScript or JavaScript. The SDK uses Node.js child processes, with no runtime packages or native addons.",
    ["Install the SDK", "Use Node.js 20 or later. In your application directory, install the published package:", ["Shell", install],
      "Install the [Pikachu executable](installation) separately; the npm package does not bundle it. Make sure `pikachu` is on your PATH or provide its path when connecting.",
      "Use ESM (`.mjs` or `type: module`). TypeScript projects should install `@types/node` and use NodeNext module resolution."],
    ["Run a prompt", "Set `OPENAI_API_KEY` first or change the [provider and model](providers). Save as `app.mjs` and run `node app.mjs`.", ["JavaScript", example],
      "The SDK starts `pikachu acp`. If the executable is not on PATH, pass `binary` with its absolute path to `connect`. This API is for Node, not the browser."],
    ["Try the examples", "From a repository checkout, install the SDK development dependencies and configure a provider first:", ["Shell", `npm ci --prefix sdk
npm run build --prefix sdk`], ["Shell", `node sdk/examples/chat.mjs "Explain the tests"
node sdk/examples/tools.mjs
npm run build:examples --prefix sdk
node sdk/dist/examples/session.js`]],
    ["Test without keys", "The default suite uses a scripted ACP peer. Set the binary path to include the native engine with a loopback model and MCP server.", ["Shell", `npm test --prefix sdk
PIKACHU_TEST_BINARY="$PWD/build/pikachu" npm test --prefix sdk`]]],
  [sdk, "sessions", "Sessions & prompts",
    "A client owns one agent process. Each session keeps its own conversation and working directory.",
    ["Connect", ["TypeScript", connect], "All settings are optional. `binary` selects the executable, `effort` sets reasoning effort, `approvals` sets the tool policy and `env` overlays the process environment. ACP can also load your login shell environment."],
    ["Keep context", "Authentication is checked at session creation. `cwd` defaults to the host’s current directory. Send one text prompt at a time per session; separate sessions can run concurrently.",
      ["TypeScript", `try {
  const chat = await client.createSession({ cwd: "." });
  await chat.prompt("Find the entry point.");
  const reply = await chat.prompt("What calls it?");
  console.log(reply.text, reply.stopReason, reply.usage);
} finally {
  await client.close();
}`]],
    ["Cancel a turn", ["TypeScript", `const reply = await chat.prompt("Review the tests", {
  signal: AbortSignal.timeout(30_000)
});`],
      "`chat.cancel()` and aborting an active signal request cooperative cancellation. Wait for the prompt to settle. An already aborted signal rejects before sending."],
    ["Shut down", "`client.close()` rejects outstanding requests, closes stdin and waits for process exit, escalating to termination if necessary. Call it in `finally`. ACP v1 here does not expose resume or session disposal. Close the client to release sessions."]],
  [sdk, "streaming", "Streaming events",
    "Receive text as it arrives and track tool calls without parsing terminal output.",
    ["Subscribe per prompt", "Inside the [session example](sessions), pass a synchronous event handler. It runs on the Node event loop; promises are not awaited.",
      ["TypeScript", `const reply = await chat.prompt("Find the test runner", {
  onEvent(event) {
    if (event.type === "text") process.stdout.write(event.text);
    if (event.type === "tool") {
      console.error(event.toolCallId, event.status);
      if (event.status === "pending") console.error(event.title);
    }
  }
});`]],
    ["Tool lifecycle", "Group events by `toolCallId`. A `pending` event includes a title, kind and raw input. Updates can report `in_progress`, `completed` or `failed`. Content may include text or diffs. Long results can be shortened.",
      "`thought` chunks, when available, are separate from the accumulated `reply.text`. Treat streamed data as untrusted text, not executable markup."],
    ["Completion and errors", "Inspect `stopReason` for `end_turn`, `cancelled`, `refusal`, `max_tokens` or `max_turn_requests`. Optional `usage` reports token counts.",
      ["Note", "Protocol errors reject with `RpcError`; a disconnect rejects pending calls. Some engine notices and provider errors arrive as text even with `end_turn`."]]],
  [sdk, "permissions", "Permissions",
    "Review the actions Pikachu asks about. Unlike the CLI, the SDK starts in ask mode by default.",
    ["Choose a policy", "Pass `approvals` to `Pikachu.connect`. In `ask`, local reads and read-only commands still run without a callback. `auto` also permits common edits, builds and tests. `yolo` skips prompts."],
    ["Respond to a request", "Supply a synchronous or asynchronous handler at session creation. Show the full tool call and offered options in your own UI. This example logs the request and denies it.",
      ["TypeScript", `const chat = await client.createSession({
  onPermission({ toolCall, options }) {
    console.error(JSON.stringify({ toolCall, options }));
    return "reject";
  }
});`],
      "Return `allow` once or `always` only for the offered session scope. Missing handlers, thrown errors and unsupported decisions reject the request."],
    ["Trust boundaries", "Never use approvals as a sandbox. Restrict credentials, isolate untrusted projects and authorize app tools independently. A client runs with the host user’s access."]],
  [sdk, "tools", "Application tools",
    "Expose your own functions through the Model Context Protocol (MCP). Pikachu handles discovery and tool calls.",
    ["Connect a server", "Pass a stdio command at session creation. This example assumes you run Node from the checkout root and have a connected client.",
      ["JavaScript", `import { resolve } from "node:path";

const chat = await client.createSession({
  mcpServers: [{
    name: "warehouse",
    command: process.execPath,
    args: [resolve("sdk/examples/warehouse.mjs")]
  }]
});`],
      "Add an [approval handler](permissions) to allow requested calls. Run `node sdk/examples/tools.mjs` for the interactive version. It connects a small inventory server and asks about stock."],
    ["Transport options", "Use `env` for stdio or `headers` for Streamable HTTP, both arrays of `{ name, value }`. HTTP servers require `type: \"http\"`, `name` and `url`. The engine also loads user MCP config and trusted project servers."],
    ["Why MCP?", "This ACP implementation accepts servers, not in-process JavaScript callbacks. Wrap application logic in an MCP server, validate arguments and enforce authorization there. For stdio, reserve stdout for protocol messages and use stderr for diagnostics."]]
];
