# API reference

Import createSeraneAgent and its types from the local ES module libserane. All configuration fields are optional.

## Agent options

```ts
import { createSeraneAgent, type AgentOptions } from 'libserane'

const options: AgentOptions = {
  binary: 'serane',
  provider: 'openai',
  model: 'gpt-6.2-sol',
  cwd: process.cwd(),
  approvals: 'ask',
  env: { SERANE_USAGE_LOG: 'off' }
}
const agent = createSeraneAgent(options)
```

- `binary`: executable on PATH or an absolute path. It must support Serane ACP v1.
- `provider`, `model`: CLI provider and model IDs. Omitted values use engine configuration.
- `cwd`: existing workspace path, resolved from the Node process directory.
- `env`: child environment overrides merged into `process.env`. The CLI can also load login shell variables.
- `approvals`: `ask` (default), `auto`, or `yolo`.
- `onPermission`: [permission callback](/docs/permissions) taking `Permission` and returning `Decision` or a promise.
- `tools`: dictionary of [Tool definitions](/docs/tools).

## Agent methods

`agent.session({ cwd? })` resolves to a `Session`. It starts the engine and performs the ACP handshake with a 30-second startup timeout. `agent.close()` returns a promise that resolves after all children close.

## Session methods

- `session.id`: read-only ACP identifier.
- `session.prompt(text)`: [async iterable of AgentEvent](/docs/events). Requires a nonempty string.
- `session.cancel()`: request cancellation of the active prompt.
- `session.close()`: return a promise for session shutdown.

## Exported types

`Agent`, `AgentOptions`, `Session`, `AgentEvent`, `Usage`, `Content`, `ToolCall`, `Permission`, `Decision`, and `Tool` are available as named type imports.
