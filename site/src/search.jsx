import { useEffect, useRef, useState } from "react";
import { pages } from "../pages.js";
import { sectionId } from "./content.jsx";

export function Search({ dialogRef }) {
  const [query,setQuery] = useState("");
  const input = useRef(null);
  const results = useRef(null);
  useEffect(() => {
    const keydown = e => {
      if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === "k") {
        e.preventDefault();
        if (!dialogRef.current.open) dialogRef.current.showModal();
      }
    };
    document.addEventListener("keydown", keydown);
    return () => document.removeEventListener("keydown", keydown);
  }, [dialogRef]);
  const q = query.trim().toLowerCase();
  const matches = pages.flatMap(([group,id,title,lead,...sections]) => {
    const main = [group,title,lead].join(" ").toLowerCase().includes(q);
    const found = sections.find(s => s.flat().join(" ").toLowerCase().includes(q));
    return main || found ? [{id,title,sub:main ? group : found[0],hash:main ? id : sectionId(id, found[0])}] : [];
  });
  function keydown(e) {
    if (e.key === "Enter" && e.target === input.current) {
      e.preventDefault();
      results.current.firstElementChild?.click();
    }
    if (["ArrowDown","ArrowUp"].includes(e.key)) {
      e.preventDefault();
      const items = [input.current,...results.current.querySelectorAll("a")];
      items[(items.indexOf(e.target)+items.length+(e.key === "ArrowDown" ? 1 : -1))%items.length].focus();
    }
  }
  return <dialog ref={dialogRef} aria-label="Search documentation" onKeyDown={keydown}
    onClick={e => {if (e.target === e.currentTarget) e.currentTarget.close();}}
    onClose={() => setQuery("")} onToggle={() => {if (dialogRef.current.open) input.current.focus();}}>
    <form method="dialog"><i/><input ref={input} autoFocus placeholder="search the docs" aria-label="Search documentation" value={query} onChange={e => setQuery(e.target.value)}/><kbd>esc</kbd></form>
    <div id="results" ref={results}>{matches.length ? matches.map(m => <a key={m.id} href={"#"+m.hash} onClick={() => dialogRef.current.close()}>{m.title}<small>{m.sub}</small></a>) : "No matching pages."}</div>
  </dialog>;
}
