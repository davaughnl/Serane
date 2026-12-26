import { Serane, type AgentEvent, type Session } from "serane-sdk";

function logTool(event: AgentEvent) {
  if (event.type === "tool") console.error(event.toolCallId, event.status === "pending" ? event.title : event.status);
}

async function inspect(session: Session) {
  for (const question of ["Find the entry point.", "What calls it?"]) {
    const { text, stopReason } = await session.prompt(question, { onEvent: logTool });
    console.log(text);
    if (stopReason !== "end_turn") return;
  }
}

const client = await Serane.connect({ approvals: "auto" });
try {
  await inspect(await client.createSession({ cwd: process.cwd() }));
} finally {
  await client.close();
}
