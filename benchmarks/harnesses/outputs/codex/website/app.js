const main = document.querySelector('main')
const dialog = document.querySelector('dialog')
const input = dialog.querySelector('input')
const ids = Object.keys(pages)
const link = id => `<a href="#${id}">${pages[id][1]}</a>`
const icon = '<svg viewBox="0 0 24 24"><rect x="8" y="8" width="12" height="13" rx="2"/><path d="M15 5V4q0-1-2-1H5Q3 3 3 5v10h2"/></svg>'
function code(source) {
  const escaped = source.replaceAll('&','&amp;').replaceAll('<','&lt;')
  const html = escaped.replace(/('[^']*'|"[^"]*"|\b(?:import|from|const|await|for|if|try|finally|return|async|switch|case|break|export)\b|\bpikachu\b)/g,
    s => `<span class="${/^['"]/.test(s)?'string':'keyword'}">${s}</span>`)
  return `<div class="code"><button aria-label="Copy code">${icon}</button><pre><code>${html}</code></pre></div>`
}

const demos = {
  Terminal: cli,
  TypeScript: sample.replace('import {','import { type Agent,').replace('agent =','agent: Agent ='),
  JavaScript: sample
}
function demo(name) {
  document.querySelector('.demo').innerHTML =
    `<div class="tabs">${Object.keys(demos).map(k=>`<button aria-pressed="${k===name}">${k}</button>`).join('')}</div>${code(demos[name])}`
}

function home() {
  main.innerHTML = `<div class="hero">
    <canvas aria-hidden="true"></canvas>
    <div class="wrap"><div class="headline">
      <h1><img src="wordmark.svg" alt="Pikachu"></h1>
      <p>A minimal coding agent built in C++.<br>Run it in your terminal or embed it in your app with TypeScript and JavaScript.</p>
      <div class="actions"><a href="#setup">Get started <span>→</span></a><a href="#library"><b>&lt;/&gt;</b> Explore library</a></div>
    </div></div>
    </div>
    <div class="wrap start">
      <div class="intro"><h2>Quick start</h2><p>After <a href="#setup">installation</a>, run your first prompt with ChatGPT.</p></div>
      <div class="demo"></div>
    </div>
    <div class="wrap more">
    ${[['cli','Terminal','Run a single prompt, resume a conversation or review file changes.'],['sessions','Streaming','Follow text, tool calls and results as the agent works.'],['tools','Custom tools','Connect your own functions through a local or remote MCP server.']].map(([id,t,p])=>`<a href="#${id}"><strong>${t} ↗</strong><p>${p}</p></a>`).join('')}
    </div>`
  landscape(main.querySelector('canvas'))
  demo('Terminal')
}

function docs(id) {
  const [group,title,lead,...sections] = pages[id]
  let last = ''
  const list = ids.map(k=>{
    const [category,label] = pages[k]
    const heading = last===category?'':`<h4>${category}</h4>`
    last = category
    return heading+`<a href="#${k}" ${id===k?'aria-current="page"':''}>${label}</a>`
  }).join('')
  const neighbors = [-1,1].map(n=>{
    const k = ids[ids.indexOf(id)+n]
    return k?`<a href="#${k}">${n<0?'← ':''}${pages[k][1]}${n>0?' →':''}</a>`:'<span></span>'
  }).join('')
  main.innerHTML = `<div class="docs">
    <aside>${list}</aside>
    <article><div class="crumb">${group}　/　${title}</div>
    <h1>${title}</h1><p class="lead">${lead}</p>
    ${sections.map(([name,text,src],i)=>`<h2 id="part${i}">${name}</h2>
      <p>${text.replace(/\[(\w+)\]/g,(_,k)=>link(k))}</p>${src?code(src):''}`).join('')}
    <footer>${neighbors}</footer></article>
    <aside><h4>On this page</h4>${sections.map(([s],i)=>`<a href="#${id}/part${i}">${s}</a>`).join('')}</aside></div>`
}

function render() {
  const [id,part] = location.hash.slice(1).split('/')
  document.body.classList.remove('open')
  dialog.close()
  const isDoc = ids.includes(id)
  document.body.classList.toggle('reading',isDoc)
  document.title = isDoc ? pages[id][1]+' · Pikachu Docs' : 'Pikachu — Coding agent'
  if(isDoc) docs(id)
  else home()
  const section = part && document.getElementById(part)
  if(section) section.scrollIntoView()
  else window.scrollTo(0,0)
}
function results() {
  const matches = ids.filter(id=>pages[id].flat().join(' ').toLowerCase().includes(input.value.toLowerCase().trim()))
  dialog.querySelector('section').innerHTML = matches.map(id=>`<a href="#${id}">${pages[id][1]} <small>${pages[id][0]}</small></a>`).join('') || '<p>No matching pages</p>'
}
function searchDocs() {
  input.value=''
  results()
  dialog.showModal()
  input.focus()
}
document.querySelector('#search').onclick=searchDocs
input.oninput=results
input.onkeydown=e=>{ if(e.key==='Enter') dialog.querySelector('a')?.click() }
dialog.onclick=e=>{ if(e.target===dialog || e.target.closest('a')) dialog.close() }
document.onkeydown=e=>{
  if((e.metaKey || e.ctrlKey) && e.key.toLowerCase()==='k'){ e.preventDefault(); searchDocs() }
  if(e.key==='Escape') document.body.classList.remove('open')
}
document.querySelector('#menu').onclick=()=>document.body.classList.toggle('open')
document.addEventListener('click',async e=>{
  const btn=e.target.closest('button')
  if(e.target.closest('a')) document.body.classList.remove('open')
  if(btn?.closest('.tabs')) demo(btn.textContent)
  if(btn?.closest('.code')){
    const pre=btn.nextElementSibling
    try {
      await navigator.clipboard.writeText(pre.textContent)
      btn.textContent='Copied'
    } catch {
      window.getSelection().selectAllChildren(pre)
      btn.textContent='Selected'
    }
    setTimeout(()=>btn.innerHTML=icon,1600)
  }
})
window.onresize=()=>{
  const canvas=main.querySelector('canvas')
  if(canvas) landscape(canvas)
}
window.onhashchange=render
render()
