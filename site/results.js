"use strict";

const $ = selector => document.querySelector(selector);
const engines = {monodons: "Monodons", duckdb: "DuckDB", polars: "Polars"};
const measures = {
  wall_ns: ["latency", "ms", 1e6],
  cpu_ns: ["CPU time", "ms", 1e6],
  peak_rss_bytes: ["peak memory", "MiB", 2 ** 20],
};
const reports = new Map();

const theme = $("#theme");
const schemeMeta = $('meta[name="color-scheme"]');
const darkQuery = matchMedia("(prefers-color-scheme: dark)");
function readTheme() {
  try { return localStorage.getItem("monodons-theme"); } catch { return null; }
}
function setTheme(dark, stored) {
  document.documentElement.dataset.theme = dark ? "dark" : "light";
  if (schemeMeta) schemeMeta.content = stored || "light dark";
  theme.setAttribute("aria-pressed", String(dark));
}
theme.hidden = false;
const initial = readTheme();
setTheme(initial ? initial === "dark" : darkQuery.matches, initial);
theme.addEventListener("click", () => {
  const nextDark = theme.getAttribute("aria-pressed") !== "true";
  const next = nextDark ? "dark" : "light";
  const matchesSystem = nextDark === darkQuery.matches;
  try {
    if (matchesSystem) localStorage.removeItem("monodons-theme");
    else localStorage.setItem("monodons-theme", next);
  } catch {}
  setTheme(nextDark, matchesSystem ? null : next);
});
darkQuery.addEventListener("change", () => {
  const stored = readTheme();
  if (!stored) setTheme(darkQuery.matches, null);
});
window.addEventListener("storage", event => {
  if (event.key !== "monodons-theme") return;
  const stored = event.newValue;
  setTheme(stored ? stored === "dark" : darkQuery.matches, stored);
});

const copyStatus = $("#copy-status");
let lastCopyAnnouncement = "";
function makeIcon(href, cls) {
  const svg = document.createElementNS("http://www.w3.org/2000/svg", "svg");
  svg.setAttribute("class", `icon ${cls}`);
  svg.setAttribute("aria-hidden", "true");
  const use = document.createElementNS("http://www.w3.org/2000/svg", "use");
  use.setAttribute("href", href);
  svg.append(use);
  return svg;
}

for (const snippet of document.querySelectorAll(".snippet")) {
  const button = add(snippet.querySelector(".toolbar"), "button", undefined, "copy");
  button.type = "button";
  button.append(makeIcon("#clip", "clip-icon"), makeIcon("#check", "check-icon"));
  const label = add(button, "span", "Copy");
  let reset;
  button.addEventListener("click", async () => {
    const code = snippet.querySelector("pre code");
    let copied = false;
    try {
      await navigator.clipboard.writeText(code.innerText);
      copied = true;
    } catch {
      // The Clipboard API requires a secure context. Keep the code selectable on LAN HTTP.
      const selection = window.getSelection();
      selection.selectAllChildren(code);
      copied = document.execCommand?.("copy");
      if (copied) selection.removeAllRanges();
    }
    const text = copied ? "Copied" : "Selected";
    button.classList.add("done");
    label.textContent = text;
    if (copyStatus) {
      let msg = text;
      if (msg === lastCopyAnnouncement) msg += "\u00A0";
      lastCopyAnnouncement = msg;
      copyStatus.textContent = msg;
    }
    clearTimeout(reset);
    reset = setTimeout(() => {
      button.classList.remove("done");
      label.textContent = "Copy";
      if (copyStatus) copyStatus.textContent = "";
    }, 1800);
  });
}

const menu = $("#menu");
const contents = $("#contents");
const links = [...contents.querySelectorAll("a")];
const sections = links.map(link => $(link.hash));
menu.hidden = false;
menu.addEventListener("click", () => {
  const open = menu.getAttribute("aria-expanded") !== "true";
  menu.setAttribute("aria-expanded", String(open));
  if (open) (contents.querySelector("[aria-current]") || links[0]).focus();
});
document.addEventListener("click", event => {
  if (!menu.contains(event.target)) menu.setAttribute("aria-expanded", "false");
});

function markSection() {
  const top = $("header").offsetHeight + 36;
  const atEnd = window.scrollY + window.innerHeight >= document.documentElement.scrollHeight - 2;
  // On the first screen, which holds the results, nothing is current.
  // The last sections cannot reach the top, so at the end the one that was asked for counts while it is in view.
  const asked = sections.find(section => `#${section.id}` === location.hash);
  const current = atEnd ? (asked?.getBoundingClientRect().top >= 0 ? asked : sections.at(-1)) :
    sections.findLast(section => section.id !== "results" && section.getBoundingClientRect().top <= top);
  const mark = (link, on, kind) => on ? link.setAttribute("aria-current", kind) : link.removeAttribute("aria-current");
  for (const link of links) mark(link, current && link.hash === `#${current.id}`, "location");
  const measured = current && sections.indexOf(current) >= sections.indexOf($("#method"));
  for (const tab of document.querySelectorAll('.tabs a[href^="#"]')) {
    mark(tab, current && (tab.hash === "#results") === measured, "true");
  }
}
window.addEventListener("scroll", markSection, {passive:true});
window.addEventListener("resize", markSection);
window.addEventListener("hashchange", markSection);
markSection();

const dialog = $("dialog");
const input = $("dialog input");
const matches = $("#matches");
function searchDocs() {
  const query = input.value.trim().toLowerCase();
  matches.replaceChildren();
  sections.forEach((section, i) => {
    const title = links[i].textContent;
    const text = [...section.querySelectorAll("p,li,dt,dd,pre")]
      .map(node => node.textContent.trim().replace(/\s+/g, " "));
    const match = text.find(line => line.toLowerCase().includes(query));
    if (!match && !title.toLowerCase().includes(query)) return;
    const link = add(matches, "a", title);
    link.href = links[i].hash;
    const line = match || text[0];
    const start = Math.max(0, line.toLowerCase().indexOf(query) - 32);
    add(link, "small", (start ? "…" : "") + line.slice(start));
  });
  if (!matches.childElementCount) add(matches, "p", "No matching sections.");
}
$("#search").hidden = false;
$("#search").addEventListener("click", () => {
  input.value = "";
  searchDocs();
  dialog.showModal();
});
input.addEventListener("input", searchDocs);
matches.addEventListener("click", event => {
  if (event.target.closest("a")) dialog.close();
});
document.addEventListener("keydown", event => {
  if (dialog.open) {
    const active = document.activeElement;
    if (event.key === "Escape") {
      event.preventDefault();
      dialog.close();
    } else if (event.key === "Enter" && active === input) {
      event.preventDefault();
      matches.querySelector("a")?.click();
    } else if (event.key === "ArrowDown" || event.key === "ArrowUp") {
      event.preventDefault();
      if (event.key === "ArrowDown") (matches.contains(active) ? active.nextElementSibling : matches.firstElementChild)?.focus();
      else if (matches.contains(active)) (active.previousElementSibling || input).focus();
    }
  } else if (event.key === "/" || ((event.metaKey || event.ctrlKey) && event.key.toLowerCase() === "k")) {
    event.preventDefault();
    $("#search").click();
  } else if (event.key === "Escape" && menu.getAttribute("aria-expanded") === "true") {
    menu.setAttribute("aria-expanded", "false");
    menu.focus();
  }
});

function add(parent, tag, text, className) {
  const el = document.createElement(tag);
  if (text !== undefined) el.textContent = text;
  if (className) el.className = className;
  parent.append(el);
  return el;
}

function median(values) {
  const sorted = [...values].sort((a, b) => a - b);
  const mid = Math.floor(sorted.length / 2);
  return sorted.length % 2 ? sorted[mid] : (sorted[mid - 1] + sorted[mid]) / 2;
}

const opened = new Set();
function render(report, key) {
  const [label, unit, scale] = measures[key];
  const format = value => (value / scale).toFixed(unit === "ms" ? 2 : 1);
  const charts = $("#charts");
  charts.replaceChildren();
  let wins = 0, ranked = 0;
  const others = [];
  for (const [name, sql] of Object.entries(report.sql)) {
    const panel = add(charts, "article");
    const head = add(panel, "div", undefined, "name");
    add(head, "h3", name);
    const series = Object.entries(engines).map(([id, title]) => {
      const trials = report.trials.filter(t => t.engine === id && t.case === name);
      const complete = trials.length === report.runs &&
        trials.every((t, i) => t.run === i + 1 && t.status === "ok" && Number.isFinite(t[key]));
      return {id, title, trials, value: complete ? median(trials.map(t => t[key])) : null};
    });
    const max = Math.max(...series.map(s => s.value));
    let low = null;
    if (series.every(s => s.value !== null)) {
      ranked++;
      low = Math.min(...series.map(s => s.value));
      const winners = series.filter(s => s.value === low);
      if (winners.length === 1 && winners[0].id === "monodons") wins++;
      else others.push(`${name} (${winners.map(s => s.title).join(" / ")})`);
    } else add(head, "p", "Incomplete results · no ranking", "verdict");
    const bars = add(panel, "div");
    for (const s of series) {
      const row = add(bars, "div", undefined, `row ${s.id}`);
      if (low !== null && s.value === low) row.classList.add("best");
      add(row, "span", s.title);
      const bar = add(row, "div", undefined, "bar");
      if (s.value !== null) add(bar, "i").style.width = `${max ? 100 * s.value / max : 0}%`;
      const val = add(row, "span", undefined, "val");
      add(val, "b", s.value === null ? "Failed" : format(s.value));
      if (s.value !== null) add(val, "span", unit, "unit");
    }
    const more = add(panel, "div", undefined, "trials");
    add(more, "pre", sql.replace("FROM sales", "FROM read_parquet('sales.parquet')")
      .replace("JOIN shops", "JOIN read_parquet('shops.parquet')"));
    for (const s of series) {
      const trials = s.trials.map(t => t.status === "ok" ? format(t[key]) : t.status);
      add(more, "p", `${s.title} (${unit}): ${trials.join(" · ") || "No trials"}`);
    }
    const button = add(head, "button", "SQL and runs");
    button.type = "button";
    button.setAttribute("aria-label", `SQL and runs of ${name}`);
    const show = open => {
      more.hidden = !open;
      button.setAttribute("aria-expanded", String(open));
      if (open) opened.add(name); else opened.delete(name);
    };
    show(opened.has(name));
    button.addEventListener("click", () => show(more.hidden));
  }
  const passed = report.trials.filter(t => t.status === "ok").length;
  const total = Object.keys(report.sql).length * report.runs * Object.keys(engines).length;
  $("#units").textContent = `Median ${label} in ${unit}, ${report.rows.toLocaleString("en-US")} rows; shorter is better. Each query has its own scale.`;
  $("#summary").textContent = (ranked ? `Monodons is lowest in ${wins} of ${ranked} ranked queries. ` : "No query qualified for ranking. ") +
    (others.length ? `Other leaders: ${others.join(", ")}. ` : "") + `${passed} of ${total} runs gave the right answer.`;
  const versions = Object.entries(engines).map(([id, title]) =>
    `${title} ${report.trials.find(t => t.engine === id && t.version)?.version ?? "unknown"}`);
  $("#system").textContent = [report.started.slice(0, 10), report.cpu, report.platform, `${report.ram_bytes / 2**30} GiB`,
    `Python ${report.python}`, `PyArrow ${report.pyarrow}`, ...versions].join(" · ");
}

async function update() {
  const size = $("input[name=size]:checked").value;
  try {
    if (!reports.has(size)) {
      const res = await fetch(`${size}.json`);
      if (!res.ok) throw Error("Missing trials");
      const report = await res.json();
      if (String(report.rows) !== size) throw Error("Incorrect size");
      reports.set(size, report);
    }
    if (size === $("input[name=size]:checked").value) {
      render(reports.get(size), $("input[name=measure]:checked").value);
    }
  } catch {
    if (size !== $("input[name=size]:checked").value) return;
    $("#charts").replaceChildren();
    $("#units").textContent = $("#system").textContent = "";
    $("#summary").textContent = "Unable to load the trial data. Serve this directory over HTTP, or open the raw trials below.";
  }
}

$(".controls").addEventListener("change", update);
update();
