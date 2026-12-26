// 走一步、退一步、跳到哪一步。先走錯的，再走對的，最後把兩邊放在一起。畫什麼、說什麼在 stories.js。
import { chapters } from "./stories.js";

const $ = (id) => document.getElementById(id);
const answer = await fetch("data/steps.json");
if (!answer.ok) throw new Error(`steps.json: ${answer.status}`);
const data = await answer.json();
const make = (tag, more = {}, ...children) => {
  const element = Object.assign(document.createElement(tag), more);
  element.append(...children);
  return element;
};
let chapter, parts, part = 0, at = 0;

const stepsOf = (index) => data[chapter][parts[index]] ?? [null]; // 最後一段「比一比」只有一步

function show(index, follow = true) {
  const story = chapters[chapter];
  if (index < 0 && part > 0) return choose(part - 1, stepsOf(part - 1).length - 1);
  if (index >= stepsOf(part).length && part < parts.length - 1) return choose(part + 1);
  const steps = stepsOf(part), run = parts[part], both = run === "both", last = part === parts.length - 1;
  at = Math.max(0, Math.min(index, steps.length - 1));
  const compared = both && story.both(data[chapter]);
  const [say, ...why] = both ? compared.say : story.say(steps[at], steps[at - 1], run, at);
  $("picture").className = `chapter${chapter}`;
  $("picture").replaceChildren(...(both ? [compare(story, compared.rows)] : story.draw(steps[at], steps[at - 1], steps.slice(0, at + 1), run)));
  $("where").textContent = both ? "兩邊放在一起看" : `${story.runs[run]}　第 ${at + 1} 步，共 ${steps.length} 步`;
  $("say").textContent = say;
  $("why").hidden = why.length === 0;
  $("why").open = false;
  $("reason").replaceChildren(...why.map((textContent) => make("p", { textContent })));
  $("back").disabled = part === 0 && at === 0;
  $("next").disabled = last && at === steps.length - 1;
  $("seek").max = steps.length - 1;
  $("seek").value = at;
  $("seek").disabled = both;
  if (follow) keepInSight();
}

function compare({ runs }, rows) {
  const [wrong, right] = Object.values(runs);
  const cell = (textContent, className) => make("td", { textContent, className });
  return make("table", { className: "compare" },
    make("thead", {}, make("tr", {}, make("td"), make("th", { textContent: wrong, className: "wrong" }), make("th", { textContent: right, className: "right" }))),
    make("tbody", {}, ...rows.map(({ what, wrong: left, right: other, key }) => make("tr", { className: key ? "key" : "" },
      make("th", { textContent: what }, ...(key ? [make("small", { textContent: "差在這裡" })] : [])), cell(left, "wrong"), cell(other, "right")))));
}

// 手機上說明固定在下面。這一步的主角被它擋住時，捲到看得到。剛打開時不捲，先看到標題。
function keepInSight() {
  const now = document.querySelector("[data-now]"), panel = $("panel");
  if (!now || getComputedStyle(panel).position !== "sticky") return;
  const top = panel.getBoundingClientRect().top, picture = $("picture").getBoundingClientRect();
  if (picture.bottom + 8 > top) scrollBy(0, Math.min(picture.bottom + 8 - top, picture.top - 8)); // 整張圖都露出來
  const box = now.getBoundingClientRect(), under = box.bottom + 10 - top;
  if (under > 0) scrollBy(0, under);
  else if (box.top < 8) scrollBy(0, box.top - 8);
}

function choose(index, step = 0, follow = true) {
  part = index;
  [...$("runs").children].forEach((button, place) => button.setAttribute("aria-pressed", String(place === part)));
  show(step, follow);
}

function open(number) {
  chapter = number in chapters ? number : "1";
  const story = chapters[chapter];
  parts = [...Object.keys(story.runs), "both"];
  document.title = `${story.title}｜shm_ipc`;
  document.querySelector("h1").textContent = story.title;
  $("intro").textContent = story.intro;
  $("origin").textContent = story.origin;
  $("links").replaceChildren(link(`https://github.com/JiaChangGit/shm_ipc/blob/main/docs/learning/phase-${chapter}.md`, `讀第 ${chapter} 章`), "　", link("index.html", "由你決定誰先走"), "　", link("https://github.com/JiaChangGit/shm_ipc", "整個專案"));
  [...$("chapters").children].forEach((one) => (one.dataset.chapter === chapter ? one.setAttribute("aria-current", "page") : one.removeAttribute("aria-current")));
  $("runs").replaceChildren(...[...Object.values(story.runs), "比一比"].map((label, index) => make("button", { type: "button", onclick: () => choose(index) }, make("b", { textContent: index + 1 }), label)));
  choose(0, 0, false);
}

const link = (href, textContent) => make("a", { href, textContent });

$("chapters").append(...Object.entries(chapters).map(([number, { short }]) => {
  const one = link(`#${number}`, "");
  one.dataset.chapter = number;
  one.append(make("b", { textContent: `第 ${number} 章` }), short);
  return one;
}));
$("back").onclick = () => show(at - 1);
$("next").onclick = () => show(at + 1);
$("seek").oninput = () => show(Number($("seek").value));
addEventListener("keydown", (event) => {
  if (event.target === $("seek") || event.ctrlKey || event.metaKey || event.altKey) return;
  if (event.key === "ArrowRight") show(at + 1);
  if (event.key === "ArrowLeft") show(at - 1);
});
addEventListener("hashchange", () => { open(location.hash.slice(1)); scrollTo(0, 0); });
open(location.hash.slice(1));
