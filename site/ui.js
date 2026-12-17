const $ = selector => document.querySelector(selector);
const root = document.documentElement;
$("#theme").onclick = () => {
  root.dataset.theme = root.dataset.theme === "dark" ? "light" : "dark";
  try { localStorage.theme = root.dataset.theme; } catch {}
};
function toggleMenu(open) {
  $(".drawer").hidden = !open;
  $("#menu").setAttribute("aria-expanded", String(open));
}
$("#menu").onclick = () => toggleMenu($(".drawer").hidden);
document.addEventListener("click", event => {
  if (!event.target.closest("header")) toggleMenu(false);
});
matchMedia("(max-width: 820px)").onchange = () => toggleMenu(false);

const dialog = $("dialog");
const input = $("dialog input");
const results = $("#results");
const pages = JSON.parse($("#index").textContent);
function search() {
  results.replaceChildren();
  const query = input.value.trim().toLowerCase();
  for (const [group,id,title,lead,...sections] of pages) {
    const found = sections.find(section => section.flat().join(" ").toLowerCase().includes(query));
    const main = [group,title,lead].join(" ").toLowerCase().includes(query);
    if (!main && !found) continue;
    const link = document.createElement("a");
    const sub = document.createElement("small");
    link.href = id+".html"+(main ? "" : "#"+found[0].toLowerCase().replace(/[^a-z0-9]+/g,"-"));
    link.textContent = title;
    sub.textContent = main ? group : found[0];
    link.append(sub);
    link.onclick = () => dialog.close();
    results.append(link);
  }
  if (!results.children.length) results.textContent = "No matching pages.";
}
input.oninput = search;
$("#search").onclick = () => {
  toggleMenu(false);
  input.value = "";
  search();
  dialog.showModal();
  input.focus();
};
if (!/Mac|iPhone|iPad/.test(navigator.platform)) $("kbd").textContent = "Ctrl K";
dialog.onclick = e => { if (e.target === dialog) dialog.close(); };
document.onkeydown = e => {
  if (e.key === "Escape") toggleMenu(false);
  if ((e.metaKey || e.ctrlKey) && e.key.toLowerCase() === "k") {
    e.preventDefault();
    $("#search").click();
  }
  if (!dialog.open) return;
  if (e.key === "Enter" && e.target === input) {
    e.preventDefault();
    results.firstElementChild?.click();
  }
  if (e.key === "ArrowDown" || e.key === "ArrowUp") {
    e.preventDefault();
    const links = [input,...results.children];
    links[(links.indexOf(e.target)+links.length+(e.key==="ArrowDown"?1:-1))%links.length].focus();
  }
};
for (const button of document.querySelectorAll(".copyBtn")) {
  button.onclick = async () => {
    const code = button.closest(".listing").querySelector("code");
    try {
      await navigator.clipboard.writeText(code.textContent);
      button.classList.add("copied");
      setTimeout(() => button.classList.remove("copied"),1500);
    } catch {
      const range = document.createRange();
      range.selectNodeContents(code);
      getSelection().removeAllRanges();
      getSelection().addRange(range);
    }
  };
}
const anchors = [...document.querySelectorAll(".toc a")];
function track() {
  const current = anchors.filter(a => $(a.hash).getBoundingClientRect().top < 140).at(-1) ?? anchors[0];
  for (const a of anchors) a.classList.toggle("active",a===current);
}
if (anchors.length) {
  track();
  addEventListener("scroll", track, { passive: true });
}
