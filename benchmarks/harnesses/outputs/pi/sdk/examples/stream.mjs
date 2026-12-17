import { createAgent } from "libpikachu";
import { fileURLToPath } from "node:url";

const agent = await createAgent({
  executable: process.env.PIKACHU_BIN,
  provider: process.env.PIKACHU_PROVIDER ?? "anthropic",
  model: process.env.PIKACHU_MODEL
});
try {
  const session = await agent.session({
    mcpServers: [{
      name: "store", command: process.execPath,
      args: [fileURLToPath(new URL("./tools.mjs", import.meta.url))]
    }],
    onPermission({ toolCall }) {
      console.error("Denied:", toolCall.title);
      return "reject";
    }
  });
  for await (const event of session.stream("Use store lookup to price SKU A42.")) {
    if (event.type === "text") process.stdout.write(event.delta);
    if (event.type === "tool_call") console.error(event.title);
    if (event.type === "done") console.error(event.stopReason);
  }
} finally {
  await agent.close();
}
