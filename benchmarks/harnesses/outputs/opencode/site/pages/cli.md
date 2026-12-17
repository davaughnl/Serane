# Command line

Use Pikachu from a project directory. Run it without arguments for an interactive chat, or pass a quoted prompt to run one task.

## Start a session

After [installation](/docs/installation) and [provider setup](/docs/providers):

```bash
pikachu
pikachu "Explain this codebase"
pikachu -p openai --approvals ask "Add a test for invalid input"
```

In a chat, `/model` selects a model, `/effort` changes reasoning effort, and `/approvals` changes the approval mode. Use `/compact` to summarize earlier context.

## Common options

- `-p`, `--provider`: choose the provider. `-m`, `--model`: choose its model ID.
- `-e`, `--effort`: `low`, `medium`, `high`, `xhigh`, `max`, or `default`. Support varies by model.
- `--approvals`: `ask`, `auto`, or `yolo`. Review [what each mode allows](/docs/approvals).
- `--max-turns 8`: cap the number of model requests per prompt at eight.
- `--plain`: use the text interface. `--no-color` disables color.
- `--no-save`: skip saving the conversation. `--no-undo` disables workspace snapshots.

Run `pikachu --help` for all flags in your build.

## Useful commands

```bash
pikachu models -p anthropic
pikachu sessions
pikachu mcp
pikachu agents
```

Use [conversation history](/docs/conversations) to resume work or [connect an editor](/docs/integrations) over ACP.
