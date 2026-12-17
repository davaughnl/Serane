import { createPikachuAgent, type Session } from 'libpikachu'

async function review(session: Session, prompt: string) {
  for await (const event of session.prompt(prompt)) {
    switch (event.type) {
      case 'text_delta': process.stdout.write(event.delta); break
      case 'tool_call': console.error(event.toolCallId, event.title); break
      case 'tool_call_update': console.error(event.toolCallId, event.status); break
      case 'done': console.log('\n', event.stopReason, event.usage.totalTokens); break
    }
  }
}

const agent = createPikachuAgent({
  binary: process.env.PIKACHU_BIN,
  provider: process.env.PIKACHU_PROVIDER ?? 'openai',
  model: process.env.PIKACHU_MODEL,
  approvals: 'ask',
  onPermission: () => 'reject'
})
try {
  const session = await agent.session()
  await review(session, 'Review the latest git diff without making changes.')
  await review(session, 'Which test cases would you prioritize for this diff?')
} finally {
  await agent.close()
}
