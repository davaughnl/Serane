# Providers and models

Choose who receives your prompts and project context. The CLI and Node.js library share provider configuration.

## Credentials

Set credentials in your shell or secret manager. Keep them out of source files and browser bundles.

- **OpenAI**: `openai` reads `OPENAI_API_KEY`.
- **Anthropic**: `anthropic` reads `ANTHROPIC_API_KEY`.
- **ChatGPT**: run `pikachu login`, then use `-p chatgpt`. Availability depends on your account. `pikachu logout` removes the sign-in.
- **Vercel**: `vercel` reads `AI_GATEWAY_API_KEY`.
- **Other services**: `xai`, `deepseek`, and `groq` read `XAI_API_KEY`, `DEEPSEEK_API_KEY`, and `GROQ_API_KEY` respectively. `opencode` and `opencode-go` use `OPENCODE_API_KEY`.

## Select a model

List provider models, then choose an ID available to your account. For example:

```bash
pikachu models -p openai
pikachu -p openai -m gpt-6.2-sol "Summarize the README"
```

`PIKACHU_PROVIDER` and `PIKACHU_MODEL` set defaults. In Node, pass `provider` and `model` to [createPikachuAgent](/docs/api). Omit `model` to use the configured default.

## Local server

For a Chat Completions server with tool calling, put this in `~/.pikachu/models.json`. Replace the model ID with the one your server exposes.

```json
{
  "providers": {
    "local": {
      "name": "Local server",
      "api": "openai-completions",
      "baseUrl": "http://127.0.0.1:1234/v1",
      "requiresKey": false,
      "models": [{ "id": "your-model-id" }]
    }
  }
}
```

Select it explicitly with `pikachu -p local -e default`. `PIKACHU_MODELS_FILE` overrides the config path. Changing a base URL alone keeps the original wire protocol.
