# Application tools

Give the model access to JavaScript functions through the tools option. Each function receives an input object and an AbortSignal and returns text or a promise of text.

## Register a function

```ts
import { createPikachuAgent } from 'libpikachu'

const agent = createPikachuAgent({
  provider: 'openai',
  tools: {
    score: {
      description: 'Look up a public score by player name',
      inputSchema: {
        type: 'object',
        properties: { player: { type: 'string' } },
        required: ['player']
      },
      execute({ player }) {
        if (player !== 'Ada') throw new Error('Unknown player')
        return '42 points'
      }
    }
  },
  onPermission({ toolCall }) {
    return toolCall.title === 'app: score' &&
      toolCall.rawInput.player === 'Ada' ? 'allow' : 'reject'
  }
})
try {
  const session = await agent.session()
  for await (const event of session.prompt('Use score to look up Ada')) {
    if (event.type === 'text_delta') process.stdout.write(event.delta)
  }
} finally {
  await agent.close()
}
```

## How discovery works

With tools configured, each session opens an HTTP MCP server named `app` on a random IPv4 loopback port. A per-session bearer token protects it. Pikachu receives its address and token through ACP and discovers tools through its MCP catalog. The model decides when to call them. Allow loopback traffic and bypass HTTP proxies for `127.0.0.1`.

Use names of 1–48 letters, numbers, underscores, or hyphens. Reserve `app` for this server. Avoid collisions with other configured servers.

## Protect your app

The schema describes inputs to the model. Validate them and authorize access inside `execute` on every call. Only return data safe for the model. Thrown errors become a generic failed tool result. Honor the signal in asynchronous work: closing the connection aborts the signal, but cannot forcibly stop JavaScript already running.
