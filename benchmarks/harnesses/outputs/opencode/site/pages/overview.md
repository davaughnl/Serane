# What is Pikachu?

Pikachu is a coding agent written in C++20. Give it a task and a working directory. It can explore the code, edit files, run commands, and use the results to decide what to do next.

## In your terminal

[Build the CLI](/docs/installation) and [connect a provider](/docs/providers). Then try a question from the project root:

```bash
pikachu "Trace the login flow. List the files involved."
```

Run `pikachu` without a prompt for an interactive conversation. The CLI keeps history by project and lets you [continue a conversation](/docs/conversations) later. Review the [approval modes](/docs/approvals) before asking it to change a project.

## In an application

The [JavaScript and TypeScript library](/docs/library) launches the same executable from Node.js. Open a session for each conversation, consume events as they arrive, and make approval decisions in your app. You can also [expose JavaScript functions](/docs/tools) to the model.

## How it works

The provider supplies the model. Pikachu manages conversation context, turns model requests into local tool calls, checks permissions, and sends results back to the model. File contents and tool results may leave your computer. Use a provider and workspace you trust.

Pikachu speaks the [Agent Client Protocol and Model Context Protocol](/docs/integrations). These connect editors to the agent and the agent to external tools.
