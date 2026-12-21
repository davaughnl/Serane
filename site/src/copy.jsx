import { useState } from "react";
import { Icon } from "./icons.jsx";

// Copies `source`. Where the clipboard is blocked, selects the code beside the button instead.
export function CopyButton({ source, label }) {
  const [copied, setCopied] = useState(false);
  async function copy(event) {
    const code = event.currentTarget.closest(".listing,.install").querySelector("code");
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
  return <button className={`copyBtn ${copied ? "copied" : ""}`} aria-label={label} onClick={copy}><Icon name="copy"/><Icon name="check"/></button>;
}
