import { ending, happened, label, names, scenes } from "./words.js";

const $ = (selector, root = document) => root.querySelector(selector);
const make = (tag, className = "", ...children) => {
  const element = document.createElement(tag);
  if (className) element.className = className;
  element.append(...children);
  return element;
};
const svg = (name) => {
  const holder = document.createElement("template");
  holder.innerHTML = pictures[name];
  return holder.content.firstChild;
};
const pictures = {
  plate: `<svg viewBox="0 0 48 34" aria-hidden="true"><ellipse cx="24" cy="25" rx="22" ry="7" fill="#fff" stroke="#1d2426" stroke-width="2"/><path d="M9 23a15 14 0 0 1 30 0z" fill="#e8b34b" stroke="#1d2426" stroke-width="2"/><path d="M18 14l4 4M26 12l4 4" stroke="#1d2426" stroke-width="2" stroke-linecap="round"/></svg>`,
  bell: `<svg viewBox="0 0 48 40" aria-hidden="true"><path d="M6 31a18 18 0 0 1 36 0z" fill="#f2c230" stroke="#1d2426" stroke-width="2.4"/><path d="M3 34h42" stroke="#1d2426" stroke-width="5" stroke-linecap="round"/><circle cx="24" cy="9" r="4" fill="#1d2426"/></svg>`,
  K: `<svg class="face" viewBox="0 0 60 60" aria-hidden="true"><path d="M14 27c-9-1-9-14 1-14 2-10 28-10 30 0 10 0 10 13 1 14v7H14z" fill="#fff" stroke="currentColor" stroke-width="3" stroke-linejoin="round"/><path d="M14 33h32v8a16 15 0 0 1-32 0z" fill="#fbe3c8" stroke="currentColor" stroke-width="3"/><g class="open" fill="currentColor"><circle cx="24" cy="42" r="2.6"/><circle cx="36" cy="42" r="2.6"/></g></svg>`,
  W: `<svg class="face" viewBox="0 0 60 60" aria-hidden="true"><path d="M14 27a16 17 0 0 1 32 0v14a16 15 0 0 1-32 0z" fill="#fbe3c8" stroke="currentColor" stroke-width="3"/><path d="M13 29C12 8 48 6 47 29c-8-1-14-4-17-9-3 5-9 8-17 9z" fill="currentColor"/><g class="open" fill="currentColor"><circle cx="24" cy="39" r="2.6"/><circle cx="36" cy="39" r="2.6"/></g><g class="shut" fill="none" stroke="currentColor" stroke-width="2.4" stroke-linecap="round"><path d="M20 39q4 4 8 0M32 39q4 4 8 0"/></g></svg>`,
};
const calm = matchMedia("(prefers-reduced-motion: reduce)").matches;
const data = await (await fetch("data/turns.json")).json();

let scene = "count", version = "bare", order = "", playing = 0;
const now = () => data[scene][version];
const state = (at = order) => now().states[at];
const can = (who, at = state()) => !["done", "asleep"].includes(at[who].at);
const over = () => !can("K") && !can("W");

// ---- 畫面 ----

function sign(id, name, value, owner = "") {
  const box = make("div", `sign ${owner}`, make("span", "", name), make("b", "", String(value)));
  box.id = id;
  return box;
}

function drawShelf(at) {
  const things = [], racks = make("div", "rack");
  if (scene === "length") {
    const ticket = make("div", "ticket", make("span", "", "單子"), make("b", "", String(at.pieces)), make("span", "", "顆水餃"));
    ticket.id = "ticket";
    ticket.dataset.odd = at.pieces > 8;
    things.push(ticket);
  } else {
    const count = scene === "count" ? 7 : 3;
    for (let i = 0; i < count; i++) {
      const slot = make("i");
      if (at.dish[i]) slot.append(svg("plate"));
      racks.append(slot);
    }
    if (scene === "count" && version === "bare") things.push(sign("sign", "架上有幾份", at.count));
    if (scene === "count" && version === "guarded") things.push(sign("signK", "放過幾份", at.put, "K"), make("em", "", "−"), sign("signW", "拿走幾份", at.taken, "W"), make("em", "", `= ${at.put - at.taken}`));
    if (scene === "sleep") {
      const bell = make("div", "bell", svg("bell"));
      bell.id = "bell";
      if (version === "guarded") bell.append(make("span", "", "號碼 ", make("b", "", String(at.bell))));
      things.push(bell);
    }
  }
  $("#shelf").replaceChildren(make("h2", "", "取餐架", make("small", "", "兩邊共用的記憶體")), make("div", "signs", ...things), ...(scene === "length" ? [] : [racks]));
}

function drawSide(who, at) {
  const mine = at[who], asleep = mine.at === "asleep", box = $(`#${who}`), list = make("ol");
  const steps = now().code[who].map(([step]) => step).filter((step, index, all) => step && all.indexOf(step) === index);
  const place = steps.indexOf(asleep ? "sleep" : mine.at);
  steps.forEach((step, index) => {
    const item = make("li", "", label(scene, version, who, step));
    if (index === place) item.setAttribute("aria-current", "step");
    else if (mine.at === "done" ? visited(who).has(step) : index < place) item.className = "past";
    else if (mine.at === "done") item.className = "skipped";
    list.append(item);
  });
  const extra = [];
  if (now().states[""][who].note !== undefined && usesNote(who)) {
    const paper = make("p", "note", "自己記著 ", make("b", "", mine.note < 0 ? "　" : String(mine.note)));
    paper.id = `note${who}`;
    extra.push(paper);
  }
  if (scene === "length" && who === "W") {
    const tray = make("div", "tray");
    [...at.own].forEach((one, index) => tray.append(make("i", index < 8 ? "" : "table", one === "*" ? make("u") : one === "_" ? "" : one)));
    extra.push(make("p", "hint", "托盤 8 格，下面是桌號"), tray);
  }
  box.classList.toggle("asleep", asleep);
  box.classList.toggle("done", mine.at === "done");
  box.replaceChildren(make("h2", "", svg(who), names[who], make("small", "", asleep ? "睡著了" : mine.at === "done" ? "做完了" : "")), list, ...extra);
}

const usesNote = (who) => Object.values(now().states).some((one) => one[who].note >= 0);
const visited = (who) => new Set([...order].map((one, index) => one === who && state(order.slice(0, index))[who].at));

function drawMoves(at) {
  for (const button of document.querySelectorAll(".go")) {
    const who = button.dataset.who, asleep = at[who].at === "asleep";
    button.disabled = !can(who, at) || playing > 0;
    $("span", button).textContent = asleep ? "在睡，要有人喊才會醒" : at[who].at === "done" ? "做完了" : label(scene, version, who, at[who].at);
  }
}

function drawTrail() {
  const trail = $("#trail");
  trail.replaceChildren(...[...order].map((who, index) => {
    const chip = make("button", who, names[who]);
    chip.type = "button";
    chip.title = "回到這一步";
    chip.setAttribute("aria-label", `回到第 ${index + 1} 步，${names[who]}`);
    chip.onclick = () => go(order.slice(0, index + 1));
    return chip;
  }));
}

function drawCode(at) {
  $("#code div").replaceChildren(make("p", "", "m 指向共用的那塊記憶體。", scene === "sleep" ? "sleep_if 是「數字和我記的一樣才睡」，wake 是喊醒一個在睡的，兩個都是請 Linux 做的。" : ""), ...["K", "W"].map((who) => {
    const pre = make("pre", who);
    for (const [step, line] of now().code[who]) {
      const row = make("span", step && step === (at[who].at === "asleep" ? "sleep" : at[who].at) ? "here" : "", `${line}\n`);
      pre.append(row);
    }
    return make("section", "", make("h3", "", names[who]), pre);
  }));
}

function drawEnd() {
  const box = $("#end");
  box.hidden = !over();
  $("#demo").hidden = over();
  if (!over()) return;
  const wrong = now().wrong.includes(order), [title, why, name] = ending(scene, version, wrong, state(), now());
  box.className = wrong ? "wrong" : "right";
  const buttons = make("p", "");
  const button = (text, action, main) => {
    const one = make("button", main ? "main" : "", text);
    one.type = "button";
    one.onclick = action;
    buttons.append(one);
  };
  if (version === "bare" && wrong) button("換成有保護的再走一次", () => choose(scene, "guarded"), true);
  if (version === "bare" && !wrong) { button("再找一次", () => go(""), true); button("示範給我看", demo); }
  if (version === "guarded") {
    const all = Object.keys(scenes), next = all[all.indexOf(scene) + 1];
    if (next) button(`下一個：${scenes[next].title}`, () => choose(next, "bare"), true);
    button("再走一次", () => go(""));
  }
  box.replaceChildren(make("h2", "", title), make("p", "", why), make("p", "", name), buttons);
}

function draw(text) {
  const at = state();
  document.body.dataset.scene = scene;
  drawShelf(at); drawSide("K", at); drawSide("W", at); drawMoves(at); drawTrail(); drawCode(at); drawEnd();
  $("#say").textContent = text ?? (order ? "" : "先按哪一邊都可以。");
  $("#back").disabled = $("#again").disabled = !order || playing > 0;
  $("#demo").textContent = playing ? "停下來" : version === "bare" ? "示範會出錯的走法" : "示範一種走法";
}

// ---- 走一步 ----

const center = (element) => { const box = element.getBoundingClientRect(); return [box.left + box.width / 2, box.top + box.height / 2]; };

function fly(content, from, to, who) {
  if (calm || !from || !to) return Promise.resolve();
  const ghost = make("div", `ghost ${who}`, content), [x, y] = from, [a, b] = to;
  document.body.append(ghost);
  const at = (px, py, scale) => `translate(${px}px, ${py}px) translate(-50%, -50%) scale(${scale})`;
  return ghost.animate([
    { transform: at(x, y, 1) }, { transform: at((x + a) / 2, Math.min(y, b) - 18, 1.25), offset: .5 }, { transform: at(a, b, 1) },
  ], { duration: 520, easing: "cubic-bezier(.4,0,.3,1)" }).finished.then(() => ghost.remove(), () => ghost.remove());
}

const slot = (index) => center(document.querySelectorAll(".rack i")[index]);
const face = (who) => center($(`#${who} .face`));
const signOf = (who) => $("#sign") ?? $(`#sign${who}`);

function shake(element) {
  if (!calm) element?.animate([{ rotate: "0deg" }, { rotate: "-12deg" }, { rotate: "10deg" }, { rotate: "-6deg" }, { rotate: "0deg" }], { duration: 420 });
}

// 東西從哪裡到哪裡。畫的是剛才那一步，所以位置取自走之前的畫面。
function move(who, step, before, after) {
  if (step === "put") return fly(svg("plate"), face("K"), slot(scene === "count" ? 5 : 0), who);
  if (step === "take") return fly(svg("plate"), slot(0), face("W"), who);
  if (scene === "count" && step === "look") return fly(String(after[who].note), center($("b", signOf(who))), center($(`#note${who}`)), who);
  if (scene === "count" && step === "write") {
    const value = version === "bare" ? after.count : who === "K" ? after.put : after.taken;
    return fly(String(value), center($(`#note${who}`)), center($("b", signOf(who))), who);
  }
  if (scene === "sleep" && step === "look") return fly("看", face("W"), slot(0), who);
  if (step === "mark") return fly(String(after.W.note), center($("#bell b")), center($("#noteW")), who);
  if (step === "ring") { shake($("#bell svg")); return fly("+1", face("K"), center($("#bell b")), who); }
  if (step === "call") { shake($("#bell svg")); return fly("餐好了！", center($("#bell")), face("W"), after.woke ? who : `${who} lost`); }
  if (step === "sleep" && after.W.at !== "asleep") { shake($("#bell")); return fly("號碼變了", center($("#bell")), face("W"), who); }
  if (step === "wrong" || step === "fix") return fly(String(after.pieces), face("K"), center($("#ticket b")), who);
  if (step === "copy" || (step === "check" && version === "bare")) return fly(String(before.pieces), center($("#ticket b")), step === "copy" ? center($("#noteW")) : face("W"), who);
  if (step === "carry") {
    const cells = [...document.querySelectorAll(".tray i")], from = center($("#ticket"));
    return Promise.all([...after.own].map((one, index) => one === "*" && new Promise((done) => setTimeout(done, calm ? 0 : index * 55))
      .then(() => fly(make("u"), from, center(cells[index]), who)).then(() => cells[index].replaceChildren(make("u")))));
  }
  return Promise.resolve();
}

// 手機上按鈕固定在下面。兩個程式的樣子被它擋住時，先捲到看得見。
function showStage() {
  if (innerWidth <= 720 && $("#W").getBoundingClientRect().bottom > $(".go").getBoundingClientRect().top) $("#stage").scrollIntoView({ block: "start" });
}

let turn = 0; // 每次換畫面就加一，舊的動畫回來時就知道自己過期了
async function walk(who) {
  if (!can(who)) return;
  showStage();
  const mine = ++turn, before = state(), next = order + who, after = state(next), step = before[who].at;
  for (const button of document.querySelectorAll(".go")) button.disabled = true;
  $("#say").textContent = happened(scene, version, who, step, before, after);
  await move(who, step, before, after);
  if (mine !== turn) return;
  order = next;
  draw(happened(scene, version, who, step, before, after));
  if (over()) setTimeout(() => { if (mine === turn) $("#end").scrollIntoView({ block: "nearest", behavior: calm ? "auto" : "smooth" }); }, calm ? 0 : 1100); // 先讓人看完最後一步
}

function go(to) {
  turn++; playing = 0; order = to;
  document.querySelectorAll(".ghost").forEach((ghost) => ghost.remove());
  const who = to.at(-1), before = to && state(to.slice(0, -1));
  draw(to ? happened(scene, version, who, before[who].at, before, state()) : undefined);
}

function choose(name, kind) {
  scene = name; version = kind;
  document.querySelectorAll("#scenes button").forEach((one) => one.setAttribute("aria-pressed", String(one.dataset.scene === scene)));
  document.querySelectorAll("#versions button").forEach((one) => one.setAttribute("aria-pressed", String(one.dataset.version === version)));
  $("#goal").textContent = scenes[scene].goal[version];
  go("");
  if ($("main").getBoundingClientRect().top < 0) $("main").scrollIntoView({ behavior: calm ? "auto" : "smooth" });
}

async function demo() {
  if (playing) return go(order);
  go("");
  const mine = playing = Date.now();
  draw("看好順序。");
  for (const who of now().demo) {
    await new Promise((done) => setTimeout(done, order ? 1500 : 700));
    if (playing !== mine) return;
    await walk(who);
    if (playing !== mine) return;
  }
  playing = 0;
  drawMoves(state());
  $("#back").disabled = $("#again").disabled = false;
}

// ---- 開始 ----

Object.entries(scenes).forEach(([name, { title }], index) => {
  const button = make("button", "", make("b", "", String(index + 1)), title);
  button.type = "button";
  button.dataset.scene = name;
  button.onclick = () => choose(name, "bare");
  $("#scenes").append(button);
});
document.querySelectorAll("#versions button").forEach((one) => { one.onclick = () => choose(scene, one.dataset.version); });
document.querySelectorAll(".go").forEach((one) => { one.onclick = () => walk(one.dataset.who); });
$("#back").onclick = () => go(order.slice(0, -1));
$("#again").onclick = () => go("");
$("#demo").onclick = demo;
const total = Object.values(data).flatMap((one) => Object.values(one)).reduce((sum, one) => sum + one.orders, 0);
$("#origin").textContent = `每一種走法都先在 Linux 上真的跑過，總共 ${total} 種。跑的時候開兩個程式，共用一塊記憶體，另外有一個負責放行的程式，一次只讓一邊走一步，走完就把記憶體的內容抄下來。你按按鈕看到的，是那一次抄下來的結果。沒有保護的寫法是故意留著的，給你比較用。`;
choose("count", "bare");
