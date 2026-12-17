import { useEffect, useRef, useState } from "react";
import { pages } from "../pages.js";
import { Icon } from "./icons.jsx";
import { sectionId } from "./content.jsx";
import { LogoTile, PixelMark, palette } from "./pixel.jsx";

const groups = [...new Set(pages.map(p => p[0]))];
const shortcut = /Mac|iPhone|iPad/.test(navigator.platform) ? "⌘K" : "Ctrl K";

export function Logo() {
  return <a className="logo" href="#top" aria-label="Pikachu home"><LogoTile/><PixelMark className="nav-mark" color={palette.yellow} shadow={palette.pink}/></a>;
}

function Links() {
  return <><a href="#overview">Docs</a><a href="#cli">CLI</a><a href="#sdk">SDK</a></>;
}

export function SearchBox({ onSearch }) {
  return <button className="searchbox" onClick={onSearch}><Icon name="search"/><span>Search</span><kbd>{shortcut}</kbd></button>;
}

// Pages by group; the page being read lists its sections as a tree.
export function DocNav({ page, section }) {
  return groups.map(group => <section key={group}><b>{group}</b>
    {pages.filter(p => p[0] === group).map(([, key, title, , ...sections]) => <div key={key}>
      <a aria-current={page === key ? "true" : undefined} href={"#" + key}>{title}</a>
      {page === key && <div className="tree">{sections.map(([name]) =>
        <a key={name} className={section === sectionId(key, name) ? "active" : ""} href={"#" + sectionId(key, name)}>{name}</a>)}</div>}
    </div>)}
  </section>);
}

export function Header({ onTheme, onSearch }) {
  const [open, setOpen] = useState(false);
  const header = useRef(null);
  useEffect(() => {
    const close = e => { if (!header.current?.contains(e.target) || e.key === "Escape" || e.target.closest?.(".drawer a")) setOpen(false); };
    const media = matchMedia("(max-width: 900px)");
    const resize = () => setOpen(false);
    document.addEventListener("click", close);
    document.addEventListener("keydown", close);
    media.addEventListener("change", resize);
    return () => {
      document.removeEventListener("click", close);
      document.removeEventListener("keydown", close);
      media.removeEventListener("change", resize);
    };
  }, []);
  const search = () => { setOpen(false); onSearch(); };
  return <header ref={header}><div className="bar wrap"><Logo/>
    <nav className="links"><Links/></nav>
    <button id="search" aria-label="Search docs" onClick={search}><Icon name="search"/></button>
    <button id="theme" aria-label="Switch theme" onClick={onTheme}><Icon name="moon"/><Icon name="sun"/></button>
    <a className="pill primary" href="#installation">Get started</a>
    <button id="menu" aria-label="Navigation" aria-expanded={open} onClick={() => setOpen(!open)}><Icon name="menu"/></button>
  </div><nav className="drawer" hidden={!open}><SearchBox onSearch={search}/><DocNav/></nav></header>;
}

export function Footer() {
  return <footer><div className="wrap">
    <a className="status" href="#top"><PixelMark color={palette.yellow}/><span>fast, minimal coding agent</span></a>
    <nav><Links/></nav>
  </div></footer>;
}
