// Run the real C++ engine and an application tool against a loopback model fixture.
import { createServer } from "node:http";
import { mkdtemp, rm } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import { createAgent } from "libpikachu";

function reply(res, answer) {
  res.writeHead(200, { "Content-Type": "text/event-stream" });
  const send = (type, data) => res.write(
    `event: ${type}\ndata: ${JSON.stringify({ type, ...data })}\n\n`
  );
  send("message_start", { message: { usage: { input_tokens: 10 } } });
  send("content_block_start", { index: 0, content_block: answer
    ? { type: "text", text: "" }
    : { type: "tool_use", id: "price", name: "mcp__store__lookup", input: {} }
  });
  send("content_block_delta", { index: 0, delta: answer
    ? { type: "text_delta", text: answer }
    : { type: "input_json_delta", partial_json: '{"sku":"A42"}' }
  });
  send("content_block_stop", { index: 0 });
  send("message_delta", { delta: { stop_reason: answer ? "end_turn" : "tool_use" },
    usage: { output_tokens: 5 } });
  send("message_stop", {});
  res.end();
}

let turns = 0;
const server = createServer(async (req, res) => {
  if (req.method !== "POST") return res.end('{"data":[]}');
  let body = "";
  for await (const chunk of req) body += chunk;
  reply(res, turns++ === 0 ? null : body.includes("$19.95") ? "A42 costs $19.95." : "Lookup failed");
});
const cwd = await mkdtemp(join(tmpdir(), "pikachu-demo-"));
await new Promise(resolve => server.listen(0, "127.0.0.1", resolve));
let agent;
try {
  agent = await createAgent({
    executable: process.env.PIKACHU_BIN,
    provider: "anthropic", model: "demo",
    env: {
      HOME: join(cwd, "home"), SHELL: "/bin/sh", ANTHROPIC_API_KEY: "fixture",
      ANTHROPIC_BASE_URL: "http://127.0.0.1:" + server.address().port,
      PIKACHU_MODELS_FILE: undefined, NO_PROXY: "127.0.0.1"
    }
  });
  const session = await agent.session({
    cwd,
    mcpServers: [{
      name: "store", command: process.execPath,
      args: [fileURLToPath(new URL("./tools.mjs", import.meta.url))]
    }],
    onPermission({ toolCall }) {
      console.log("Permission:", toolCall.title);
      return toolCall.title === "store: lookup" ? "allow" : "reject";
    }
  });
  for await (const event of session.stream("What does A42 cost?")) console.log(event);
} finally {
  await agent?.close();
  server.close();
  await rm(cwd, { recursive: true, force: true });
}
