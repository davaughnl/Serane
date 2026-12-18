import { Pikachu, type AgentEvent, type Session } from "@govijr/pikachu-sdk";

function track(event: AgentEvent) {
  if (event.type === "tool") {
    const detail = event.status === "pending" ? event.title : event.status;
    console.error(event.toolCallId, detail);
  }
}

async function inspect(session: Session) {
  for (const prompt of ["Find the entry point.", "What calls it?"]) {
    const reply = await session.prompt(prompt, { onEvent: track });
    console.log(reply.text);
    if (reply.stopReason !== "end_turn") break;
  }
}

const client = await Pikachu.connect({ approvals: "ask" });
try {
  await inspect(await client.createSession({ cwd: process.cwd() }));
} finally {
  await client.close();
}
