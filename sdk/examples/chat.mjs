import { Pikachu } from "@govijr/pikachu-sdk";

const client = await Pikachu.connect();
try {
  const session = await client.createSession({
    onPermission({ toolCall }) {
      console.error("Denied:", toolCall.title);
      return "reject";
    }
  });
  const reply = await session.prompt(process.argv[2] ?? "Explain this project.", {
    onEvent(event) {
      if (event.type === "text") process.stdout.write(event.text);
      if (event.type === "tool") console.error(event.toolCallId, event.status);
    },
    signal: AbortSignal.timeout(120_000)
  });
  console.log("\n", reply.stopReason, reply.usage);
} finally {
  await client.close();
}
