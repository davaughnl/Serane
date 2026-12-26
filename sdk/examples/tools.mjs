import { createInterface } from "node:readline/promises";
import { fileURLToPath } from "node:url";
import { Serane } from "serane-sdk";

// Application tools reach Serane as a stdio MCP server.
const warehouse = {
  name: "warehouse", command: process.execPath,
  args: [fileURLToPath(new URL("./warehouse.mjs", import.meta.url))]
};

async function ask({ toolCall }) {
  const terminal = createInterface({ input: process.stdin, output: process.stderr });
  try {
    console.error(JSON.stringify(toolCall));
    return await terminal.question("Allow this call? [y/N] ") === "y" ? "allow" : "reject";
  } finally {
    terminal.close();
  }
}

const client = await Serane.connect();
try {
  const session = await client.createSession({ mcpServers: [warehouse], onPermission: ask });
  console.log((await session.prompt("Use the warehouse inventory tool to check stock.")).text);
} finally {
  await client.close();
}
