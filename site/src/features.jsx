import { Inline } from "./content.jsx";

// Name, description and the section with more.
const features = [
  ["Every provider in one session", "Type `/login` to sign in with ChatGPT or paste an API key. `/model` lists the models of everything you’ve connected.", "providers"],
  ["A team of agents", "Use `/team` to add a reviewer, tester or your own role. Each can run on a different model, or on Claude Code or Codex.", "team"],
  ["Progress as it happens", "See its thinking, the file being written and command output live. It notifies you when it’s done or needs you.", "cli"],
  ["Undo for file changes", "`/undo` puts back your project’s files as they were before the last turn, including changes made by commands.", "undo"],
  ["Fix a server over SSH", "`pikachu ssh user@server` works there for one session, then removes itself. Your keys stay on your computer.", "ssh"],
  ["Web search", "Looks up current docs and errors through Exa. No key needed to start.", "websearch"],
  ["Browser control", "Start with `--browser` to let it open pages, click and type in an isolated Chrome.", "browser"],
  ["Your own tools", "Connect MCP servers, or embed the same agent in a Node.js app with the SDK.", "tools"],
];

export function Features() {
  return <section className="features" aria-labelledby="features">
    <h2 id="features">What it does</h2>
    <ul>{features.map(([name, text, page]) => <li key={page}>
      <h3><a href={`#${page}`}>{name}</a></h3><p><Inline text={text}/></p></li>)}</ul>
  </section>;
}
