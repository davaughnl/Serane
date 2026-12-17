import { createPikachuAgent } from 'libpikachu'

const agent = createPikachuAgent({
  binary: process.env.PIKACHU_BIN,
  provider: process.env.PIKACHU_PROVIDER ?? 'openai',
  model: process.env.PIKACHU_MODEL,
  onPermission({ toolCall }) {
    console.error('Blocked:', toolCall.title)
    return 'reject'
  }
})
try {
  const session = await agent.session()
  for await (const event of session.prompt(process.argv[2] ?? 'Explain this project.')) {
    if (event.type === 'text_delta') process.stdout.write(event.delta)
    if (event.type === 'tool_call') console.error(event.title)
    if (event.type === 'done') console.log('\n', event.stopReason, event.usage)
  }
} finally {
  await agent.close()
}
