# Command line

Use Serane from a project directory. Run it without arguments for an interactive chat, or pass a quoted prompt to run one task.

## Start a session

After [installation](/docs/installation) and [provider setup](/docs/providers):

```bash
serane
serane "Explain this codebase"
serane -s openai --approvals ask "Add a test for invalid input"
```

In a chat, `/model` selects a model, `/effort` changes reasoning effort, and `/approvals` changes the approval mode. Use `/compact` to summarize earlier context.

## Common options

- `-s`, `--provider`: choose the provider. `-m`, `--model`: choose its model ID.
- `-e`, `--effort`: `low`, `medium`, `high`, `xhigh`, `max`, or `default`. Support varies by model.
- `--approvals`: `ask`, `auto`, or `yolo`. Review [what each mode allows](/docs/approvals).
- `--max-turns 8`: cap the number of model requests per prompt at eight.
- `--plain`: use the text interface. `--no-color` disables color.
- `--no-save`: skip saving the conversation. `--no-undo` disables workspace snapshots.

Run `serane --help` for all flags in your build.

## Useful commands

```bash
serane models -s anthropic
serane sessions
serane mcp
serane agents
```

Use [conversation history](/docs/conversations) to resume work or [connect an editor](/docs/integrations) over ACP.
