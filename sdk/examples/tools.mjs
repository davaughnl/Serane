import { Pikachu } from "@govijr/pikachu-sdk";
import { fileURLToPath } from "node:url";

const client = await Pikachu.connect();
try {
  const session = await client.createSession({
    mcpServers: [{
      name: "warehouse", command: process.execPath,
      args: [fileURLToPath(new URL("./warehouse.mjs", import.meta.url))]
    }],
    async onPermission({ toolCall }) {
      const { createInterface } = await import("node:readline/promises");
      const ui = createInterface({ input: process.stdin, output: process.stderr });
      try {
        console.error(JSON.stringify(toolCall));
        return await ui.question("Allow this call? [y/N] ") === "y" ? "allow" : "reject";
      } finally {
        ui.close();
      }
    }
  });
  console.log((await session.prompt("Use the warehouse inventory tool to check stock.")).text);
} finally {
  await client.close();
}
