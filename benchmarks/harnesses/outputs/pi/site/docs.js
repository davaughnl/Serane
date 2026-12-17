export const start = `import { createAgent } from "libpikachu";

const agent = await createAgent({
  provider: "anthropic",
  approvals: "ask"
});

try {
  const session = await agent.session();
  const result = await session.prompt("Explain this project.");
  console.log(result.text);
} finally {
  await agent.close();
}`;

const section = (heading, body, code, language = "Shell") => ({ heading, body, code, language });
const js = (heading, body, code) => section(heading, body, code, "JavaScript");

export const pages = [
  {
    id: "docs", group: "Getting started", title: "What is Pikachu?",
    intro: "Pikachu is a native coding agent. Give it a task and a working directory, and it can read code, edit files and run commands to check its work.",
    sections: [
      section("In the terminal", 'Start a conversation in a project or pass a prompt directly on the command line. The <a href="#cli">CLI guide</a> covers interactive commands, approvals and undo.',
        'pikachu --approvals ask "Explain how this project is tested"'),
      js("In your application", 'The <a href="#library">Node.js library</a> gives you the same C++ engine through a typed JavaScript API. Create a session per conversation, then collect a reply or stream events as they arrive.', start),
      section("How it works", 'Pikachu sends context to the model provider you choose. The model requests tools and Pikachu runs them locally under your approval policy. Tool results go back to the model until it finishes the turn. Use a trusted workspace: approvals are not a sandbox.'),
      section("Where to start", 'Both interfaces need the <a href="#install">Pikachu executable</a>. For real tasks, <a href="#providers">configure a provider</a>. To try the library without credentials, run the <a href="#examples">offline example</a>.')
    ]
  },
  {
    id: "install", group: "Getting started", title: "Installation",
    intro: "Build Pikachu from the repository root on macOS or Linux. The CLI and the Node.js library use the same executable.",
    sections: [
      section("Build from source", 'Use a C++20 compiler, CMake and libcurl development headers. The default build fetches QuickJS for the exec tool. To omit it, add <code>-DPIKACHU_EXEC=OFF</code> to the configure command.',
        'cmake -S . -B build\ncmake --build build -j\n./build/pikachu --help'),
      section("Add to PATH", 'Install into your home directory. Add the export line to your shell profile to keep it across terminals.',
        'cmake --install build --prefix "$HOME/.local" --strip\nexport PATH="$HOME/.local/bin:$PATH"\npikachu --version'),
      section("Choose your interface", 'For the <a href="#cli">CLI</a>, configure a provider next. For the <a href="#library">library</a>, install Node.js 20 or later and build the local package. The CLI itself does not need Node.js for normal coding tasks.')
    ]
  },
  {
    id: "providers", group: "Getting started", title: "Models & providers",
    intro: "Choose who receives your code. A provider handles authentication and the API format; the model ID selects a model on that service.",
    sections: [
      section("API keys", 'Supply credentials in the environment, not in source code. Anthropic reads <code>ANTHROPIC_API_KEY</code>, OpenAI reads <code>OPENAI_API_KEY</code> and Vercel AI Gateway reads <code>AI_GATEWAY_API_KEY</code>. List models before picking an ID.',
        'pikachu models -p anthropic\nexport PIKACHU_MODEL="replace-with-a-listed-id"\npikachu -p anthropic -m "$PIKACHU_MODEL" "Summarize README.md"'),
      section("ChatGPT sign-in", 'Where available, use the browser sign-in flow from a terminal. Pikachu stores the session under <code>~/.pikachu/chatgpt.json</code>. Use <code>pikachu logout</code> to revoke it.',
        'pikachu login\npikachu -p chatgpt'),
      js("From Node.js", 'The process inherits your environment. Pass <code>env</code> overrides to createAgent for per-process configuration. Use a separate agent for a different provider. Omit model to use the engine’s configured default.',
        'const agent = await createAgent({\n  provider: "openai",\n  model: process.env.PIKACHU_MODEL\n});'),
      section("Local endpoints", 'Set a provider base URL such as <code>OPENAI_BASE_URL</code> for a compatible server. Define custom providers in <code>~/.pikachu/models.json</code>, or set <code>PIKACHU_MODELS_FILE</code>. See docs/providers.md in the repository for the configuration schema.')
    ]
  },
  {
    id: "cli", group: "Command line", title: "Using the CLI",
    intro: "Run Pikachu from the directory you want it to work in. Use a quoted prompt for a single task or leave it out to start an interactive conversation.",
    sections: [
      section("Start a session", 'After <a href="#providers">configuring credentials</a>, try a read-only task first. The ask policy prompts before edits.',
        'pikachu --approvals ask "Find the test entry points"\npikachu --approvals ask'),
      section("Interactive commands", 'Type <code>/model</code> or <code>/effort</code> to change the next request. Use <code>/usage</code> to check tokens, <code>/compact</code> to summarize context, <code>/clear</code> to start fresh, and <code>/exit</code> to leave.'),
      section("Review changes", 'Review the diff after each task. With Git installed, Pikachu can snapshot local changes. Undo does not reverse network requests, deployments, or edits outside the project. Ignored files may be included in unencrypted snapshots under <code>~/.pikachu/undo</code>.',
        'git diff\npikachu undo\npikachu redo\npikachu restore'),
      section("Processes", 'A long command can keep running while the agent works. List processes with <code>/ps</code> and stop one with <code>/stop &lt;id&gt;</code>. They stop on exit or when you clear the conversation.')
    ]
  },
  {
    id: "commands", group: "Command line", title: "Commands & flags",
    intro: "Use pikachu --help for the full list of options supported by your build.",
    sections: [
      section("Model selection", 'Use <code>-p</code> for the provider, <code>-m</code> for a model ID and <code>-e</code> for reasoning effort. Available levels depend on the model.',
        'pikachu models -p openai\npikachu -p openai -e high "Review the last commit"'),
      section("Approval modes", '<code>ask</code> allows local reads and read-only commands without prompting. The CLI default, <code>auto</code>, also permits many local edits, builds and tests. <code>yolo</code> or <code>-y</code> bypasses prompts. Avoid it for untrusted work.',
        'pikachu --approvals ask\npikachu --no-undo --approvals ask'),
      section("Integrations", 'List available external agents, connect configured MCP servers to list their tools, or run Pikachu as an ACP agent. The last command waits for JSON-RPC on stdin; it is not an interactive shell.',
        'pikachu agents\npikachu mcp\npikachu acp')
    ]
  },
  {
    id: "library", group: "JavaScript library", title: "Library quickstart",
    intro: "Embed Pikachu in a Node.js application with libpikachu. The ESM package includes TypeScript declarations and has no runtime npm dependencies.",
    sections: [
      section("Build the package", 'Use Node.js 20+ and npm from the repository root. This is a local package, not a registry install. First <a href="#install">build the executable</a> and put it on PATH.',
        'npm ci --prefix sdk\nnpm test --prefix sdk'),
      section("Link your application", 'Run this in your Node.js app, replacing the path with your checkout. Use a .mjs file or a package with <code>"type": "module"</code>.',
        'npm install /absolute/path/to/checkout/sdk'),
      js("Send a prompt", 'Set <code>ANTHROPIC_API_KEY</code> in your environment. Save this as <code>agent.mjs</code> and run <code>node agent.mjs</code> from a trusted project directory.', start),
      section("No API key?", 'The <a href="#examples">offline demo</a> uses a loopback provider and an application-defined tool. It exercises the real engine without sending your code to an external model.')
    ]
  },
  {
    id: "sessions", group: "JavaScript library", title: "Agents & sessions",
    intro: "An agent owns one native process. Each session is a conversation with its own working directory, permission handler and MCP servers.",
    sections: [
      js("Create an agent", 'Pass an executable path if pikachu is not on PATH. The SDK starts <code>pikachu acp</code> with argument arrays, not a shell, and negotiates ACP version 1 over stdin and stdout.',
        'import { createAgent } from "libpikachu";\n\nconst agent = await createAgent({\n  executable: "./build/pikachu",\n  provider: "anthropic",\n  model: process.env.PIKACHU_MODEL,\n  approvals: "ask"\n});'),
      js("Keep context", 'Reuse a session for follow-ups. Relative paths resolve against Node’s current directory. Start another session for independent context. Sessions can run concurrently but each accepts only one active prompt.',
        'try {\n  const session = await agent.session({ cwd: "." });\n  const first = await session.prompt("Find the test runner.");\n  console.log(first.text);\n  const next = await session.prompt("How do I run it?");\n  console.log(next.text, next.usage.totalTokens);\n} finally {\n  await agent.close();\n}'),
      section("Lifecycle limits", 'This is a subprocess integration, not a native addon or browser build. ACP sessions are held until process exit. There is no individual session disposal or resume over this protocol. Bound agent lifetimes in servers. Always await <code>agent.close()</code>; it rejects pending requests, ends stdin and waits for exit, forcing termination after two seconds.')
    ]
  },
  {
    id: "stream", group: "JavaScript library", title: "Streaming events",
    intro: "Use session.stream() to follow a turn in real time. The async generator starts when iterated and returns events in engine order.",
    sections: [
      js("Read a stream", 'Inside the quickstart’s try block, replace the prompt call with this loop. The final done event carries a stop reason and token counts.',
        'for await (const event of session.stream("Review README.md")) {\n  switch (event.type) {\n    case "text": process.stdout.write(event.delta); break;\n    case "tool_call": console.log(event.title); break;\n    case "tool_update": console.log(event.status); break;\n    case "done": console.log(event.stopReason); break;\n  }\n}'),
      section("Tool lifecycle", 'Match <code>tool_call</code> and <code>tool_update</code> by <code>toolCallId</code>. A pending call includes its title, kind and rawInput. Updates report in_progress, completed or failed. Optional content contains text or file diffs. Do not render untrusted tool output as HTML.'),
      section("Text and usage", '<code>thought</code> contains reasoning deltas when supplied. <code>text</code> includes engine warnings and errors as well as assistant text. A <code>usage</code> event estimates context occupancy, not billing. Use done.usage for turn token counts. An end_turn alone does not imply success.'),
      js("Cancel a turn", 'Breaking out early requests cancellation and waits for the engine. You can also call cancel from a UI handler. Cancellation is cooperative and cannot roll back tool effects.',
        'const pending = session.prompt("Trace the request path.");\nconst timer = setTimeout(() => session.cancel(), 30000);\ntry {\n  console.log((await pending).stopReason);\n} finally {\n  clearTimeout(timer);\n}')
    ]
  },
  {
    id: "permissions", group: "JavaScript library", title: "Permissions",
    intro: "The library explicitly defaults to ask. Only operations that require engine approval reach your handler. Missing, invalid or throwing handlers deny the request.",
    sections: [
      js("Respond to a request", 'Return a decision synchronously or asynchronously. For a terminal app, use Node’s readline interface. Display the actual arguments and any diff before asking. Treat model-supplied strings as untrusted.',
        'import { createInterface } from "node:readline/promises";\n\nconst ui = createInterface({ input: process.stdin, output: process.stdout });\ntry {\n  const session = await agent.session({\n    async onPermission({ toolCall }) {\n      console.log(JSON.stringify(toolCall, null, 2));\n      const answer = await ui.question("Allow once? [y/N] ");\n      return answer === "y" ? "allow" : "reject";\n    }\n  });\n  console.log((await session.prompt("Add a README")).text);\n} finally {\n  ui.close();\n}'),
      section("Decision scope", 'Use <code>allow</code> once, <code>reject</code> to deny or <code>cancel</code> to stop the turn. Return <code>always</code> only if offered in request.options. Check its name for the exact session scope.'),
      section("Isolation", 'The engine can read files and run commands as your OS user. It loads login environment settings, user MCP configuration and previously trusted project servers. Do not rely on approvals to isolate tenants or secrets. Use separate OS sandboxes and least-privilege credentials.')
    ]
  },
  {
    id: "tools", group: "JavaScript library", title: "Custom tools",
    intro: "Expose application functionality through the Model Context Protocol (MCP). Pikachu can launch a stdio server per session or connect to an HTTP MCP endpoint.",
    sections: [
      js("Define a tool", 'Save as tools.mjs next to your application. The helper serves text tools in a dedicated Node process. The schema describes arguments to the model; validate inputs and authorize access in run. Reserve stdout for MCP.',
        'import { serveTools } from "libpikachu";\n\nawait serveTools({\n  lookup: {\n    description: "Look up a product price by SKU",\n    inputSchema: {\n      type: "object",\n      properties: { sku: { type: "string" } },\n      required: ["sku"]\n    },\n    run({ sku }) {\n      if (typeof sku !== "string") throw Error("Invalid SKU");\n      return sku === "A42" ? "$19.95" : "Unknown product";\n    }\n  }\n});'),
      js("Connect a session", 'Use absolute paths because the subprocess runs in the session workspace. Supply an approval handler as in <a href="#permissions">Permissions</a> if the tool requires approval.',
        'import { fileURLToPath } from "node:url";\n\nconst session = await agent.session({\n  mcpServers: [{\n    name: "store", command: process.execPath,\n    args: [fileURLToPath(new URL("./tools.mjs", import.meta.url))]\n  }]\n});'),
      section("Access live state", 'ACP does not forward inline JavaScript callbacks. To share live application state, run an authenticated MCP HTTP server and pass <code>{ type: "http", name, url, headers }</code>. Headers are an array of name/value pairs. The built-in helper is stdio only and handles calls serially.')
    ]
  },
  {
    id: "api", group: "JavaScript library", title: "API reference",
    intro: "Import functions and types from libpikachu. All methods that contact the engine are asynchronous except cancel(), which sends a notification.",
    sections: [
      section("createAgent(options?)", 'Returns <code>Promise&lt;Agent&gt;</code>. AgentOptions accepts executable, provider and model strings, an approvals mode (ask, auto or yolo) and env overrides. Initialization negotiates the protocol. Provider authentication is checked when creating a session.'),
      section("agent.session(options?)", 'Returns <code>Promise&lt;Session&gt;</code>. SessionOptions accepts cwd, mcpServers and onPermission. Each session has a string id. A PermissionRequest contains sessionId, toolCall and options. Return a Decision or a promise of one. See <a href="#permissions">Permissions</a>.'),
      section("session.prompt(text)", 'Resolves to <code>TurnResult &amp; { text: string }</code>. The stopReason is end_turn, cancelled, refusal, max_tokens or max_turn_requests. Usage reports inputTokens, outputTokens, totalTokens, cachedReadTokens, cachedWriteTokens and optionally thoughtTokens.'),
      section("session.stream(text)", 'Returns <code>AsyncGenerator&lt;AgentEvent&gt;</code>. Narrow on event.type for text, thought, tool_call, tool_update, usage or done. See <a href="#stream">streaming events</a>.'),
      section("session.cancel()", 'Requests cancellation of the current prompt, if any. Await the original prompt or finish consuming its stream before starting another turn.'),
      section("agent.close()", 'Returns <code>Promise&lt;void&gt;</code>. Safe to call repeatedly. JSON-RPC request errors reject with <code>RpcError</code> carrying a numeric code; process and transport failures reject outstanding calls.'),
      section("serveTools(tools)", 'Accepts <code>Record&lt;string, Tool&gt;</code> and resolves when stdin ends. Each tool declares description, inputSchema and run(input). See <a href="#tools">custom tools</a>.')
    ]
  },
  {
    id: "examples", group: "JavaScript library", title: "Runnable examples",
    intro: "From the checkout root, build the CLI and run npm ci --prefix sdk first. All examples use the local package.",
    sections: [
      section("Offline tool call", 'This script starts a temporary workspace and loopback model fixture. The real C++ agent asks permission, calls the store tool and returns the price. No provider account required.',
        'PIKACHU_BIN="$PWD/build/pikachu" node sdk/examples/offline.mjs'),
      section("Live stream", 'With pikachu on PATH and provider credentials configured, this example streams text and tool calls. It deliberately rejects permission requests; use the offline example to see an approved tool.',
        'PIKACHU_PROVIDER=anthropic node sdk/examples/stream.mjs'),
      section("Run tests", 'The default suite uses a fake ACP peer. Set PIKACHU_BIN to include the real-engine loopback test.',
        'npm test --prefix sdk\nPIKACHU_BIN="$PWD/build/pikachu" npm test --prefix sdk')
    ]
  }
];
