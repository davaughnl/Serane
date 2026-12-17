import { createAgent, type AgentEvent } from "libpikachu";

function display(event: AgentEvent) {
  switch (event.type) {
    case "text": process.stdout.write(event.delta); break;
    case "tool_call": console.error(event.toolCallId, event.title); break;
    case "tool_update": console.error(event.toolCallId, event.status); break;
    case "done": console.error(event.stopReason, event.usage.totalTokens); break;
  }
}

const agent = await createAgent({
  executable: process.env.PIKACHU_BIN,
  provider: process.env.PIKACHU_PROVIDER ?? "anthropic",
  model: process.env.PIKACHU_MODEL,
  approvals: "ask"
});
try {
  const session = await agent.session({
    cwd: process.cwd(),
    onPermission({ toolCall }) {
      console.error("Rejecting", JSON.stringify(toolCall.title));
      return "reject";
    }
  });
  const cancel = () => session.cancel();
  process.once("SIGINT", cancel);
  try {
    for await (const event of session.stream("Explain this project's architecture.")) display(event);
  } finally {
    process.off("SIGINT", cancel);
  }
} finally {
  await agent.close();
}
