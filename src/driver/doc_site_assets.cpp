#include "doc_site_assets.h"

namespace lang::driver {

const std::string_view docSiteStyle = R"GTIDOC(:root{
  color-scheme:light;
  --bg:#fff;--panel:#f6f7f9;--code:#f3f4f7;--line:#dcdfe5;--text:#1c2026;--muted:#5b6370;
  --link:#1a5fb4;--type:#0b6e63;--func:#8a4b08;--const:#7a3b9c;--hit:#fff3c4;--accent:#1a5fb4;
  --kw:#8b2fa8;--str:#2f6f2a;--com:#667080;--num:#a04a00;
  --mono:ui-monospace,SFMono-Regular,Menlo,Consolas,"Liberation Mono",monospace;
  --side:17rem;
}
:root[data-theme=dark]{
  color-scheme:dark;
  --bg:#16181d;--panel:#1c1f26;--code:#21252d;--line:#343a45;--text:#e3e6eb;--muted:#a0a8b5;
  --link:#7db4ff;--type:#5fd0bf;--func:#f0b673;--const:#d3a4ee;--hit:#4a3f14;--accent:#7db4ff;
  --kw:#d59cf0;--str:#9bd08f;--com:#929cab;--num:#f0a875;
}
@media (prefers-color-scheme:dark){:root:not([data-theme]){
  color-scheme:dark;
  --bg:#16181d;--panel:#1c1f26;--code:#21252d;--line:#343a45;--text:#e3e6eb;--muted:#a0a8b5;
  --link:#7db4ff;--type:#5fd0bf;--func:#f0b673;--const:#d3a4ee;--hit:#4a3f14;--accent:#7db4ff;
  --kw:#d59cf0;--str:#9bd08f;--com:#929cab;--num:#f0a875;
}}
*{box-sizing:border-box}
html{scroll-padding-top:4.5rem}
body{margin:0;background:var(--bg);color:var(--text);font:1rem/1.55 system-ui,-apple-system,"Segoe UI",sans-serif}
a{color:var(--link);text-decoration:none}
a:hover{text-decoration:underline}
.type a,dt.type a{color:var(--type)}.func a{color:var(--func)}.const a{color:var(--const)}
:focus-visible{outline:2px solid var(--accent);outline-offset:2px;border-radius:3px}
code,pre{font-family:var(--mono);font-size:.875em}
:not(pre)>code{background:var(--code);padding:.1em .3em;border-radius:4px;overflow-wrap:anywhere}
pre{background:var(--code);border-radius:6px;padding:.8rem 1rem;overflow-x:auto;line-height:1.5;margin:.75rem 0}
.skip{position:absolute;left:-99rem;top:0;z-index:9;background:var(--bg);padding:.5rem 1rem}
.skip:focus{left:0}
.contents{display:none}

/* Layout */
.bar{position:sticky;top:0;z-index:3;display:flex;gap:.6rem;align-items:center;height:3.5rem;
  padding:0 1.5rem;background:var(--bg);border-bottom:1px solid var(--line);margin-left:var(--side)}
.side{position:fixed;inset:0 auto 0 0;width:var(--side);overflow-y:auto;overscroll-behavior:contain;
  background:var(--panel);border-right:1px solid var(--line);padding:1rem 0 2rem;font-size:.875rem;line-height:1.5;z-index:4}
main{margin-left:var(--side);padding:1.5rem 1.5rem 5rem;max-width:calc(var(--side) + 64rem)}
#search{display:contents}
.bar input{flex:1;min-width:0;max-width:40rem;font:inherit;color:inherit;background:var(--panel);
  border:1px solid var(--line);border-radius:6px;padding:.4rem .7rem}
.bar button{font:inherit;font-size:.875rem;color:var(--muted);background:none;border:1px solid var(--line);
  border-radius:6px;padding:.35rem .65rem;cursor:pointer;white-space:nowrap}
.bar button:hover{color:var(--text)}
.bar .menu{display:none}
html:not(.js) .needs-js,html:not(.js) .bar{display:none}

/* Sidebar */
.side .pkg{display:block;padding:0 1rem;font-weight:650;font-size:1.05rem;color:var(--text);overflow-wrap:anywhere}
.side .ver{padding:0 1rem;color:var(--muted);margin:0 0 .5rem}
.side h2{border:0;font-size:.78rem;letter-spacing:.02em;color:var(--muted);font-weight:600;margin:1.1rem 0 .2rem;padding:0 1rem;overflow-wrap:anywhere}
.side h2 a{color:inherit}
.side ul{list-style:none;margin:0;padding:0}
.side li a{display:block;padding:.1rem 1rem;color:var(--text);overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.side li a:hover{background:var(--code);text-decoration:none}
.side li a[aria-current]{background:var(--code);font-weight:650;box-shadow:inset 3px 0 var(--accent)}
.side li a.sub{padding-left:1.9rem;color:var(--muted)}
.side li .k{float:right;color:var(--muted);font-size:.78rem;font-weight:400;margin-left:.5rem}

/* Page head */
.crumbs{font-size:.9rem;color:var(--muted);margin:0 0 .25rem}
.crumbs ol{list-style:none;display:flex;flex-wrap:wrap;margin:0;padding:0}
.crumbs li+li::before{content:"::";padding:0 .15rem}
.crumbs li.pk+li::before{content:"/";padding:0 .4rem}
h1{font-size:1.65rem;line-height:1.25;margin:0;font-weight:650;overflow-wrap:anywhere}
h1 .k{color:var(--muted);font-weight:400}
h2{font-size:1.2rem;margin:2.2rem 0 .6rem;padding-bottom:.3rem;border-bottom:1px solid var(--line)}
h3{font-size:1.05rem;margin:1.5rem 0 .4rem}
h4,h5,h6{font-size:1rem;margin:1.2rem 0 .3rem}
.meta{display:flex;flex-wrap:wrap;gap:.25rem 1.1rem;color:var(--muted);font-size:.9rem;margin:.35rem 0 1rem;padding:0;list-style:none}
.copy{font:inherit;border:0;background:none;color:var(--link);cursor:pointer;padding:0}
.undoc{color:var(--muted);font-style:italic}
.anchor{color:var(--muted);opacity:0;margin-left:.4rem;font-weight:400}
:has(>.doc-anchor){position:relative}
.doc-anchor{position:absolute;left:-1rem;color:var(--muted);opacity:0;font-weight:400}
:hover>.anchor,.anchor:focus,:hover>.doc-anchor,.doc-anchor:focus{opacity:1}
@media (hover:none){.anchor{opacity:.7}}

/* Index tables */
dl.items{display:grid;grid-template-columns:minmax(11rem,17rem) minmax(0,1fr);gap:0 1.25rem;margin:0}
dl.items>div{display:contents}
dl.items dt,dl.items dd{margin:0;padding:.28rem 0;overflow-wrap:anywhere}
dl.items dd{color:var(--text)}
dl.items dd.sig{color:var(--muted);font-family:var(--mono);font-size:.82rem;padding-top:.4rem;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}
.n{color:var(--muted);font-weight:400;font-size:.85em}
ul.all{columns:3 14rem;list-style:none;margin:0;padding:0}
ul.all li{overflow-wrap:anywhere;padding:.1rem 0;break-inside:avoid}

/* Members */
.member{margin:0 0 1.1rem;padding-left:.75rem;border-left:2px solid transparent}
.member>.sig{position:relative;margin:0;font:400 .9rem/1.5 var(--mono);background:var(--code);border-radius:6px;padding:.4rem .8rem;white-space:pre-wrap;overflow-wrap:anywhere;padding-right:4.5rem}
.member .src{position:absolute;right:.7rem;top:.4rem;font:.8rem/1.7 system-ui,sans-serif}
.member:not(:has(.doc,.payload)){margin-bottom:.45rem}
.payload{margin:.35rem 0 0 1.6rem}
.payload:target{background:var(--hit)}
.member .doc{padding:.1rem .8rem 0}
.member .doc>:first-child{margin-top:.4rem}
.member .doc>:last-child{margin-bottom:0}
:target{border-left-color:var(--accent)!important}
.member:target>.sig,.row:target{background:var(--hit)}
.decl{white-space:pre-wrap;overflow-wrap:anywhere}
details>summary{cursor:pointer;color:var(--link)}
.tok-keyword,.tok-literal,.tok-macro{color:var(--kw)}
.tok-type{color:var(--type)}
.tok-string{color:var(--str)}
.tok-number{color:var(--num)}
.tok-comment,.tok-doc{color:var(--com)}
.tok-attribute{color:var(--func)}
.tok-bidi{background:#b00020;color:#fff}
.name{font-weight:650}
.badge{font:.78rem/1.4 system-ui,sans-serif;color:var(--muted);border:1px solid var(--line);border-radius:4px;padding:0 .35rem;margin-right:.5rem}
.from{color:var(--muted);font-size:.9rem;margin:.5rem 0 0}
.version{color:var(--muted);font-weight:400}
.note{color:var(--muted)}
table{border-collapse:collapse;display:block;overflow-x:auto}
th,td{border:1px solid var(--line);padding:.3rem .7rem;text-align:left}
blockquote{margin:.75rem 0;padding-left:1rem;border-left:3px solid var(--line);color:var(--muted)}
.hidden-status{position:absolute;clip-path:inset(50%);width:1px;height:1px;overflow:hidden}
.lines{background:var(--code);border-radius:6px;padding:.4rem .8rem;margin:.5rem 0;list-style:none}
.lines li{white-space:pre-wrap;overflow-wrap:anywhere;font-family:var(--mono);font-size:.875rem}

/* Source */
pre.source{padding:.5rem 0;counter-reset:l}
pre.source .row{display:block;padding:0 1rem 0 0;min-height:1.5em}
pre.source .row>a:first-child{display:inline-block;width:4.2em;padding-right:1em;text-align:right;color:var(--muted);user-select:none}

/* Search */
#results ol{list-style:none;margin:1rem 0;padding:0}
#results li a{display:grid;grid-template-columns:6.5rem minmax(0,1.3fr) minmax(0,1fr);gap:1rem;padding:.4rem .5rem;border-bottom:1px solid var(--line);color:var(--text)}
#results li a:hover,#results li a:focus{background:var(--code);text-decoration:none;outline-offset:-2px}
#results .k,#results .d{color:var(--muted);font-size:.9rem}
#results .p{font-family:var(--mono);font-size:.88rem;overflow-wrap:anywhere}
#results .p b{color:var(--link)}
#results button{font:inherit;color:var(--link);background:none;border:1px solid var(--line);border-radius:6px;padding:.4rem .9rem;cursor:pointer}
#results .d{overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
dialog h2{margin-top:0}
dialog{background:var(--bg);color:var(--text);border:1px solid var(--line);border-radius:10px;padding:1.25rem 1.5rem;max-width:30rem}
dialog::backdrop{background:#0008}
dialog dl{display:grid;grid-template-columns:auto 1fr;gap:.4rem 1.2rem}
dialog dd{margin:0}
kbd{font:.85em var(--mono);background:var(--code);border:1px solid var(--line);border-radius:4px;padding:.1em .4em}

@media (max-width:50rem){
  .bar,main{margin-left:0}
  .bar{padding:0 .75rem}
  .bar .help,#theme span{display:none}
  main{padding:1rem 1rem 4rem}
  .js .bar .menu{display:block}
  .js .side{transform:translateX(-100%);visibility:hidden;width:min(20rem,86vw);transition:transform .15s,visibility .15s}
  .js .side.open{transform:none;visibility:visible;transition:transform .15s;box-shadow:0 0 0 100vmax #0007}
  html:not(.js) .contents{display:block;padding:.6rem 1rem;background:var(--panel);border-bottom:1px solid var(--line)}
  html:not(.js) .side{position:static;width:auto;border:0;border-top:1px solid var(--line)}
  .side li a{padding:.4rem 1rem}
  dl.items{display:block}
  dl.items>div{display:block;padding:.45rem 0;border-bottom:1px solid var(--line)}
  dl.items dt,dl.items dd{padding:0}
  #results li a{grid-template-columns:1fr auto;gap:.1rem .75rem}
  #results .p{grid-row:1}
  #results .d{grid-column:1/-1}
}
@media (prefers-reduced-motion:reduce){*{transition:none!important}}
@media print{.side,.bar{display:none}main{margin:0;max-width:none}}
)GTIDOC";

const std::string_view docSiteThemeScript =
    R"GTIDOC(// Runs before first paint so a saved theme never flashes.
(function(){var r=document.documentElement;r.classList.add("js");
try{var t=localStorage.getItem("gti-doc-theme");if(t==="light"||t==="dark")r.dataset.theme=t}catch(e){}})();
)GTIDOC";

const std::string_view docSiteScript = R"GTIDOC("use strict";
(() => {
const root = document.documentElement, base = root.dataset.root || "";
const $ = (s) => document.querySelector(s);
const element = (tag, cls, text) => { const e = document.createElement(tag); if (cls) e.className = cls; e.textContent = text; return e; };
const input = $("#q"), main = $("main"), page = $("#page"), results = $("#results"), status = $("#status");

/* Theme: system -> light -> dark */
const themeButton = $("#theme");
const showTheme = () => themeButton.replaceChildren("Theme", element("span", "", ": " + (root.dataset.theme || "system")));
showTheme();
themeButton.onclick = () => {
  const next = {undefined: "light", light: "dark", dark: undefined}[root.dataset.theme];
  if (next) root.dataset.theme = next; else delete root.dataset.theme;
  try { next ? localStorage.setItem("gti-doc-theme", next) : localStorage.removeItem("gti-doc-theme"); } catch (e) {}
  showTheme();
};

/* Narrow-screen drawer */
const side = $(".side"), menu = $(".menu");
const drawer = (open) => {
  side.classList.toggle("open", open); menu.setAttribute("aria-expanded", open); main.inert = open;
  if (open) side.querySelector("a").focus(); else if (side.contains(document.activeElement)) menu.focus();
};
menu.onclick = () => drawer(!side.classList.contains("open"));
document.addEventListener("click", (e) => {
  if (side.classList.contains("open") && e.target !== menu && (!side.contains(e.target) || e.target.closest("a"))) drawer(false);
});
const current = side.querySelector("[aria-current]");
// Only reveal the current entry when nothing about this page would be scrolled away.
if (current && !side.querySelector('a[href^="#"]') && current.offsetTop > side.clientHeight - 60) side.scrollTop = current.offsetTop - side.clientHeight / 2;

/* Links within this page also leave the search results. */
addEventListener("hashchange", () => {
  if (results.hidden) return;
  input.value = ""; close();
  const at = document.getElementById(decodeURIComponent(location.hash.slice(1)));
  if (at) at.scrollIntoView();
});

/* Copy path */
const copy = $(".copy");
if (copy) copy.onclick = async () => {
  try { await navigator.clipboard.writeText(copy.dataset.path); }
  catch (e) {
    const t = document.createElement("textarea"); t.value = copy.dataset.path; document.body.append(t);
    t.select(); document.execCommand("copy"); t.remove(); copy.focus();
  }
  copy.textContent = "Copied"; setTimeout(() => copy.textContent = "Copy path", 1500);
};

/* Search. The index is a script, not JSON, because file:// pages cannot fetch. */
let index, loading;
const load = () => loading ||= new Promise((ok, fail) => {
  const s = document.createElement("script");
  s.src = base + "search-index.js"; s.onload = () => { prepare(window.GTI_DOC_INDEX); ok(); }; s.onerror = fail;
  document.head.append(s);
});
function prepare(raw) {
  // items: [name, kind, parent, page, anchor, summary]; an empty page repeats
  // the previous one. parents: [name, package, executable], the selected package being 0.
  let last = "";
  index = raw.items.map(([name, kind, parent, page, anchor, text], order) => {
    last = page || last;
    return {name, kind: raw.kinds[kind], parent: raw.parents[parent][0], pkg: raw.parents[parent][1], href: last + (anchor ? "#" + anchor : ""),
            text, order, from: [raw.parents[parent][1] ? raw.packages[raw.parents[parent][1]] : "", raw.parents[parent][2] && "executable " + raw.parents[parent][2]].filter(Boolean).join(" "), exe: raw.parents[parent][2], low: name.toLowerCase(), squash: name.toLowerCase().replace(/_/g, ""), member: !!anchor};
  });
}
const alias = {fn: "function", ns: "namespace", const: "constant", mod: "module", type: "type alias", variant: "enumerator", ctor: "constructor"};
function find(query) {
  query = query.trim();
  let kind = null, m = /^([a-z]+):(?!:)\s*(.*)$/i.exec(query);
  if (m) { kind = alias[m[1].toLowerCase()] || m[1].toLowerCase(); query = m[2]; }
  const at = query.lastIndexOf("::");
  const scope = at < 0 ? "" : query.slice(0, at).toLowerCase();
  const words = (at < 0 ? query : query.slice(at + 2)).split(/\s+/).filter(Boolean);
  const out = [];
  for (const it of index) {
    if (kind && it.kind !== kind) continue;
    if (scope) { const p = it.parent.toLowerCase(); if (p !== scope && !p.endsWith("::" + scope)) continue; }
    let score = 0;
    for (const word of words) {
      const w = word.toLowerCase(), sq = w.replace(/_/g, ""), i = it.low.indexOf(w);
      let s;
      if (it.name === word) s = 0;
      else if (it.low === w) s = 1;
      else if (sq && it.squash === sq) s = 2;
      else if (i === 0) s = 4;
      else if (i > 0 && (it.low[i - 1] === "_" || /[A-Z]/.test(it.name[i]))) s = 7;
      else if (i > 0 || (sq && it.squash.includes(sq))) s = 11;
      else if (words.length > 1 && it.parent.toLowerCase().includes(w)) s = 14;
      else if (w.length > 2 && it.text.toLowerCase().includes(w)) s = 25;
      else { score = -1; break; }
      score += s;
    }
    if (score < 0) continue;
    out.push([score * 100 + (it.member ? 150 : 0) + (it.pkg ? 300 : 0) + (it.exe ? 200 : 0) + Math.min(it.name.length, 60), it]);
  }
  out.sort((a, b) => a[0] - b[0] || a[1].order - b[1].order);
  return out.map((r) => r[1]);
}
const pageTitle = document.title;
let shown = 0, found = [];
function more(list) {
  for (const it of found.slice(shown, shown + 100)) {
    const li = document.createElement("li"), a = document.createElement("a"), p = element("span", "p", it.parent ? it.parent + "::" : "");
    a.href = base + it.href; p.append(element("b", "", it.name));
    a.append(element("span", "k", it.kind), p, element("span", "d", [it.from, it.text].filter(Boolean).join(" · "))); li.append(a); list.append(li);
  }
  shown += 100;
}
function setUrl(q) {
  const u = new URL(location.href); q ? u.searchParams.set("q", q) : u.searchParams.delete("q");
  if (q) u.hash = "";
  try { history.replaceState(null, "", u); } catch (e) {}
}
async function run() {
  const q = input.value;
  if (!q.trim()) return close();
  try { await load(); } catch (e) { status.textContent = "The search index could not be loaded."; return; }
  if (q !== input.value) return;
  found = find(q); shown = 0;
  results.replaceChildren(element("h1", "", "Search results"));
  results.append(element("p", "n", found.length ? found.length + (found.length === 1 ? " match" : " matches") : "Nothing matches “" + q.trim() + "”. Try part of a name, Type::member, or a kind such as struct:Button."));
  const list = document.createElement("ol"); results.append(list); more(list);
  if (found.length > shown) {
    const b = element("button", "", "Show more"); b.onclick = () => { const at = shown; more(list); list.children[at].firstChild.focus(); if (shown >= found.length) b.remove(); }; results.append(b);
  }
  page.hidden = true; results.hidden = false; document.title = q.trim() + " - search"; scrollTo(0, 0);
  status.textContent = found.length + " results"; setUrl(q);
}
function close() {
  if (results.hidden) return;
  results.hidden = true; page.hidden = false; document.title = pageTitle; status.textContent = ""; setUrl("");
}
let timer;
input.addEventListener("focus", () => load().catch(() => {}));
input.addEventListener("input", () => { clearTimeout(timer); timer = setTimeout(run, 60); });
$("#search").addEventListener("submit", (e) => { e.preventDefault(); clearTimeout(timer); run().then(() => { const a = results.querySelector("a"); if (a && !results.hidden) location.href = a.href; }); });

const help = document.createElement("dialog");
{
  const title = element("h2", "", "Keyboard shortcuts"), list = document.createElement("dl"), form = document.createElement("form");
  title.id = "help-title"; help.setAttribute("aria-labelledby", "help-title");
  for (const [keys, text] of [[["/", "S"], "Search"], [["↓", "↑"], "Move through results"], [["Enter"], "Open the first or selected result"],
                              [["Esc"], "Close search or the menu"], [["?"], "Show this help"]]) {
    const dt = document.createElement("dt");
    keys.forEach((key, i) => dt.append(i ? " " : "", element("kbd", "", key)));
    list.append(dt, element("dd", "", text));
  }
  form.method = "dialog"; form.append(element("button", "", "Close"));
  help.append(title, list, element("p", "", "Search Type::member to look inside a type, or struct:name or fn:name to limit the kind."), form);
  document.body.append(help);
}
$(".help").onclick = () => help.showModal();
document.addEventListener("keydown", (e) => {
  if (e.ctrlKey || e.metaKey || e.altKey || help.open) return;
  const links = results.hidden ? [] : [...results.querySelectorAll("a")], at = links.indexOf(document.activeElement);
  if (e.key === "Escape") {
    if (side.classList.contains("open")) drawer(false);
    else if (!results.hidden || document.activeElement === input) { input.value = ""; close(); input.blur(); }
  } else if (e.key === "ArrowDown" && links.length && (at >= 0 || document.activeElement === input)) {
    e.preventDefault(); (links[at + 1] || links[at]).focus();
  } else if (e.key === "ArrowUp" && at >= 0) {
    e.preventDefault(); at ? links[at - 1].focus() : input.focus();
  } else if (!e.target.closest("input,textarea,select,[contenteditable]")) {
    if (e.key === "/" || e.key.toLowerCase() === "s") { e.preventDefault(); input.focus(); input.select(); }
    else if (e.key === "?") { e.preventDefault(); help.showModal(); }
  }
});
const restore = () => { const q = new URLSearchParams(location.search).get("q"); if (q) { input.value = q; run(); } };
addEventListener("pageshow", restore);
})();
)GTIDOC";

} // namespace lang::driver
