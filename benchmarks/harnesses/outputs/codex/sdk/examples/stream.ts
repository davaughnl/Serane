import { createAgent, type AgentEvent } from 'libpikachu'

function display(event: AgentEvent) {
  switch (event.type) {
    case 'text': process.stdout.write(event.delta); break
    case 'tool': console.error(event.id, event.title); break
    case 'tool_update': console.error(event.id, event.status); break
    case 'done': console.error(event.stopReason, event.usage); break
  }
}

const agent = createAgent({
  provider: process.env.PIKACHU_PROVIDER ?? 'chatgpt',
  model: process.env.PIKACHU_MODEL,
  approvals: 'ask',
  onPermission: () => 'reject'
})
try {
  const session = await agent.session()
  for (const prompt of ['Read README.md', 'Summarize it in one sentence']) {
    for await (const event of session.prompt(prompt)) display(event)
  }
} finally {
  await agent.close()
}
