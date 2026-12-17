import '@fontsource-variable/inter'
import '@fontsource/ibm-plex-mono/latin-400.css'
import './style.css'
import { createIcons, ArrowRight, ArrowLeft, ArrowUpRight, Search, Moon, Sun, Menu, X, Copy, Check,
  BookOpen, Terminal, CodeXml, Github, ChevronRight } from 'lucide'
import { marked } from 'marked'
import Prism from 'prismjs'
import 'prismjs/components/prism-bash'
import 'prismjs/components/prism-typescript'
import 'prismjs/components/prism-json'

Prism.manual = true

const files = import.meta.glob('./pages/*.md', { query: '?raw', import: 'default', eager: true })
const groups = {
  'Getting started': ['overview', 'installation', 'providers'],
  'Command line': ['cli', 'conversations', 'approvals', 'integrations'],
  'JS / TS library': ['library', 'sessions', 'events', 'permissions', 'tools', 'api']
}
const pages = Object.entries(groups).flatMap(([group, ids]) => ids.map(id => {
  const body = files[`./pages/${id}.md`]
  return { group, id, body, title: body.split('\n')[0].slice(2) }
}))
const github = 'https://github.com/govijr/gx-cli'
const $ = selector => document.querySelector(selector)
const icon = name => `<i data-lucide="${name}" aria-hidden="true"></i>`
const brand = `<a class="brand" href="/"><img src="/bolt.svg" width="30" height="33" alt="">Pikachu</a>`
const icons = () => createIcons({ icons: { ArrowRight, ArrowLeft, ArrowUpRight, Search, Moon, Sun, Menu, X,
  Copy, Check, BookOpen, Terminal, CodeXml, Github, ChevronRight } })
const path = location.pathname.replace(/\/$/, '')
const current = pages.find(page => `/docs/${page.id}` === path || (path === '/docs' && page.id === 'overview'))
const nav = [['/', 'Home'], ['/docs/overview', 'Docs'], ['/docs/cli', 'CLI'], ['/docs/library', 'Library']]
const active = current ? Object.keys(groups).indexOf(current.group) + 1 : 0
const link = page => `/docs/${page.id}`
const slug = text => text.toLowerCase().replace(/[^\w]+/g, '-').replace(/-$/, '')

$('header').innerHTML = `<div class="wrap bar">${brand}
  <nav>${nav.map(([url, label], i) => `<a href="${url}" ${i === active ? 'aria-current="page"' : ''}>${label}</a>`).join('')}</nav>
  <div class="actions">
    <button class="search" aria-label="Search documentation">${icon('search')}<span>Search docs...</span><kbd>⌘ K</kbd></button>
    <a class="github" href="${github}" aria-label="GitHub">${icon('github')}</a>
    <button class="theme" aria-label="Toggle color theme">${icon('moon')}${icon('sun')}</button>
    <button class="menu" aria-label="Toggle navigation" aria-expanded="false">${icon('menu')}${icon('x')}</button>
  </div></div>`
$('footer').innerHTML = `<div class="wrap">${brand}<span>v0.1.0</span><a href="/docs/overview">Documentation</a>
  <a href="${github}">GitHub ${icon('arrow-up-right')}</a></div>`

function code(text, lang) {
  const html = Prism.highlight(text, Prism.languages[lang] || Prism.languages.plain, lang)
  return `<div class="snippet"><pre><code class="language-${lang}">${html}</code></pre>
    <button class="copy" aria-label="Copy code">${icon('copy')}</button></div>`
}

function home() {
  return `<section class="hero">
    <div class="wrap">
      <div class="intro">
        <h1>Pikachu<span>.</span></h1>
        <p>A fast, minimal coding agent. Run it in your terminal or embed it in your apps with TypeScript and JavaScript.</p>
        <div class="buttons"><a class="button primary" href="/docs/installation">Get started ${icon('arrow-right')}</a>
        <a class="button" href="/docs/overview">${icon('book-open')} Read docs</a></div>
      </div>
      <div class="illustration"><img src="/desk.svg" width="528" height="348" alt="Pixel art of Pikachu coding on a laptop beside a coffee mug and a plant"></div>
    </div>
  </section>
  <section class="wrap cards">
    <article>
      <a class="card-title" href="/docs/cli"><span>${icon('terminal')}</span><h2>Command line</h2>${icon('arrow-right')}</a>
      <p>Start an interactive session or give Pikachu a task directly from your terminal.</p>
      ${code('pikachu "Explain this codebase"', 'bash')}
    </article>
    <article>
      <a class="card-title" href="/docs/library"><span>${icon('code-xml')}</span><h2>JS / TS library</h2>${icon('arrow-right')}</a>
      <p>Build with the same agent in Node.js. Stream replies, handle permissions, and add your own tools.</p>
      ${code("import { createPikachuAgent } from 'libpikachu'", 'js')}
    </article>
  </section>`
}

function docs(page) {
  const headings = []
  const renderer = Object.assign(new marked.Renderer(), {
    code({ text, lang }) { return code(text, lang) },
    heading({ text, depth }) {
      if (depth === 2) headings.push(text)
      return `<h${depth} id="${slug(text)}">${text}</h${depth}>`
    }
  })
  const html = marked.parse(page.body, { renderer })
  const index = pages.indexOf(page)
  return `<div class="wrap docs"><aside>
    ${Object.keys(groups).map(group => `<h3>${group}</h3>${pages.filter(p => p.group === group).map(p =>
      `<a href="${link(p)}" ${p === page ? 'aria-current="page"' : ''}>${p.title}</a>`).join('')}`).join('')}
    </aside>
    <article><div class="crumb"><a href="/docs/overview">Docs</a>${icon('chevron-right')}${page.group}</div>
      ${html}
      <div class="pager">
        ${index ? `<a href="${link(pages[index-1])}">${icon('arrow-left')}${pages[index-1].title}</a>` : ''}
        ${index < pages.length - 1 ? `<a class="next" href="${link(pages[index+1])}">${pages[index+1].title}${icon('arrow-right')}</a>` : ''}
      </div>
    </article>
    <div class="toc"><h3>On this page</h3>${headings.map(text => `<a href="#${slug(text)}">${text}</a>`).join('')}</div>
  </div>`
}

if (current) document.title = `${current.title} – Pikachu Docs`
$('main').innerHTML = current ? docs(current) : !path ? home()
  : '<div class="wrap missing"><h1>Page not found</h1><a href="/">Back to Pikachu</a></div>'
icons()
if (location.hash) document.getElementById(location.hash.slice(1))?.scrollIntoView()

$('.theme').onclick = () => {
  const root = document.documentElement
  root.dataset.theme = root.dataset.theme === 'dark' ? 'light' : 'dark'
  localStorage.setItem('theme', root.dataset.theme)
}
$('.menu').onclick = () => {
  const open = document.body.classList.toggle('open')
  $('.menu').setAttribute('aria-expanded', open)
}
for (const button of document.querySelectorAll('.copy')) {
  button.onclick = async () => {
    const text = button.previousElementSibling.textContent
    try {
      await navigator.clipboard.writeText(text)
      button.innerHTML = icon('check')
      button.ariaLabel = 'Copied'
      icons()
      setTimeout(() => {
        button.innerHTML = icon('copy')
        button.ariaLabel = 'Copy code'
        icons()
      }, 1600)
    } catch {
      window.getSelection().selectAllChildren(button.previousElementSibling)
    }
  }
}

const dialog = $('dialog')
const input = $('dialog input')
const results = $('dialog section')
function search() {
  const term = input.value.trim().toLowerCase()
  const matches = pages.filter(p => `${p.group} ${p.body}`.toLowerCase().includes(term))
  matches.sort((a,b) => Number(b.title.toLowerCase().includes(term)) - Number(a.title.toLowerCase().includes(term)))
  results.innerHTML = matches.map(p => `<a href="${link(p)}">${p.title}<small>${p.group}</small></a>`).join('') || '<p>No matching pages</p>'
  results.scrollTop = 0
  results.firstElementChild?.classList.add('selected')
}
$('.search').onclick = () => {
  input.value = ''
  search()
  dialog.showModal()
  input.focus()
}
input.oninput = search
dialog.onclick = e => { if (e.target === dialog) dialog.close() }
document.addEventListener('keydown', e => {
  if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === 'k') {
    e.preventDefault()
    $('.search').click()
  }
  if (e.key === 'Escape' && !dialog.open && document.body.classList.contains('open')) $('.menu').click()
  if (e.target !== input) return
  const selected = $('dialog a.selected')
  if (e.key === 'Enter') selected?.click()
  if (e.key !== 'ArrowUp' && e.key !== 'ArrowDown') return
  e.preventDefault()
  const next = e.key === 'ArrowUp' ? selected?.previousElementSibling : selected?.nextElementSibling
  if (!next) return
  selected.classList.remove('selected')
  next.classList.add('selected')
  next.scrollIntoView({ block: 'nearest' })
})
