const $ = (selector) => document.querySelector(selector);
const pages = Object.keys(guides);
const icon = (path) => `<svg viewBox="0 0 24 24" aria-hidden="true"><path d="${path}"/></svg>`;
const arrow = icon('M4 12h16m-6-6 6 6-6 6');
const terminal = icon('m4 5 7 7-7 7m9-1h8');
const brackets = icon('m7 6-6 6 6 6m10-12 6 6-6 6M14 3l-4 18');
const book = icon('M12 6q-5-3-10-1v14q5-2 10 1 5-3 10-1V5q-5-2-10 1v14');
const copy = `<button class="copy" aria-label="Copy code">${icon('M9 9h12v12H9zM15 6V3H3v12h3')}</button>`;
const escapeHTML = (s) =>
  s.replaceAll('&', '&amp;').replaceAll('<', '&lt;').replaceAll('>', '&gt;');
const inline = (s) =>
  escapeHTML(s)
    .replace(/`([^`]+)`/g, '<code>$1</code>')
    .replace(/\[([^\]]+)\]\((#[a-z]+)\)/g, '<a href="$2">$1</a>');
function highlight(code) {
  return escapeHTML(code).replace(
    /('[^']*'|"[^"\n]*")|\b(const|await|import|from|for|if|finally|try|return|async|export|case|break)\b|^(pikachu|npm|cmake)\b|^# .+$/gm,
    (match, str, keyword, cmd) =>
      `<span class="${str ? 'string' : keyword ? 'keyword' : cmd ? 'cmd' : 'comment'}">${match}</span>`,
  );
}
function block(code, title) {
  return `<div class="panel"><div class="panelbar">${title}${copy}</div><pre><code>${highlight(code)}</code></pre></div>`;
}
const samples = [
  `# Start an interactive session\npikachu -p openai\n\n# Or send a single prompt\npikachu -p openai "Explain the structure of this project"`,
  firstTurn,
];
function home() {
  return `<section class="hero"><div class="wrap">
    <h1>Pikachu</h1>
    <p>A fast, minimal coding agent built in C++.<br>Run it in your terminal or embed it in your app.</p>
    <div class="actions"><a class="primary" href="#install">Get started ${arrow}</a><a href="#overview">${book} Read the docs</a></div>
  </div></section>
  <section class="wrap start"><div class="row"><h2>Quick start</h2><a href="#install">Installation ${arrow}</a></div>
  ${block(samples[0], `<button data-tab="0" aria-pressed="true">${terminal} CLI</button><button data-tab="1" aria-pressed="false">${brackets} TypeScript</button>`)}
  <div class="cards">${[
    [
      'cli',
      terminal,
      'Command line',
      'Work in your terminal with prompts, project instructions and saved sessions.',
    ],
    [
      'library',
      brackets,
      'Node.js library',
      'Stream a conversation and handle tool requests from JavaScript or TypeScript.',
    ],
    [
      'tools',
      book,
      'Application tools',
      'Connect the agent to your own functions and external MCP servers.',
    ],
  ]
    .map(
      ([id, symbol, title, info]) =>
        `<a href="#${id}">${symbol}<h3>${title} ${arrow}</h3><p>${info}</p></a>`,
    )
    .join('')}</div></section>`;
}
function navigation(current) {
  return pages
    .map((id, i) => {
      const [group, name] = guides[id];
      return `${group !== guides[pages[i - 1]]?.[0] ? `<h4>${group}</h4>` : ''}<a ${id === current ? 'aria-current="page"' : ''} href="#${id}">${name}</a>`;
    })
    .join('');
}
function docs(id) {
  const [group, name, ...sections] = guides[id];
  const toc = [];
  const body = sections
    .map((part) => {
      if (typeof part !== 'string') {
        const [[lang, code]] = Object.entries(part);
        return block(code, { sh: 'Terminal', js: 'JavaScript', json: 'JSON' }[lang]);
      }
      if (!part.startsWith('## ')) return `<p>${inline(part)}</p>`;
      const heading = part.slice(3);
      const anchor = heading
        .toLowerCase()
        .replace(/[^a-z]+/g, '-')
        .replace(/-$/, '');
      toc.push(`<a href="#${id}/${anchor}">${heading}</a>`);
      return `<h2 id="${anchor}">${heading}</h2>`;
    })
    .join('');
  const adjacent = (offset) => {
    const page = pages[pages.indexOf(id) + offset];
    return page
      ? `<a href="#${page}"><small>${offset === 1 ? 'Next' : 'Previous'}</small>${guides[page][1]}</a>`
      : '<span></span>';
  };
  return `<div class="wrap docs"><aside>${navigation(id)}</aside><article><div class="crumb"><a href="#overview">Docs</a> / ${group}</div><h1>${name}</h1>${body}<div class="row pager">${adjacent(-1)}${adjacent(1)}</div></article><aside class="toc"><h4>On this page</h4>${toc.join('')}</aside></div>`;
}
const dialog = $('dialog');
function closeMenu() {
  $('#drawer').hidden = true;
  $('.menu').setAttribute('aria-expanded', 'false');
}
function render() {
  const [id, anchor] = location.hash.slice(1).split('/');
  const guide = pages.includes(id);
  closeMenu();
  dialog.close();
  $('#drawer').innerHTML = navigation(id);
  $('main').innerHTML = guide ? docs(id) : home();
  document.title = guide ? `${guides[id][1]} · Pikachu` : 'Pikachu — A native coding agent';
  const active = guide
    ? ['overview', 'cli', 'library'][
        ['Getting started', 'Command line', 'Node.js library'].indexOf(guides[id][0])
      ]
    : '';
  document
    .querySelectorAll('nav a')
    .forEach((a) => a.classList.toggle('active', a.hash === '#' + active));
  const section = anchor && document.getElementById(anchor);
  if (section) section.scrollIntoView();
  else window.scrollTo(0, 0);
}
function search() {
  const words = $('input').value.toLowerCase().trim().split(/\s+/);
  $('#results').innerHTML =
    pages
      .filter((id) =>
        words.every((word) => JSON.stringify(guides[id]).toLowerCase().includes(word)),
      )
      .map((id) => `<a href="#${id}">${guides[id][1]}<small>${guides[id][0]}</small></a>`)
      .join('') || '<p>No guides found.</p>';
}
$('.search').onclick = () => {
  closeMenu();
  $('input').value = '';
  search();
  dialog.showModal();
  $('input').focus();
};
$('input').oninput = search;
$('.menu').onclick = () => {
  $('#drawer').hidden = !$('#drawer').hidden;
  $('.menu').setAttribute('aria-expanded', String(!$('#drawer').hidden));
};
if (!navigator.platform.includes('Mac')) $('kbd').textContent = 'Ctrl K';
document.addEventListener('keydown', (e) => {
  if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === 'k') {
    e.preventDefault();
    $('.search').click();
  }
  if (e.key === 'Escape') closeMenu();
  if (e.target === $('input') && ['Enter', 'ArrowDown'].includes(e.key)) {
    e.preventDefault();
    const first = $('#results a');
    if (e.key === 'Enter') first?.click();
    else first?.focus();
  }
});
document.addEventListener('click', async (e) => {
  if (e.target === dialog || e.target.closest('a')) {
    dialog.close();
    closeMenu();
  }
  const tab = e.target.closest('[data-tab]');
  if (tab) {
    document
      .querySelectorAll('[data-tab]')
      .forEach((b) => b.setAttribute('aria-pressed', String(b === tab)));
    const index = Number(tab.dataset.tab);
    $('.start pre code').innerHTML = highlight(samples[index]);
    $('.start .row a').outerHTML = index
      ? `<a href="#library">Library setup ${arrow}</a>`
      : `<a href="#install">Installation ${arrow}</a>`;
  }
  const button = e.target.closest('.copy');
  if (button) {
    const code = button.closest('.panel').querySelector('code');
    button.disabled = true;
    try {
      await navigator.clipboard.writeText(code.textContent);
      button.textContent = 'Copied';
    } catch {
      window.getSelection().selectAllChildren(code);
      button.textContent = 'Selected';
    }
    setTimeout(() => (button.outerHTML = copy), 1500);
  }
});
window.addEventListener('hashchange', render);
render();
