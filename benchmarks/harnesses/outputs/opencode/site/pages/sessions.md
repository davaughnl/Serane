# Sessions and prompts

Create one agent for a configuration and open a session per conversation. Each session owns a separate engine process and its working directory.

## Keep context

```ts
import { createPikachuAgent } from 'libpikachu'

const agent = createPikachuAgent({ provider: 'anthropic' })
try {
  const session = await agent.session({ cwd: process.cwd() })
  for (const text of ['Find the entry point', 'What calls it?']) {
    for await (const event of session.prompt(text)) {
      if (event.type === 'text_delta') process.stdout.write(event.delta)
    }
  }
  await session.close()
} finally {
  await agent.close()
}
```

`prompt` starts on iteration. Finish one stream before starting another on that session. Concurrent turns on the same session throw. Separate sessions can run concurrently, but writes to shared directories can conflict.

## Cancel a turn

Call `session.cancel()` during a turn to send an ACP cancellation notification. Continue reading until the final event. Cancellation is cooperative. It cannot roll back side effects. Breaking out of the loop also requests cancellation and closes an unresponsive session after two seconds.

## Shut down

`await session.close()` releases a single session. `await agent.close()` closes all sessions, including those starting up, and prevents new ones. Both are safe to call again. Shutdown ends stdin and forces termination if the child has not exited after 1.5 seconds.

An ACP session ID is valid only in its running process. Store any transcript your application needs before closing.
