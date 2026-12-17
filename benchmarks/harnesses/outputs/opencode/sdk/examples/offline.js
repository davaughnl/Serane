import { createPikachuAgent } from 'libpikachu'
import { fixture } from './local-provider.js'

const local = await fixture(requests => requests.length === 1
  ? { name: 'mcp', input: { action: 'call', tool: 'mcp__app__score', input: { player: 'Ada' } } }
  : JSON.stringify(requests.at(-1).messages).includes('42 points') ? 'Ada has 42 points.' : 'Score unavailable.')

const agent = createPikachuAgent({
  ...local.options,
  tools: {
    score: {
      description: 'Look up a player score',
      inputSchema: { type: 'object', properties: { player: { type: 'string' } }, required: ['player'] },
      execute({ player }) {
        if (player !== 'Ada') throw new Error('Unknown player')
        return '42 points'
      }
    }
  },
  onPermission: ({ toolCall }) => toolCall.title === 'app: score' ? 'allow' : 'reject'
})
try {
  const session = await agent.session()
  for await (const event of session.prompt('How many points does Ada have?')) console.log(event)
} finally {
  await agent.close()
  await local.close()
}
