import { createInterface } from 'node:readline/promises'
import { createAgent } from 'libpikachu'
import { fileURLToPath } from 'node:url'

const agent = createAgent({
  provider: process.env.PIKACHU_PROVIDER ?? 'chatgpt',
  async onPermission({ toolCall }) {
    if (!process.stdin.isTTY) return 'reject'
    console.error(JSON.stringify(toolCall, null, 2))
    const reader = createInterface({ input: process.stdin, output: process.stderr })
    try {
      return await reader.question('Allow once? [y/N] ') === 'y' ? 'allow' : 'reject'
    } finally {
      reader.close()
    }
  }
})
try {
  const session = await agent.session({
    mcpServers: [{ name: 'app', command: process.execPath,
      args: [fileURLToPath(new URL('./tools.js', import.meta.url))] }]
  })
  for await (const event of session.prompt('Use app lookup to find when v1 shipped.')) {
    if (event.type === 'text') process.stdout.write(event.delta)
    if (event.type === 'tool') console.error(event.title)
  }
} finally {
  await agent.close()
}
