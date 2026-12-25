const cli = "Command line";
const sdk = "Node.js SDK";
const intro = "Getting started";

export const script = "curl -fsSL https://raw.githubusercontent.com/davaughnl/Serane/master/install.sh | sh";
export const build = `# Requires access to the private preview repository; sign in to GitHub first
git clone https://github.com/davaughnl/Serane.git serane
cd serane
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
export PATH="$PWD/build:$PATH"
serane --help`;
const install = `# From a checkout of the private preview repository
npm ci --prefix sdk
npm run build --prefix sdk`;
const connect = `import { Serane } from "serane-sdk";

const client = await Serane.connect({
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
  [intro, "overview", "What is SERANE?",
    "Serane is a fast, minimal coding agent written in C++20. Run it in your terminal or embed it in a Node.js app.",
    ["How it works", "Give Serane a task and a working directory. The model can search files, inspect code, propose edits and run commands. Serane sends the results back to the model until it can answer.",
      ["Shell", `serane "Find where the CLI parses arguments"`],
      "The terminal and SDK use the same engine. Your provider handles inference, while file operations and commands run on your machine."],
    ["Choose an interface", "Use the [command line](cli) for interactive work or a single task. Use the [Node.js SDK](sdk) to manage conversations, stream responses and build your own approval UI.",
      "Already building an editor? Run `serane acp` to speak Agent Client Protocol directly. To extend what the agent can do, connect [MCP tools](tools)."],
    ["Before you start", "SERANE is in private preview: there is no public download, Homebrew package, or npm SDK yet. If you have access to the repository, build it from source. Public installers and releases will come at launch.",
      "SERANE is free and open source under the Apache License, Version 2.0. Bring your own provider API key or plan; you pay that provider for model use, not SERANE.",
      "Use a trusted project. Model requests can include code, tool output and instructions from your workspace. Approval rules are not a sandbox.",
      "Start with [installation](installation), then choose a [model provider](providers)."]],
  [intro, "installation", "Installation",
    "Private preview: build from source if you have access to the repository. Public releases and installers come at launch.",
    ["Build from source", "This is the only way to run SERANE today, and it requires access to the private repository. Sign in to GitHub first, then clone and build on macOS 13 or newer, or on Linux. There is no native Windows build; on Windows, build and run the Linux version inside WSL2.", ["Shell", build],
      "The PATH change lasts for this shell. For a build without QuickJS, add `-DSERANE_EXEC=OFF` to the configure command. Without AXTUI the CLI uses its text interface."],
    ["Prerequisites", "To build from source on macOS or Linux, install CMake 3.20 or newer, a C++20 compiler and the libcurl development files. The default build fetches QuickJS for the `exec` tool."],
    ["Install locally", "Optional: install your build to your home directory and add `~/.local/bin` to your shell’s PATH.", ["Shell", "cmake --install build --prefix ~/.local --strip"],
      "Next, configure a [provider](providers). For application development, see the [Node.js SDK](sdk); it is not published to npm yet."],
    ["At launch", "Public releases, a Homebrew package, and this install script will provide the one-command install. They do not work publicly yet, because the repository and its releases are private.", ["Shell", script],
      "The script will install to `~/.local/share/serane` and `~/.local/bin`, without sudo. The Linux builds are static, so they run on any distribution."],
    ["Update", "During the private preview there are no public releases to update to, so the update check will not find one; rebuild from source for newer code. At launch, Serane will look for a new version when a session starts, and `/update` will install it."]],
  [intro, "providers", "Models & providers",
    "Select who receives your prompts and which model handles the conversation.",
    ["Connect in a session", "Start `serane` and type `/login`. Sign in with ChatGPT in your browser, or choose a provider and paste its API key. You can connect as many as you like.",
      "`/model` lists the models of every connected provider. Switching to another provider’s model carries on the conversation, from an account of it. `/logout` disconnects a provider.",
      "Keys are saved in `~/.serane/keys.json`, readable only by you. A key in your environment wins over a saved one."],
    ["Hosted models", "To use environment variables instead, set the provider credential in your environment, not in source code. OpenAI uses `OPENAI_API_KEY`, Anthropic uses `ANTHROPIC_API_KEY` and Vercel AI Gateway uses `AI_GATEWAY_API_KEY`.",
      ["Shell", `export SERANE_PROVIDER=openai
serane models -s openai
serane -s openai -m gpt-6.2-sol "Explain the tests"`],
      "Choose an ID available to your account. The SDK accepts the same provider and model names. Without an explicit provider, Serane uses the one you last chose with `/model`, then Anthropic if it has a key, then the only other one you have set up."],
    ["ChatGPT login", "If your plan supports it, you can also sign in from the command line instead of using an API key.", ["Shell", `serane login
serane -s chatgpt
serane logout`]],
    ["Local models", "Run a tool-capable Chat Completions server, then add an entry to `~/.serane/models.json`. Replace the sample model ID with the one your server exposes.",
      ["JSON", JSON.stringify({ providers: { local: { api: "openai-completions", baseUrl: "http://127.0.0.1:1234/v1", requiresKey: false, models: [{ id: "local-coder", contextWindow: 32768 }] } } }, null, 2)],
      ["Shell", `serane -s local "Summarize this folder"`],
      "Use `SERANE_MODELS_FILE` for a different config path. Other supported adapters are `anthropic-messages` and `openai-responses`."]],
  [cli, "cli", "CLI quickstart",
    "Work in the directory you want Serane to inspect. Start with a single question or open a conversation.",
    ["One task", "After [configuring a provider](providers), put your task in quotes. Start with `ask` to review edits and non-read-only commands.",
      ["Shell", `serane --approvals ask "How do I run the tests?"`]],
    ["Interactive mode", ["Shell", "serane --approvals ask"],
      "Type your request and press Enter. Use `/model` or `/effort` to change settings for the next request. `/approvals` changes how often the agent asks before acting.",
      "Use `/history` to browse saved conversations and `/resume` to continue one. `/undo` reverts the [last turn’s file changes](undo). Leave with `/exit` or Ctrl-D."],
    ["While it works", "Serane shows the end of its thinking, how far it is with a file and command output as they come, then a summary of the turn. `--no-thinking` hides the thinking.",
      "Press Enter to queue a message, or Ctrl-S to send it now. Ctrl-C stops the turn. If you’re in another window when it finishes or needs approval, you get a notification. `SERANE_NOTIFY=off` turns those off."],
    ["Specify a model", ["Shell", `serane -s openai -m gpt-6.2-sol -e high "Review my diff"`],
      "Reasoning settings depend on the model. Use `-e default` when the provider does not support effort levels."]],
  [cli, "commands", "Commands & flags",
    "Use flags for one invocation, environment variables for defaults and slash commands inside a conversation.",
    ["Model selection", "`-s` selects the provider, `-m` the model and `-e` the reasoning effort. Use `serane models -s openai` to list models or `serane --help` for all flags."],
    ["Approval modes", "`--approvals ask` allows reads and read-only commands in the workspace. `read` also allows reads outside it. The CLI default, `auto`, also allows ordinary edits, builds and tests. Set `SERANE_APPROVALS` to change the CLI default.",
      ["Note", "`-y` selects `yolo`, which runs tools without approval prompts. Use only in an appropriately isolated environment."]],
    ["Other agents", ["Shell", `serane agents
serane -a claude
serane acp`],
      "`agents` lists configured ACP agents. `-a` delegates to another installed agent with its own sign-in and tools. Conversely, `acp` runs Serane itself as an agent on stdio."],
    ["External tools", "`serane mcp` lists tools from configured MCP servers. In a conversation, `/mcp` shows server status. See [application tools](tools)."]],
  [cli, "team", "Team mode",
    "Let the main agent plan, and hand tasks to other agents that work in parallel. Off by default.",
    ["Set up a team", "Type `/team` in a session. Add a reviewer, researcher, tester, frontend or writer, or describe your own, then choose what it runs on. Adding one turns team mode on from the next conversation; `/clear` starts one.",
      "A teammate can use any model of a connected provider, or another agent you have installed and signed in to, such as Claude Code or Codex."],
    ["Use it", "Ask for the work as usual. The main agent splits it into tasks, reviews the results, and builds and tests. `--team` turns it on for one run, and `--no-team` turns it off.",
      "Tasks in one group can’t change the same files. `/undo` reverts what the whole group changed, and Ctrl-C stops them all."],
    ["Other agents", "Another agent works in a private copy of your Git repository. Only changes to its task’s files come back, under your approval mode.",
      ["Note", "The copy keeps changes apart, but it isn’t a sandbox. The other agent runs with its own settings."]],
    ["Configuration file", "Your team is saved in `~/.serane/team.json`. Model IDs here are examples.",
      ["JSON", JSON.stringify({ enabled: true, roles: { worker: { provider: "deepseek", model: "deepseek-flash" }, reviewer: { description: "Reviews a finished change for bugs.", agent: "codex" } } }, null, 2)]]],
  [cli, "undo", "Undo & restore",
    "Serane saves your project’s files around anything that may change them. It needs Git installed, but your project doesn’t have to be a repository.",
    ["Undo a turn", ["Shell", `serane undo
serane redo
serane restore`],
      "`undo` puts back the last turn’s file changes; repeat it to go further. `redo` takes that back, and `restore` lists every saved state. `/undo`, `/redo` and `/restore` do the same in a session."],
    ["What it can’t undo", "Anything outside the project, such as a `git push` or a deployment. Ignored folders such as `node_modules`, and files over 50 MB, aren’t saved either."],
    ["Storage", "Saves are in `~/.serane/undo`, outside your project. The oldest are dropped after 30 days or when they reach the size limit.",
      ["Note", "Saves include ignored files such as `.env`, unencrypted. Use `--no-undo` to save nothing."]]],
  [cli, "ssh", "Servers over SSH",
    "Run Serane on a Linux server for one session. It removes itself afterwards, and your keys stay on your computer.",
    ["Start a session", ["Shell", `serane ssh user@server "why is nginx down?"`],
      "Your own `ssh` makes the connection, so names from `~/.ssh/config` work. Serane is copied to a temporary folder, which is deleted when you quit or the connection drops. Nothing has to be installed on the server."],
    ["Approvals", "It reads logs and configuration without asking, and asks before any change. Use `--approvals` to choose another mode."],
    ["Your keys", "Model requests go back through the SSH connection, and your computer adds the key. What the model reads on the server still goes to your model provider.",
      ["Note", "Someone who controls the server can’t read your key, but can make model requests while the session is open. Your computer passes on at most 500, or the number you set with `--max-requests`."]],
    ["Requirements", "Linux on x86_64 or arm64, and a user who can sign in with ssh. Servers that forbid forwarding work too.",
      "Private preview note: the first session downloads a static Linux Serane from that version’s release. There is no public release yet, so that download will fail until launch unless the binary is already cached."]],
  [cli, "websearch", "Web search",
    "Serane can search the web and read public pages, with any model provider. It uses Exa.",
    ["Searching", "Nothing to set up: ask for something current and it searches. Exa limits how much you can search without a key. To go beyond that, type `/login exa` or set `EXA_API_KEY`."],
    ["What asks first", "By default, searches run by themselves, and so does reading an address that you wrote or that came up in results. Any other address needs your approval. Addresses on your own machine or network are refused."],
    ["Privacy", "Search queries and the addresses it reads go to Exa. Use `--no-web` or `SERANE_WEB=off` to turn web search off."]],
  [cli, "browser", "Browser & computer use",
    "Let Serane use web pages in Chrome, or apps on your Mac.",
    ["Browser", ["Shell", "serane --browser"],
      "This opens an isolated Chrome. It needs Node.js 20 or later and Chrome. The first use downloads Playwright, about 3 MB, from Serane’s release. During the private preview there is no public release to download it from, so use a build from source with the automation dependencies installed until launch."],
    ["macOS apps", ["Shell", "serane --computer-use"], "You can use both flags together. In normal modes, each operation asks for approval."]],
  [intro, "migration", "Migrating to SERANE",
    "Coming from Claude Code or Codex? Map the commands and config you already know. SERANE is in private preview, so build from source if you have repository access.",
    ["First five minutes", "Build, put `serane` on your PATH, run `/login`, choose a model with `/model`, ask a read-only question, then try a small edit and `/undo`.", ["Shell", build]],
    ["Command mapping", "Interactive is `serane`; one task is `serane \"Explain the tests\"`; undo is `/undo` or `serane undo`; history is `/history` and `/resume`; approvals are `/approvals` or `--approvals ask`. Drive another agent with `serane -a claude` or `serane -a codex`, or run SERANE as an editor agent with `serane acp`.",
      ["Note", "Provider selection is `-s`, not `-p`: `serane -s openai`. SERANE rejects `-p` as an unknown option. The long form is `--provider`; `-a` selects another ACP agent."]],
    ["Config mapping", "State lives in `~/.serane/`; saved keys in `~/.serane/keys.json`; custom and local models in `~/.serane/models.json` or `SERANE_MODELS_FILE`. SERANE-specific variables use the `SERANE_` prefix, while provider keys keep names such as `OPENAI_API_KEY` and `ANTHROPIC_API_KEY`. Project instructions live in `AGENTS.md`."],
    ["Concepts", "Approvals are not a sandbox; start with `ask` in a new codebase. Undo snapshots project files but cannot undo pushes or deployments. Team mode is opt-in with `/team` or `--team`. There is no native Windows build; use WSL2."]],
  [intro, "faq", "FAQ & troubleshooting",
    "Fix the common first-run problems: PATH, providers, pixel terminal, undo, MCP trust, updates and Windows.",
    ["Wrong or missing binary", "Run `command -v serane` and `serane --version`. A build in `./build/serane` is not automatically on PATH; add that folder or install under `~/.local` and ensure `~/.local/bin` is on PATH. Another copy earlier on PATH shadows the build you meant to test."],
    ["No provider connected", "Run `/login`, then `/model`. Keys are saved in `~/.serane/keys.json`; environment keys win over saved keys. Select explicitly with `serane -s openai`, not `-p`."],
    ["No pixel interface", "Pixel UI is available in supported terminals such as Rex, Ghostty, kitty and WezTerm; elsewhere SERANE uses the text interface. `--plain` or `SERANE_UI=plain` forces text; `SERANE_UI=pixel` tries pixel in any terminal."],
    ["Undo, MCP and updates", "Undo needs Git and free disk space; saves in `~/.serane/undo` include ignored files such as `.env`, unencrypted, so use `--no-undo` when needed. Project MCP config runs only after trust; check `/mcp`. During private preview there are no public releases for update to find; rebuild from source."],
    ["Privacy, price and Windows", "There is no telemetry; traffic goes to your chosen provider, Exa for web search, configured MCP/ACP services, and the update check. SERANE is free and open source under Apache-2.0; you pay your provider. On Windows, build and run the Linux version inside WSL2."]],
  [cli, "acp-zed", "Serane in Zed (ACP)",
    "Run SERANE as a custom external agent in Zed through the Agent Client Protocol.",
    ["Verify first", "Use the same binary Zed will launch, and connect a provider in a terminal first.", ["Shell", "command -v serane\nserane --version\nserane"]],
    ["Add the agent server", "In Zed Agent Settings, choose External Agents, Add Agent, then Add Custom Agent. Use an absolute command path if Zed does not inherit your shell PATH.", ["JSON", JSON.stringify({agent_servers:{SERANE:{command:"/absolute/path/to/serane",args:["acp"],env:{}}}},null,2)],
      "Save, open the Agent Panel, and choose SERANE for a new thread. Modes are `ask`, `auto` and `yolo`; model and effort are ACP config options. Do not copy provider secrets into Zed settings."],
    ["Troubleshooting", "If Zed cannot start SERANE, use the absolute path from `command -v serane`. If no model is available, complete `/login` and `/model` in a terminal. Do not wrap `serane acp` in a script that prints to stdout; ACP uses stdout for protocol messages. Team mode is not offered in `serane acp` yet."]],
  [sdk, "sdk", "SDK quickstart",
    "Embed the same C++ agent in TypeScript or JavaScript. The SDK uses Node.js child processes, with no runtime packages or native addons.",
    ["Install the SDK", "Private preview: the SDK is not published to npm yet, and will only be published when it is ready for customers and users. Do not expect `npm install serane-sdk` to work today. Use Node.js 20 or later and build it from a checkout of the private repository, which requires access:", ["Shell", install],
      "Build the [Serane executable](installation) separately; the SDK does not bundle it. Make sure `serane` is on your PATH or provide its path when connecting.",
      "Use ESM (`.mjs` or `type: module`). TypeScript projects should install `@types/node` and use NodeNext module resolution."],
    ["Run a prompt", "Set `OPENAI_API_KEY` first or change the [provider and model](providers). Save as `app.mjs` and run `node app.mjs`.", ["JavaScript", example],
      "The SDK starts `serane acp`. If the executable is not on PATH, pass `binary` with its absolute path to `connect`. This API is for Node, not the browser."],
    ["Try the examples", "From a repository checkout, install the SDK development dependencies and configure a provider first:", ["Shell", `npm ci --prefix sdk
npm run build --prefix sdk`], ["Shell", `node sdk/examples/chat.mjs "Explain the tests"
node sdk/examples/tools.mjs
npm run build:examples --prefix sdk
node sdk/dist/examples/session.js`]],
    ["Test without keys", "The default suite uses a scripted ACP peer. Set the binary path to include the native engine with a loopback model and MCP server.", ["Shell", `npm test --prefix sdk
SERANE_TEST_BINARY="$PWD/build/serane" npm test --prefix sdk`]]],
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
    "Review the actions Serane asks about. Unlike the CLI, the SDK starts in ask mode by default.",
    ["Choose a policy", "Pass `approvals` to `Serane.connect`. In `ask`, local reads and read-only commands still run without a callback. `auto` also permits common edits, builds and tests. `yolo` skips prompts."],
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
    "Expose your own functions through the Model Context Protocol (MCP). Serane handles discovery and tool calls.",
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
