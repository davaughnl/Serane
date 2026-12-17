# Permissions

Set onPermission to decide how your app handles actions that require approval. Missing handlers, exceptions, and invalid responses result in rejection.

## Review a request

This example asks a human to review each request. Use a trusted UI and show the complete input, including paths and diffs.

```js
import { createInterface } from 'node:readline/promises'
import { createPikachuAgent } from 'libpikachu'

const ui = createInterface({ input: process.stdin, output: process.stdout })
const agent = createPikachuAgent({
  approvals: 'ask',
  async onPermission({ toolCall }) {
    console.dir(toolCall, { depth: null })
    return (await ui.question('Allow once? [y/N] ')) === 'y'
      ? 'allow' : 'reject'
  }
})
try {
  const session = await agent.session()
  for await (const event of session.prompt('Create hello.txt')) {
    if (event.type === 'done') console.log(event.stopReason)
  }
} finally {
  ui.close()
  await agent.close()
}
```

## Decisions

Return `allow` for one call, `reject` to deny, or `cancel` to stop the turn. `always` is accepted only when offered in `options`. Review the scope in the option name before granting it for the session.

## Trust boundary

Only requests escalated by the engine reach this handler. Ordinary reads and some other operations run automatically, depending on [approval mode](/docs/approvals). Approve based on actual inputs and context. Display titles alone are insufficient for authorization.

Child processes inherit environment variables. Pikachu also loads the login shell environment, user MCP configuration, and already-trusted project servers. Use a restricted OS account or container for untrusted work.
