import { Serane } from "serane-sdk";

const show = event => {
  if (event.type === "text") process.stdout.write(event.text);
  if (event.type === "tool") console.error(event.toolCallId, event.status);
};
const deny = ({ toolCall }) => {
  console.error("Denied:", toolCall.title);
  return "reject";
};

const client = await Serane.connect();
try {
  const session = await client.createSession({ onPermission: deny });
  const reply = await session.prompt(process.argv[2] ?? "Explain this project.",
    { onEvent: show, signal: AbortSignal.timeout(120_000) });
  console.log("\n", reply.stopReason, reply.usage);
} finally {
  await client.close();
}
