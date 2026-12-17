import { Fragment, useState } from "react";
import { Icon } from "./icons.jsx";

export const slug = s => s.toLowerCase().replace(/[^a-z0-9]+/g, "-");
// Every page is a section of one document, so heading IDs are scoped by page.
export const sectionId = (page, name) => `${page}-${slug(name)}`;

function Inline({ text }) {
  return text.split(/(`[^`]+`|\[[^\]]+\]\(\w+\))/g).map((part, i) => {
    if (part.startsWith("`") && part.endsWith("`")) return <code key={i}>{part.slice(1,-1)}</code>;
    const link = part.match(/^\[([^\]]+)\]\((\w+)\)$/);
    return link ? <a key={i} href={"#"+link[2]}>{link[1]}</a> : <Fragment key={i}>{part}</Fragment>;
  });
}

function Highlight({ source }) {
  return source.split(/("[^"\n]*"|\b(?:import|from|await|new|const|try|finally|return|if|export|pikachu|npm|cmake|node)\b)/g)
    .map((part,i) => i%2 ? <span key={i} className={part.startsWith('"') ? "str" : "key"}>{part}</span> : part);
}

function Listing({ lang, source }) {
  const [copied, setCopied] = useState(false);
  async function copy(event) {
    const code = event.currentTarget.closest(".listing").querySelector("code");
    try {
      await navigator.clipboard.writeText(source);
      setCopied(true);
      setTimeout(() => setCopied(false), 1500);
    } catch {
      const range = document.createRange();
      range.selectNodeContents(code);
      const selection = getSelection();
      selection.removeAllRanges();
      selection.addRange(range);
    }
  }
  return <div className="listing"><div>{lang}<button className={`copyBtn ${copied ? "copied" : ""}`} aria-label="Copy code" onClick={copy}><Icon name="copy"/><Icon name="check"/></button></div><pre><code><Highlight source={source}/></code></pre></div>;
}

export function Block({ block }) {
  if (typeof block === "string") return <p><Inline text={block}/></p>;
  const [lang, source] = block;
  if (lang === "Note") return <aside className="note"><Inline text={source}/></aside>;
  return <Listing lang={lang} source={source}/>;
}
