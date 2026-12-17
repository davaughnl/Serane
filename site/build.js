import { mkdirSync, writeFileSync, copyFileSync } from "node:fs";
import { landscape } from "./art.js";
import { pages } from "./pages.js";

mkdirSync("dist", { recursive: true });
const write = (name, data) => writeFileSync("dist/"+name, data);
for (const file of ["style.css","ui.js"]) copyFileSync(file,"dist/"+file);
for (const font of ["geist","geist-mono"]) {
  const dir = `node_modules/@fontsource-variable/${font}`;
  copyFileSync(`${dir}/files/${font}-latin-wght-normal.woff2`,`dist/${font}.woff2`);
  copyFileSync(`${dir}/LICENSE`,`dist/${font}-LICENSE.txt`);
}
write("mountains.svg",landscape());
const bolt = `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 32"><path fill="#ffda22" stroke="#191a18" stroke-width="2" stroke-linejoin="round" d="M14 2h14l-9 11h8L9 31l4-12H5z"/></svg>`;
write("bolt.svg",bolt);
const paths = {
  search:"M18 10a8 8 0 1 1-16 0 8 8 0 1 1 16 0M16 16l6 6",
  moon:"M21 14A9.5 9.5 0 0 1 10 3a9.5 9.5 0 1 0 11 11Z",
  sun:"M17 12a5 5 0 1 1-10 0 5 5 0 1 1 10 0M12 2v2m0 16v2M2 12h2m16 0h2M5 5l1 1m12 12 1 1M5 19l1-1M18 6l1-1",
  arrow:"M4 12h16m-6-6 6 6-6 6", menu:"M3 6h18M3 12h18M3 18h18",
  copy:"M9 9h12v12H9zM15 5V3H3v12h2", check:"M4 12l5 5L20 6",
  terminal:"M2 4h20v16H2zM6 9l3 3-3 3m6 0h5",
  code:"M6 7l-5 5 5 5m12-10 5 5-5 5M14 4l-4 16",
  book:"M12 6Q7 3 2 5v14q5-2 10 1 5-3 10-1V5q-5-2-10 1v14",
  box:"M12 2l10 5v10l-10 5-10-5V7zM2 7l10 5 10-5M12 12v10M7 5l10 5"
};
const icon = key => `<svg aria-hidden="true" class="icon ${key}" viewBox="0 0 24 24"><path d="${paths[key]}"/></svg>`;
const esc = s => s.replaceAll("&","&amp;").replaceAll("<","&lt;").replaceAll(">","&gt;");
const slug = s => s.toLowerCase().replace(/[^a-z0-9]+/g,"-");
const inline = s => esc(s).replace(/`([^`]+)`/g,"<code>$1</code>").replace(/\[([^\]]+)\]\((\w+)\)/g,'<a href="$2.html">$1</a>');
const highlight = s => esc(s).replace(/("[^"\n]*"|\b(?:import|from|await|new|const|try|finally|return|if|export)\b|\b(?:pikachu|npm|cmake|node)\b)/g,
  t => `<span class="${t.startsWith('"')?"str":"key"}">${t}</span>`);
function content(block) {
  if (typeof block === "string") return `<p>${inline(block)}</p>`;
  const [lang,source] = block;
  if (lang === "Note") return `<aside>${inline(source)}</aside>`;
  return `<div class="listing"><div>${lang}<button class="copyBtn" aria-label="Copy code">${icon("copy")}${icon("check")}</button></div><pre><code>${highlight(source)}</code></pre></div>`;
}
const logo = `<a class="logo" href="index.html">${bolt}Pikachu</a>`;
const links = `<a href="overview.html">Docs</a><a href="cli.html">CLI</a><a href="sdk.html">SDK</a>`;
const groups = [...new Set(pages.map(p=>p[0]))];
const nav = id => groups.map((g,i)=>`<section><b>${icon(["book","terminal","box"][i])}${g}</b>${
  pages.filter(p=>p[0]===g).map(([,key,title])=>`<a ${id===key?'aria-current="page"':""} href="${key}.html">${title}</a>`).join("")
}</section>`).join("");
function layout(title, description, body, id) {
  return `<!doctype html><html lang="en"><head><meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>${title} · Pikachu</title><meta name="description" content="${esc(description)}">
  <link rel="icon" href="bolt.svg"><link rel="stylesheet" href="style.css">
  <script>try{document.documentElement.dataset.theme=localStorage.theme||"light"}catch{}</script>
  <script defer src="ui.js"></script></head><body>
  <header><div class="bar wrap">${logo}<nav>${links}</nav>
  <button id="search" aria-label="Search docs">${icon("search")}<span>Search docs</span><kbd>⌘ K</kbd></button>
  <button id="theme" aria-label="Switch theme">${icon("moon")}${icon("sun")}</button>
  <button id="menu" aria-label="Navigation" aria-expanded="false">${icon("menu")}</button></div>
  <nav class="drawer" hidden>${nav(id)}</nav></header>
  ${body}
  <footer><div class="wrap">${logo}<nav>${links}</nav></div></footer>
  <dialog aria-label="Search documentation"><form method="dialog">${icon("search")}<input placeholder="Search documentation…" aria-label="Search documentation" autofocus><button>Esc</button></form><div id="results"></div></dialog>
  <script type="application/json" id="index">${JSON.stringify(pages).replaceAll("<","\\u003c")}</script>
  </body></html>`;
}
const home = `<main class="wrap home">
  <section class="hero"><div class="pitch">
  <div class="eyebrow"><i></i> C++20 &nbsp;/&nbsp; CLI + SDK</div>
  <h1>Pikachu<span>.</span></h1>
  <p>A fast, minimal coding agent for your terminal and your apps.</p>
  <div class="actions"><a class="primary" href="installation.html">Get started ${icon("arrow")}</a>
  <a href="overview.html">${icon("book")}Read the docs</a></div></div>
  <div class="demo"><div class="chrome"><i></i>pikachu</div>
  <img src="mountains.svg" width="224" height="84" alt="Pixel art of a hiker overlooking sunlit mountains">
  <div class="screen"><div><em>$</em> pikachu <span>"Run the tests"</span></div>
  <div class="dim">↳ &nbsp;npm test</div><div><em>✓</em> 24 tests passed in 1.2s</div><em>›</em> <i></i></div></div></section>
  <section class="explore"><h2>Explore Pikachu</h2><div class="cards">${[
    ["terminal","cli","Command line","Start a conversation, review edits and run commands in your project."],
    ["code","sdk","TypeScript SDK","Embed the agent, stream events and handle permissions in Node.js."],
    ["box","tools","Custom tools","Connect your own services and data through MCP servers."]
  ].map(([glyph,key,title,desc])=>`<a href="${key}.html"><div>${icon(glyph)}${icon("arrow")}</div><h3>${title}</h3><p>${desc}</p></a>`).join("")}</div></section>
  </main>`;
write("index.html",layout("Coding agent","A fast, minimal coding agent for the terminal and Node.js.",home));
pages.forEach(([group,id,title,lead,...sections],i)=>{
  const toc = sections.map(([name])=>`<a href="#${slug(name)}">${name}</a>`).join("");
  const body = `<main class="docs wrap"><nav class="side">${nav(id)}</nav>
  <article><div class="crumb">${group} <span>/</span> ${title}</div><h1>${title}</h1><p class="lead">${lead}</p>
  ${i===0?'<img class="banner" src="mountains.svg" alt="Sunlit mountains">':""}
  ${sections.map(([name,...blocks])=>`<h2 id="${slug(name)}">${name}</h2>${blocks.map(content).join("")}`).join("")}
  <nav class="pager">${[i-1,i+1].map(j=>pages[j]?`<a href="${pages[j][1]}.html"><small>${j<i?"← Previous":"Next →"}</small>${pages[j][2]}</a>`:"<span></span>").join("")}</nav></article>
  <nav class="toc"><b>On this page</b>${toc}</nav></main>`;
  write(id+".html",layout(title,lead,body,id));
});
