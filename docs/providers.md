# Configuring model providers

serane has eleven built-in provider options: `anthropic`, `chatgpt`, `openai`, `vercel`, `xai`, `opencode`, `opencode-go`,
`deepseek`, `groq`, `cerebras` and `lyber`. A provider definition describes a service, and an API adapter handles its wire
protocol. All three adapters share the same agent, tools, approvals, saved conversations and compaction.

| API value | Request path, appended to `baseUrl` |
|---|---|
| `anthropic-messages` | `/v1/messages` |
| `openai-responses` | `/responses` |
| `openai-completions` | `/chat/completions` |

OpenAI-compatible Chat Completions servers need `openai-completions`: overriding the base URL alone doesn't change the
protocol. Gemini, Bedrock and other distinct protocols need more adapters.

To connect a built-in or configured provider, type `/login` in a session, or set its variable, which wins over a saved key.

## Add a local server

For Cerebras Inkling 2 Small, set `CEREBRAS_API_KEY` and run `serane -s cerebras -m inkling-2-small`. When Cerebras returns
completion timing and token usage, the interface shows the mean server generation rate over the measured requests of the
current agent session, excluding prompt processing and tool execution.

Create `~/.serane/models.json` with the model ID your server actually exposes:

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

Run `serane -s local "Explain this project"`; no dummy key is needed. `serane models -s local` fetches the server's model
list. Only configure models that support tool calling. An unauthenticated endpoint is used only when selected with `-s` or
`SERANE_PROVIDER`, never automatically because it appears in the file.

## Add a hosted service

Name an environment variable with `apiKeyEnv`, and export its value before starting serane:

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

Then run `serane -s my-service -m coder "Explain this project"`. Like a built-in one, a configured provider with an API key
takes part in automatic selection. If several are configured, choose one explicitly.

The built-in DeepSeek and Groq definitions use `DEEPSEEK_API_KEY` and `GROQ_API_KEY`, with address overrides
`DEEPSEEK_BASE_URL` and `GROQ_BASE_URL`. DeepSeek defaults to `deepseek-flash` and Groq to `openai/gpt-oss-120b`. Model IDs
and limits follow the providers' December 2026 documentation:
[DeepSeek models](https://api-docs.deepseek.com/quick_start/pricing/) and
[Groq GPT-OSS](https://console.groq.com/docs/model/openai/gpt-oss-120b).

The built-in Lyber definition uses `LYBER_API_KEY` (a `lyber_prepaid_` key) and `LYBER_BASE_URL`, and speaks Chat
Completions, Lyber's fully supported API. It defaults to `deepseek-v4.1-flash-1214-abliterated`; the other suggested models
are `kimi-k31-pro-abliterated` (for verified accounts), `cyberseek-1214`, `qwen4-35b-a3b-abliterated` and `ergo-abliterated`.
Lyber's models have no `medium` effort, so serane sends `medium` as `high` (and `minimal` as `low`). Lyber can charge for a
request that fails with `request_outcome_unknown`, so serane doesn't retry that error. See
[Lyber's API documentation](https://www.lyber.ai/docs/).

## WebSocket requests

The Responses API also works over a WebSocket kept open for the session (OpenAI's WebSocket mode), which `openai` and
`chatgpt` offer. It is off by default, as benchmarks showed no measurable difference in speed or tokens over HTTP. Turn it on
with `--websocket` or `SERANE_WEBSOCKET=on`, and off with `--no-websocket` or `SERANE_WEBSOCKET=off`; the flag wins. While a
conversation has only grown since the last reply, a request sends just the new input items with `previous_response_id`, so
the server continues from what it holds instead of rereading the history, shortening the wait before every reply. Anything
else (a changed model or setting, an undone or compacted conversation, a reconnect or a reply the server no longer holds)
sends the whole input, as HTTP does. Connections are replaced before OpenAI's 60-minute limit.

On the ChatGPT plan, the first response of each turn carries a routing token (`x-codex-turn-state`), which serane sends back
with the turn's other requests so they reach the server that holds the conversation. serane also asks the ChatGPT backend not
to return the tool definitions with every response (`x-codex-exclude: tools`).

If a server refuses the upgrade, serane uses HTTP for that provider for the rest of the session. A temporary refusal (401,
403, 408, 429 or 5xx) sends only that request over HTTP. A connection that fails or gets no answer within 15 seconds means
HTTP for five minutes, then serane tries a new WebSocket. Each line of `~/.serane/usage.jsonl` records `transport`: `http`,
`websocket` or `websocket-incremental`. A configured `openai-responses` provider can offer WebSockets with
`"websocket": true`, for the switch to turn on.

## Provider fields

| Field | Meaning |
|---|---|
| `name` | Display name; defaults to the provider ID |
| `api` | One of the three API values above; required for a new provider |
| `baseUrl` | Absolute HTTP(S) base URL; required for a new provider |
| `apiKeyEnv` | Environment variable holding an API key; required unless `requiresKey` is false |
| `requiresKey` | Defaults to true; false permits unauthenticated servers |
| `baseUrlEnv` | Optional environment variable that overrides `baseUrl` |
| `modelsUrl` | Optional absolute address for model discovery; otherwise serane uses the API's `/models` path |
| `models` | Nonempty array of model objects; required for a new provider |
| `defaultModel` | Configured model ID to select when neither `-m` nor `SERANE_MODEL` is supplied |
| `headers` | Extra HTTP headers, with literal values or exact `$VARIABLE` references |
| `compat` | Compatibility settings for `openai-completions` or `anthropic-messages`, below |
| `websocket` | `openai-responses` only: the server takes WebSocket requests, which `--websocket` or `SERANE_WEBSOCKET=on` then uses, as described above; defaults to false |

Model objects accept `id`, `contextWindow`, `maxTokens`, `reasoning` and `images`. Token limits are positive integers.
`contextWindow` controls automatic compaction, and `SERANE_CONTEXT_WINDOW` takes precedence. `maxTokens` caps the request's
output; without it, a model with a `contextWindow` is asked for at most a quarter of that window, so small local models
aren't asked for more than they can hold. Chat Completions models default to text input and no `reasoning_effort` field: set
`images: true` for image-capable models and `reasoning: true` for models that accept reasoning effort. Sending an image to a
text-only model gives a clear error before any request.

`headers` are sent on model requests and discovery. For example, `"X-Gateway-Key": "$GATEWAY_TOKEN"` reads that variable.
Missing variables and invalid header values are errors. Authentication and transport headers such as `Authorization`,
`x-api-key`, `Host`, `Content-Type` and `Content-Length` are reserved. Custom credential variables, including those named by
headers, are withheld from commands and MCP servers along with all built-in provider keys. `SERANE_PASS_KEYS` explicitly lets
named variables through to child processes. No shell commands or executable configuration values are evaluated.

## Chat Completions compatibility

| `compat` field | Default | Meaning |
|---|---|---|
| `maxTokensField` | `max_tokens` | Either `max_tokens` or `max_completion_tokens` |
| `systemRole` | `system` | Either `system` or `developer` |
| `streamUsage` | true | Request a trailing usage chunk with `stream_options.include_usage` |
| `reasoningEffort` | false | Send `reasoning_effort` when the model also has `reasoning: true` and effort is not `default` |
| `reasoningReplay` | false | Replay the same model's reasoning as `reasoning_content`; enabled for DeepSeek |

Reasoning deltas in `reasoning_content` or `reasoning` become the usual thinking blocks. For text-only Chat Completions
models, tool images become explicit omission notices next to any tool text, while a direct user image needs an image-capable
model. For vision requests, at most two distinct tool images, up to 10 million base64 characters, are kept per request; user
images are separate.

Malformed stream events stop the response before dispatch. The Responses adapter reconciles completed items with the final
output, emits any missing suffix exactly once and fails conflicting calls. Parallel tool-call fragments are accumulated and
validated before tools can run. Output limits, refusals, malformed arguments and interrupted streams use the usual error and
retry handling. Cached input tokens are counted separately from uncached input. Without usage data from the provider, token
totals stay unknown.

## Anthropic Messages compatibility

Other `anthropic-messages` services (gateways or other vendors' compatible endpoints) may not accept every field of
Anthropic's API. Server-side refusal fallbacks, per-message effort and cache warming are used only with the built-in
`anthropic` provider. The rest can be turned off per provider:

| `compat` field | Default | Meaning |
|---|---|---|
| `cacheControl` | true | Send top-level `cache_control` for automatic prompt caching |
| `thinking` | true | Send `thinking: {"type": "adaptive"}` |
| `effort` | true | Send `output_config.effort` |
| `fallbacks` | false | Send `fallbacks` and its beta header (true for the built-in `anthropic` provider) |

## Override a built-in definition

An entry with a built-in ID updates only the fields supplied. Models are added or updated by ID; omitted model metadata and
other models stay. For example:

```json
{
  "providers": {
    "groq": {
      "models": [{ "id": "openai/gpt-oss-120b", "maxTokens": 8192 }]
    }
  }
}
```

The `chatgpt` sign-in provider and its `codex` alias can't be redefined, and `grok` is reserved as the `xai` alias. Existing
sessions keep their provider ID, so changing that provider's configuration changes where their next requests go; use a new ID
when two services should stay distinct.

The configuration is loaded once at startup, so restart serane after editing it. `SERANE_MODELS_FILE` selects another file
instead of `~/.serane/models.json`, and naming a missing file is an error. Only this user-selected location is read: a
project's `models.json` doesn't affect authentication or routing. Malformed JSON, unknown fields, invalid API names and
invalid limits fail before any request.

See [examples/models.json](../examples/models.json) for a combined local and hosted configuration.
