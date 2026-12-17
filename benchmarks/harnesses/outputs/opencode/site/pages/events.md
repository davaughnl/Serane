# Streaming events

Each prompt returns an async iterable of AgentEvent. Switch on the event type to render text, tool activity, or usage.

## Read a stream

```ts
import type { Session } from 'libpikachu'

async function run(session: Session, prompt: string) {
  for await (const event of session.prompt(prompt)) {
    switch (event.type) {
      case 'text_delta':
        process.stdout.write(event.delta)
        break
      case 'tool_call':
        console.log(event.toolCallId, event.title, event.rawInput)
        break
      case 'tool_call_update':
        console.log(event.toolCallId, event.status, event.content)
        break
      case 'done':
        console.log(event.stopReason, event.usage.totalTokens)
    }
  }
}
```

## Event types

- `text_delta` and `thought_delta` carry a text fragment in `delta`. Thought summaries depend on the model.
- `tool_call` starts a pending call. Match updates by `toolCallId`. `kind` describes the operation and `title` is a display label.
- `tool_call_update` reports `in_progress`, `completed`, or `failed`. Optional `content` holds text blocks or file diffs. Some outputs are truncated by the engine.
- `usage_update` reports `used` and `size` from ACP. The current engine sends a fixed size of 1,000,000; do not use it as the actual model limit.
- `done` holds the stop reason and token usage, including cached tokens where available.

## Errors and completion

Stop reasons are `end_turn`, `cancelled`, `refusal`, `max_tokens`, and `max_turn_requests`. Pikachu may send notices, denials, or provider errors as text and still return `end_turn`. Inspect the stream before treating a task as successful.

Startup, transport, and JSON-RPC errors reject the session promise or throw during iteration. Wrap both in `try` / `finally` to ensure cleanup. Consume streams promptly: events buffer in memory as the child runs.
