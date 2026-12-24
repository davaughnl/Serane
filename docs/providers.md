# Configuring model providers

pikachu has eleven built-in provider options: `anthropic`, `chatgpt`, `openai`, `vercel`, `xai`, `opencode`,
`opencode-go`, `deepseek`, `groq`, `cerebras`, and `lyber`. Provider definitions describe a service; API adapters handle its wire protocol.
All three adapters use the same agent, tools, approvals, saved conversations, and compaction.

| API value | Request path, appended to `baseUrl` |
|---|---|
| `anthropic-messages` | `/v1/messages` |
| `openai-responses` | `/responses` |
| `openai-completions` | `/chat/completions` |

OpenAI-compatible Chat Completions servers need `openai-completions`; a base URL override alone does not change
the protocol. Gemini, Bedrock and other distinct protocols need additional adapters.

To connect a built-in or configured provider, type `/login` in a session, or set its variable. A variable wins over a saved key.

## Add a local server

For Cerebras Inkling 2 Small, set `CEREBRAS_API_KEY` and run `pikachu -p cerebras -m inkling-2-small`.
When Cerebras returns completion timing and token usage, the interface shows the mean server generation rate
across measured requests in the current agent session. It excludes prompt processing and tool execution.

Create `~/.pikachu/models.json` with the model ID actually exposed by your server:

```json
{
  "providers": {
    "local": {
      "name": "Local server",
      "api": "openai-completions",
      "baseUrl": "http://127.0.0.1:1234/v1",
      "requiresKey": false,
      "models": [
        { "id": "your-loaded-model-id", "contextWindow": 32768, "maxTokens": 8192 }
      ]
    }
  }
}
```

Run `pikachu -p local "Explain this project"`. No dummy key is needed. `pikachu models -p local` fetches the server's model
list. Only configure models that support tool calling. An unauthenticated endpoint is selected explicitly with
`-p` or `PIKACHU_PROVIDER`, rather than being chosen automatically whenever it appears in the file.

## Add a hosted service

Use `apiKeyEnv` to name an environment variable, then export its value before starting pikachu:

```json
{
  "providers": {
    "my-service": {
      "api": "openai-completions",
      "baseUrl": "https://api.example.com/v1",
      "apiKeyEnv": "MY_SERVICE_API_KEY",
      "models": [
        { "id": "coder", "contextWindow": 131072, "maxTokens": 16384 }
      ]
    }
  }
}
```

Then run `pikachu -p my-service -m coder "Explain this project"`. A configured provider with an API key participates
in automatic selection, just like built-in providers. If several are configured, choose one explicitly.

The built-in DeepSeek and Groq definitions use `DEEPSEEK_API_KEY` and `GROQ_API_KEY`, with address overrides
`DEEPSEEK_BASE_URL` and `GROQ_BASE_URL`. DeepSeek defaults to `deepseek-flash`; Groq defaults to
`openai/gpt-oss-120b`. Model IDs and limits are based on the providers' December 2026 documentation:
[DeepSeek models](https://api-docs.deepseek.com/quick_start/pricing/) and
[Groq GPT-OSS](https://console.groq.com/docs/model/openai/gpt-oss-120b).

The built-in Lyber definition uses `LYBER_API_KEY` (a `lyber_prepaid_` key) and `LYBER_BASE_URL`, and speaks Chat
Completions, Lyber's fully supported API. It defaults to `deepseek-v4.1-flash-1214-abliterated`; the other suggested
models are `kimi-k31-pro-abliterated` (for verified accounts), `cyberseek-1214`, `qwen4-35b-a3b-abliterated` and
`ergo-abliterated`. Lyber's models have no `medium` effort, so pikachu sends `medium` as `high` (and `minimal` as
`low`). Lyber can charge for a request that fails with `request_outcome_unknown`, so pikachu doesn't retry that error.
See [Lyber's API documentation](https://www.lyber.ai/docs/).

## WebSocket requests

The Responses API can also be used over a WebSocket that stays open for the session (OpenAI's WebSocket mode).
`openai` and `chatgpt` offer it. It is off by default, because in benchmarks it made no measurable difference to
speed or tokens over HTTP: turn it on with `--websocket` or `PIKACHU_WEBSOCKET=on` (`--no-websocket` and
`PIKACHU_WEBSOCKET=off` turn it off; the flag wins over the variable). When a conversation has only grown since the last reply, each request
sends just the new input items with `previous_response_id`, so the server continues from what it already holds
instead of reading the whole history again. This shortens the wait before every reply. Anything else (a changed
model or setting, an undone or compacted conversation, a reconnect, or a reply the server no longer holds) sends
the whole input, as HTTP does. A connection is replaced before OpenAI's 60-minute limit.

On the ChatGPT plan, the first response of each turn carries a routing token (`x-codex-turn-state`), which pikachu
sends back with the rest of that turn's requests so they reach the server that holds the conversation. pikachu also
asks the ChatGPT backend not to send the tool definitions back with every response (`x-codex-exclude: tools`).

If a server refuses the upgrade, pikachu sends that provider's requests over HTTP for the rest of the session. A
temporary refusal (401, 403, 408, 429 or 5xx) sends only that request over HTTP. A connection that fails or gets no
answer within 15 seconds sends requests over HTTP for five minutes, then pikachu tries a new WebSocket. Each line of `~/.pikachu/usage.jsonl` records
`transport`: `http`, `websocket`, or `websocket-incremental`. A configured `openai-responses` provider can offer it
with `"websocket": true`, for the switch to turn on.

## Provider fields

| Field | Meaning |
|---|---|
| `name` | Display name; defaults to the provider ID |
| `api` | One of the three API values above; required for a new provider |
| `baseUrl` | Absolute HTTP(S) base URL; required for a new provider |
| `apiKeyEnv` | Environment variable holding an API key; required unless `requiresKey` is false |
| `requiresKey` | Defaults to true; false permits unauthenticated servers |
| `baseUrlEnv` | Optional environment variable that overrides `baseUrl` |
| `modelsUrl` | Optional absolute address for model discovery; otherwise pikachu uses the API's `/models` path |
| `models` | Nonempty array of model objects; required for a new provider |
| `defaultModel` | Configured model ID to select when neither `-m` nor `PIKACHU_MODEL` is supplied |
| `headers` | Extra HTTP headers, with literal values or exact `$VARIABLE` references |
| `compat` | Compatibility settings for `openai-completions` or `anthropic-messages`, below |
| `websocket` | `openai-responses` only: the server takes WebSocket requests, which `--websocket` or `PIKACHU_WEBSOCKET=on` then uses, as described above; defaults to false |

Model objects accept `id`, `contextWindow`, `maxTokens`, `reasoning`, and `images`. Token limits are positive
integers. `contextWindow` controls automatic compaction; `PIKACHU_CONTEXT_WINDOW` takes precedence. `maxTokens`
caps the request's output limit; without it, a model with a `contextWindow` is asked for at most a quarter of that
window, so small local models are not asked for more output than they can hold. Chat Completions models default to text input and no `reasoning_effort` field;
set `images: true` for image-capable models and `reasoning: true` for models accepting reasoning effort.
An image sent to a text-only model produces a clear error before any request is made.

`headers` are sent on model requests and discovery. For example, `"X-Gateway-Key": "$GATEWAY_TOKEN"` reads that
variable. Missing variables and invalid header values fail with an error. Authentication and transport headers
such as `Authorization`, `x-api-key`, `Host`, `Content-Type`, and `Content-Length` are reserved.
Custom credential variables, including those referenced by headers, are withheld from commands and MCP servers,
alongside all built-in provider keys. `PIKACHU_PASS_KEYS` explicitly allows named variables to child processes.
No shell commands or executable configuration values are evaluated.

## Chat Completions compatibility

| `compat` field | Default | Meaning |
|---|---|---|
| `maxTokensField` | `max_tokens` | Either `max_tokens` or `max_completion_tokens` |
| `systemRole` | `system` | Either `system` or `developer` |
| `streamUsage` | true | Request a trailing usage chunk with `stream_options.include_usage` |
| `reasoningEffort` | false | Send `reasoning_effort` when the model also has `reasoning: true` and effort is not `default` |
| `reasoningReplay` | false | Replay the same model's reasoning as `reasoning_content`; enabled for DeepSeek |

Reasoning deltas in `reasoning_content` or `reasoning` are normalized into the existing thinking blocks.
For text-only Chat Completions models, tool images become explicit omission notices alongside any tool text.
A direct user image requires an image-capable model. For vision requests, the harness retains at most two
distinct tool images and up to 10 million base64 characters across the request. User images are separate.

Malformed stream events stop the response before dispatch. The Responses adapter reconciles completed
items with final output and emits any missing suffix exactly once. Conflicting calls fail validation.
Parallel tool-call fragments are accumulated and validated before tools can execute. Output limits, refusals,
malformed arguments, and interrupted streams use the existing agent error and retry handling. Cached input tokens
are accounted for separately from uncached input. Without provider usage data, token totals remain unknown.

## Anthropic Messages compatibility

Other services that speak `anthropic-messages` (gateways, or other vendors' Anthropic-compatible endpoints) may
not accept every field Anthropic's own API takes. Server-side refusal fallbacks, per-message effort and cache warming
are only used with the built-in `anthropic` provider. The rest can be turned off per provider:

| `compat` field | Default | Meaning |
|---|---|---|
| `cacheControl` | true | Send top-level `cache_control` for automatic prompt caching |
| `thinking` | true | Send `thinking: {"type": "adaptive"}` |
| `effort` | true | Send `output_config.effort` |
| `fallbacks` | false | Send `fallbacks` and its beta header (true for the built-in `anthropic` provider) |

## Override a built-in definition

Entries with a built-in ID update only the fields supplied. Models are added or updated by ID; omitted model
metadata and other existing models remain available. For example:

```json
{
  "providers": {
    "groq": {
      "models": [{ "id": "openai/gpt-oss-120b", "maxTokens": 8192 }]
    }
  }
}
```

The `chatgpt` sign-in provider and its `codex` alias cannot be redefined. `grok` is reserved as the `xai` alias.
Existing sessions retain their provider ID; changing that provider's configuration changes where subsequent
requests go, so use a new provider ID when two services should remain distinct.

The configuration is loaded once per process at startup. Restart pikachu after editing it. `PIKACHU_MODELS_FILE` selects
another file instead of `~/.pikachu/models.json`; a missing explicit file is an error. Configuration is read only
from this user-selected location. Project-local `models.json` files do not affect authentication or routing.
Malformed JSON, unknown fields, invalid API names and invalid limits fail before requests are sent.

See [examples/models.json](../examples/models.json) for a combined local and hosted configuration.
