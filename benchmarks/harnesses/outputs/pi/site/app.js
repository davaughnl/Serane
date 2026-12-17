import { pages } from "./docs.js";
import { valley } from "./valley.js";

const $ = selector => document.querySelector(selector);
const paths = {
  search: '<circle cx="10" cy="10" r="6.8"/><path d="m15 15 6 6"/>',
  terminal: '<path d="m4 6 6 6-6 6m9 0h7"/>',
  code: '<path d="m7 7-5 5 5 5m10-10 5 5-5 5m-3-14-4 18"/>',
  arrow: '<path d="M4 12h16m-7-7 7 7-7 7"/>',
  copy: '<rect x="8" y="8" width="12" height="13" rx="2"/><path d="M15 5V3H3v12h2"/>',
  check: '<path d="m4 12 5 5L20 6"/>',
  menu: '<path d="M3 6h18M3 12h18M3 18h18"/>',
  book: '<path d="M12 6Q7 3 2 5v14q5-2 10 1 5-3 10-1V5q-5-2-10 1v14"/>'
};
const icon = name => `<svg aria-hidden="true" viewBox="0 0 24 24">${paths[name]}</svg>`;
const brand = '<a class="brand" href="#"><img alt="" src="bolt.svg">Pikachu</a>';
const escape = value => value.replaceAll("&","&amp;").replaceAll("<","&lt;").replaceAll(">","&gt;");
const copy = '<button class="copy" aria-label="Copy code" title="Copy code">'+icon("copy")+'</button>';
const arrow = icon("arrow");
const dialog = $("dialog");
const groups = [...new Set(pages.map(p => p.group))];

function navigation(current) {
  return groups.map(group => `<h4>${group}</h4>` + pages.filter(p => p.group === group)
    .map(p => `<a href="#${p.id}" ${p===current?'aria-current="page"':""}>${p.title}</a>`).join("")).join("");
}

function header(current) {
  $("header").innerHTML = `<div class="wrap bar">${brand}
    <nav><a href="#docs">Documentation</a><a href="#cli">CLI</a><a href="#library">Library</a></nav>
    <button class="search" aria-label="Search documentation">${icon("search")}<span>Search docs</span><kbd>⌘ K</kbd></button>
    <a class="get" href="#install">Get started ${arrow}</a>
    <button class="menu" aria-expanded="false" aria-label="Menu">${icon("menu")}</button>
    <aside hidden>${navigation(current)}</aside></div>`;
  $(".search").onclick = openSearch;
  $(".menu").onclick = () => {
    $("aside").hidden = !$("aside").hidden;
    $(".menu").setAttribute("aria-expanded", String(!$("aside").hidden));
  };
}

function highlight(source) {
  return escape(source).replace(/"[^"\n]*"|\b(import|from|const|await|for|of|if|try|finally|return|async|throw|new|case|break|switch)\b|\b\w+(?=\()/g,
    (token, keyword) => `<span class="${keyword ? "keyword" : token[0]==='"' ? "string" : "fn"}">${token}</span>`);
}

function home() {
  document.title = "Pikachu — Coding agent for the terminal and Node.js";
  $("main").innerHTML = `<section class="hero">
    <canvas aria-hidden="true"></canvas>
    <div class="wrap intro">
      <div class="pitch">
        <div class="eyebrow"><i></i> Native C++20 engine</div>
        <h1>One coding agent.<br><span>Two interfaces.</span></h1>
        <p>Pikachu runs in your terminal and embeds in your apps with a typed JavaScript library.</p>
        <div class="actions">
          <a class="primary" href="#install">Get started ${arrow}</a>
          <a href="#docs">${icon("book")} Read docs</a>
        </div>
      </div>
      <div class="terminal">
        <div class="tabs"><div class="dots"><i></i><i></i><i></i></div>
          <button data-tab="cli">${icon("terminal")} CLI</button>
          <button data-tab="ts">${icon("code")} TypeScript</button>${copy}
        </div>
        <pre></pre>
      </div>
    </div>
  </section>
  <section class="wrap cards">
    ${[
      ["cli","terminal","Command line","Work in your project, review edits and run tests without leaving the terminal.","Explore the CLI"],
      ["library","code","JavaScript library","Create sessions, stream responses and connect your own tools in Node.js.","Explore the library"]
    ].map(([id,symbol,title,body,label]) => `<a href="#${id}"><div class="tile">${icon(symbol)}</div><div><h2>${title}</h2><p>${body}</p><b>${label} ${arrow}</b></div></a>`).join("")}
  </section>
  <footer class="wrap">${brand}<a href="#docs">Documentation ${arrow}</a></footer>`;
  const command = 'pikachu "Add a dark mode toggle"';
  const example = `import { createAgent } from "libpikachu";

const agent = await createAgent();
try {
  const session = await agent.session();
  const result = await session.prompt(
    "Add a dark mode toggle"
  );
  console.log(result.text);
} finally {
  await agent.close();
}`;
  function select(tab) {
    for (const button of document.querySelectorAll("[data-tab]")) {
      button.setAttribute("aria-pressed", button.dataset.tab===tab);
      button.onclick = () => select(button.dataset.tab);
    }
    $(".terminal .copy").dataset.source = tab==="cli" ? command : example;
    $(".terminal pre").innerHTML = tab==="cli" ?
      `<b>$</b> pikachu <span class="string">"Add a dark mode toggle"</span>

I'll add a theme switch to the header.

<span class="tick">✓</span> <strong>Read</strong>   src/Header.tsx
<span class="tick">✓</span> <strong>Edit</strong>   src/Header.tsx
<span class="tick">✓</span> <strong>Edit</strong>   src/theme.css
<span class="tick">✓</span> <strong>Run</strong>    npm test  <small>· 12 passed</small>

<b>✦</b> Done. Theme preference saved locally.

<b>›</b> <i class="caret"></i>` : highlight(example);
  }
  select("cli");
  valley($("canvas"));
}

function docs(current) {
  document.title = current.title + " · Pikachu Docs";
  const index = pages.indexOf(current);
  $("main").innerHTML = `<div class="wrap layout">
    <nav class="side">${navigation(current)}</nav>
    <article>
      <div class="crumb"><a href="#docs">Docs</a> / ${current.group}</div>
      <h1>${current.title}</h1>
      <p class="lead">${current.intro}</p>
      ${current.sections.map(({heading,body,code,language},i)=>`
        <section id="part-${i}"><h2>${heading}</h2><p>${body}</p>
        ${code?`<div class="snippet"><div>${language}${copy}</div><pre>${highlight(code)}</pre></div>`:""}
        </section>`).join("")}
      <div class="pager">${[pages[index-1],pages[index+1]].map((p,i)=>p ?
        `<a href="#${p.id}"><small>${i?"Next":"Previous"}</small>${p.title} ${arrow}</a>`:"<div></div>").join("")}</div>
    </article>
    <nav class="toc"><h4>On this page</h4>${current.sections.map((s,i)=>`<a href="#${current.id}/${i}">${s.heading}</a>`).join("")}</nav>
  </div>`;
}

function results() {
  const term = $("input").value.trim().toLowerCase();
  $("#results").innerHTML = pages.flatMap(p => {
    const i = p.sections.findIndex(s => [s.heading,s.body,s.code].join(" ").toLowerCase().includes(term));
    const match = (p.title+" "+p.group+" "+p.intro).toLowerCase().includes(term);
    if (!match && i<0) return [];
    return [`<a href="#${p.id}${match?"":"/"+i}"><small>${p.group}</small>${p.title}${match?"":" › "+p.sections[i].heading}</a>`];
  }).join("") || "<p>No matching pages.</p>";
}

function openSearch() {
  $(".menu").setAttribute("aria-expanded","false");
  $("aside").hidden = true;
  $("input").value = "";
  results();
  dialog.showModal();
  $("input").focus();
}

$("input").oninput = results;
$("dialog button").onclick = () => dialog.close();
dialog.onclick = e => { if (e.target === dialog) dialog.close(); };
document.addEventListener("keydown", e => {
  if ((e.metaKey||e.ctrlKey) && e.key.toLowerCase()==="k") {
    e.preventDefault();
    openSearch();
  }
  if (e.key==="Escape") {
    $("aside").hidden = true;
    $(".menu").setAttribute("aria-expanded","false");
  }
  if (!dialog.open) return;
  if (e.key==="Enter" && e.target===$("input")) {
    e.preventDefault();
    $("#results a")?.click();
  }
  if (e.key==="ArrowDown"||e.key==="ArrowUp") {
    e.preventDefault();
    const links = [$("input"), ...document.querySelectorAll("#results a")];
    links.at((links.indexOf(e.target)+(e.key==="ArrowDown"?1:-1)) % links.length)?.focus();
  }
});

document.addEventListener("click", async e => {
  const link = e.target.closest("a");
  if (link) {
    dialog.close();
    $("aside").hidden = true;
    if (link.hash === location.hash) render();
  }
  const button = e.target.closest(".copy");
  if (!button) return;
  try {
    await navigator.clipboard.writeText(button.dataset.source || button.parentElement.nextElementSibling.textContent);
    button.innerHTML = icon("check");
    button.setAttribute("aria-label", "Copied");
  } catch {
    button.textContent = "Copy failed";
  }
  setTimeout(() => {
    button.innerHTML = icon("copy");
    button.setAttribute("aria-label","Copy code");
  },1500);
});

function render() {
  const [id, part] = location.hash.slice(1).split("/");
  const page = pages.find(p=>p.id===id);
  header(page);
  if (page) docs(page); else home();
  scrollTo(0,0);
  if (part && /^\d+$/.test(part)) $("#part-"+part)?.scrollIntoView();
}
window.onhashchange = render;
window.onresize = () => { if ($("canvas")) valley($("canvas")); };
render();
