import { Fragment, useEffect, useState } from "react";
import { pages } from "../pages.js";
import { Block, sectionId } from "./content.jsx";
import { DocNav, SearchBox } from "./navigation.jsx";
import { Intro } from "./intro.jsx";

const headings = pages.flatMap(([, id, , , ...sections]) => [[id, null], ...sections.map(([name]) => [id, sectionId(id, name)])]);

// The page and section whose heading was last scrolled past.
function useActive() {
  const [active, setActive] = useState(headings[0]);
  useEffect(() => {
    const track = () => setActive(headings.filter(([page, section]) =>
      document.getElementById(section ?? page)?.getBoundingClientRect().top < 140).at(-1) ?? headings[0]);
    track();
    addEventListener("scroll", track, { passive: true });
    return () => removeEventListener("scroll", track);
  }, []);
  return active;
}

export function Docs({ onSearch }) {
  const [page, section] = useActive();
  return <div className="docs wrap" id="docs">
    <aside className="side"><SearchBox onSearch={onSearch}/><nav><DocNav page={page} section={section}/></nav></aside>
    <article><Intro/>{pages.map(([group, id, title, lead, ...sections]) => <section className="page" key={id} id={id}>
      <div className="crumb"><i/>{group}</div>
      <h2>{title}</h2><p className="lead">{lead}</p>
      {sections.map(([name, ...blocks]) => <Fragment key={name}><h3 id={sectionId(id, name)}>{name}</h3>
        {blocks.map((block, i) => <Block key={i} block={block}/>)}</Fragment>)}
    </section>)}</article>
  </div>;
}
