// 三章各自的畫法、每一步的那句話，和點開才看的原因。數字都來自 data/steps.json，那是 scripts/record_steps.py 真的跑出來的。
// 一句話只說誰做了什麼。原因放在第二個字串，網頁收在「為什麼」裡。
const make = (tag, className = "", ...children) => {
  const element = document.createElement(tag);
  if (className) element.className = className;
  element.append(...children);
  return element;
};
const focus = (element, yes) => { if (yes) element.dataset.now = ""; return element; };
const number = (name, value, changed) => focus(make("div", `number${changed ? " changed" : ""}`, make("span", "", name), make("b", "", String(value))), changed);

// ---- 第 1 章 ----

const lines = {
  P: [["P.store nf_waiters", "waiters = 1"], ["P.load nf_epoch", "e = epoch"], ["P.wait.load head", "再看一次 head"], ["P.futex_wait", "futex_wait(e)"]],
  C: [["C.store head", "head = 1"], ["C.load nf_waiters", "看 waiters"], ["C.fetch_add nf_epoch", "epoch 加 1"], ["C.futex_wake", "futex_wake"]],
};
const short = { nf_waiters: "waiters", nf_epoch: "epoch", head: "head" };
const buffered = {
  "": ["佇列滿了，兩邊都還沒動。", "每顆 CPU 核心寫出去的值，會先在自己的 store buffer 裡排隊，過一下才進到記憶體。"],
  "P.store nf_waiters": ["Producer 寫下「我在等」。", "這個 1 還在它自己的 store buffer 裡排隊，Consumer 看不到。"],
  "C.store head": ["Consumer 還了一格。", "head = 1 也還在它自己的 store buffer 裡排隊。"],
  "P.load nf_epoch": ["Producer 抄下 epoch，是 0。", "等一下要睡的時候，Linux 會拿這個數字比對，變了就不讓它睡。"],
  "P.wait.load head": ["它再看一次，還是滿的。", "它讀到 head = 0。新的 1 還在 Consumer 的 store buffer 裡。"],
  "C.load nf_waiters": ["Consumer 看，沒有人在等。", "它讀到 waiters = 0，所以不叫人。那個 1 還在 Producer 的 store buffer 裡。"],
  "C.store_buffer_flush": ["還的那一格，現在才看得到。", "head = 1 排完隊，進到記憶體了。Producer 已經看過，不會回頭再看。"],
  "P.store_buffer_flush": ["「我在等」也是現在才看得到。", "waiters = 1 也進來了。可是 Consumer 已經看過，不會回頭再看。"],
  "P.futex_wait": ["Producer 睡著了，沒有人會叫它。", "epoch 還是 0，和抄下來的一樣，所以 Linux 讓它睡。格子明明空著。"],
};
const direct = {
  "": ["換成 seq_cst，再走一次。", "用 seq_cst 寫的值，要真的進到記憶體，才輪到下一行。"],
  "P.store nf_waiters": ["Producer 寫下「我在等」，馬上看得到。"],
  "C.store head": ["Consumer 還了一格，也馬上看得到。"],
  "P.load nf_epoch": ["Producer 抄下 epoch，是 0。"],
  "P.wait.load head": ["它再看一次，有空位了。", "它讀到 head = 1，不用睡。"],
  "C.load nf_waiters": ["Consumer 看，有人在等。", "它讀到 waiters = 1，決定叫人。"],
  "C.fetch_add nf_epoch": ["叫人以前，先把 epoch 加 1。", "Producer 如果剛好要睡，Linux 會發現數字變了，不讓它睡。"],
  "C.futex_wake": ["叫了一聲，沒有人睡著。", "這次是白叫，不會出錯。"],
};
const lineOf = (action, who) => lines[who].findIndex(([name]) => action.startsWith(name));

function drawBuffers(step, before, past, run) {
  const side = (who, name) => {
    const list = make("ol"), done = Math.max(-1, ...past.map(({ action }) => lineOf(action, who))), here = lineOf(step.action, who);
    lines[who].forEach(([, text], index) => {
      if (run === "plain" && who === "C" && index > 1) return;
      const item = make("li", index === here ? "here" : index <= done ? "past" : "", text);
      list.append(focus(item, index === here));
    });
    const waiting = step.waiting[who], fresh = waiting.length > (before?.waiting[who].length ?? 0);
    const box = make("div", "buffer", make("small", "", "store buffer 排隊中"), waiting.length ? make("b", fresh ? "changed" : "", waiting.map(([place, value]) => `${short[place]} = ${value}`).join("、")) : make("i", "", "空的"));
    const awake = make("small", "", who === "P" && step.asleep ? "睡著了" : "");
    return make("section", `core ${who}${who === "P" && step.asleep ? " asleep" : ""}`, make("h2", "", name, awake), list, box);
  };
  const memory = make("section", "memory", make("h2", "", "記憶體", make("small", "", "兩邊都看得到")),
    make("div", "numbers", ...Object.entries(step.memory).map(([name, value]) => number(short[name], value, before && before.memory[name] !== value))));
  return [side("P", "Producer"), side("C", "Consumer"), memory];
}

// ---- 第 2 章 ----

const cellNames = { empty: "空的", staged: "還沒交出", ready: "可以讀" };

function drawQueue(step, before) {
  const size = step.slots.length, cells = step.slots.map((letter, index) => {
    const within = (from, count) => ((index - from) % size + size) % size < count;
    const kind = within(step.head, step.tail - step.head) ? "ready" : within(step.tail, step.staged) ? "staged" : "empty";
    const flags = [step.head % size === index && make("em", "C", "head"), step.tail % size === index && make("em", "P", "tail")].filter(Boolean);
    const cell = make("div", `cell ${kind}`, make("b", "", kind === "empty" ? "" : letter), make("small", "", cellNames[kind]), make("div", "flags", ...flags));
    return focus(cell, before && letter !== before.slots[index]);
  });
  const shared = make("section", "memory", make("h2", "", "共用記憶體", make("small", "", "兩邊都看得到")), make("div", "cells", ...cells),
    make("div", "numbers", number("head", step.head, before && before.head !== step.head), number("tail", step.tail, before && before.tail !== step.tail)));
  const side = (who, name, label, count, was) => {
    const mine = step.who === who, back = make("p", mine && step.status !== "OK" ? "back no" : "back", mine ? step.status : "　");
    const box = make("section", `core ${who}${mine ? " acting" : ""}`, make("h2", "", name), make("code", "", mine ? step.call.replace("ipc_", "") : "　"), focus(back, mine));
    if (label) box.append(make("p", "own", label, make("b", was !== undefined && was !== count ? "changed" : "", String(count))));
    return box;
  };
  return [shared, side("P", "Producer", "寫好還沒交 ", step.staged, before?.staged), side("C", "Consumer")];
}

function sayQueue(step, before, run) {
  const { call, status, tail } = step;
  if (!call) return run === "wait" ? ["兩格都是空的。"] : ["從頭再走一次，這次等以前先交。"];
  if (call === "ipc_send_stage") return { A: ["Producer 寫好 A。", "它只在自己這邊記下「寫好 1 筆」，共用的 tail 沒有動。"], B: ["B 也寫好了，tail 還是 0。"], C: ["Producer 寫好 C，沒有人卡住。"] }[step.slots.find((letter, index) => letter !== before.slots[index])];
  if (call === "ipc_send_claim") return ["想放 C，沒有空位，要等。", `它收到 ${status}，意思是現在不行，要等 Consumer 還格子。`];
  if (call === "ipc_send_flush") return [`等以前先交，tail 跳到 ${tail}。`, "兩筆一起交出去，共用的數字只改一次。這個引擎的等待函式會自己先做這件事。"];
  if (call === "ipc_recv_release") return ["讀完 A，還了一格。", "head 從 0 變成 1。Producer 只認 head，看到它變了才知道有空位。"];
  return status === "OK" ? ["Consumer 拿到 A。"] : ["Consumer 看到的是空的，也在等。", "A 和 B 已經在記憶體裡，可是 Consumer 只認 tail，tail 還是 0。"];
}

// ---- 第 4 章 ----

const signals = { SIGKILL: "被 SIGKILL 殺掉" };
const leftWith = (value) => signals[value] ?? `結束碼 ${value}`;

function drawEnding(step, before, past) {
  const said = (frame) => past.some((one) => one.frame === frame), dead = step.eof === "P" || step.goneP !== null;
  const row = (text, value, state, changed) => focus(make("li", `${state}${changed ? " changed" : ""}`, make("span", "", text), make("b", "", value)), changed);
  const answer = (yes, late) => (yes ? ["有", "yes"] : late ? ["沒有", "no"] : ["還沒", ""]);
  const list = (who, name) => {
    const frame = who === "P" ? "PRODUCER_DONE" : "CONSUMER_DONE", gone = step[`gone${who}`], rows = [];
    rows.push(row("說過做完了嗎", ...answer(said(frame), who === "P" ? dead : gone !== null), step.frame === frame));
    if (who === "P") rows.push(row("連線", step.eof ? "斷了" : "還在", "", Boolean(step.eof) !== Boolean(before?.eof)));
    rows.push(row("怎麼結束的", gone === null ? "還不知道" : leftWith(gone), gone === null ? "" : gone === "0" ? "yes" : "no", before && before[`gone${who}`] !== gone));
    return make("div", who, make("h3", "", name), make("ul", "", ...rows));
  };
  const result = make("p", `result ${step.result === "OK" ? "yes" : step.result ? "no" : ""}`, "這一輪 ", make("b", "", step.result ?? "還不能說"));
  const controller = make("section", "controller", make("h2", "", "Controller 手上的清單"), make("div", "lists", list("P", "Producer"), list("C", "Consumer")), focus(result, step.what === "result"));
  const memory = make("section", "memory", make("h2", "", "共用記憶體"),
    make("div", "numbers", number("state", step.state, before && before.state !== step.state), number("tail 放了", step.tail, before && before.tail !== step.tail), number("head 讀了", step.head, before && before.head !== step.head)));
  return [memory, controller];
}

function sayEnding(step, before, run) {
  const clean = run === "clean";
  switch (step.what) {
    case "": return clean ? ["從頭再走一次，這次沒有人被殺。"] : ["三個程式都在跑。"];
    case "tail": return !clean && step.tail === 2 ? ["放完第 2 筆，Producer 就被殺了。"] : [`Producer 放了第 ${step.tail} 筆。`];
    case "head": return step.head === 1 ? ["Consumer 讀完第 1 筆。", "這裡故意讓它讀得特別慢，先後才看得清楚。"]
      : step.head === step.tail ? ["最後一筆也讀完了。", "沒有新的，state 又是 DRAINING，Consumer 知道可以停了。"] : [`Consumer 繼續讀，第 ${step.head} 筆。`, "Producer 已經不在了。資料放在共用記憶體裡，不會跟著不見。"];
    case "frame": return step.frame === "PRODUCER_DONE" ? ["Producer 說「我做完了」。", `意思是不會再放。這時還有 ${step.tail - step.head} 筆沒有人讀。`] : ["Consumer 也說「我做完了」。"];
    case "state": return { DRAINING: ["Controller 說，剩下的讀完就停。", "它把 state 改成 DRAINING，意思是不會有新的了。"], STOPPED: ["還不能說成功，Consumer 還沒離開。", "Controller 把 state 改成 STOPPED，接著等 Consumer 的結束碼。"],
      ABORTED: ["Controller 叫停，這一輪作廢。", "它把 state 改成 ABORTED，再把可能在睡的都叫醒，讓活著的那一邊也停下來。"] }[step.state];
    case "eof": return clean ? ["連線斷了，它先說過做完了。", "所以這次斷線是正常的。"] : ["連線斷了，它沒說過做完了。", "程式不管怎麼死，Linux 都會把它的連線關掉。還沒說「做完了」就斷，一定是出事。"];
    case "goneP": return step.goneP === "0" ? ["Linux 說，Producer 的結束碼是 0。", "說完做完了才當掉，也有可能。看到 0 才算真的收好。"] : ["Linux 說，Producer 是被殺掉的。"];
    case "goneC": return step.goneC === "0" ? ["Consumer 的結束碼也是 0。"] : ["Consumer 也停手離開。", "它看到 ABORTED，用結束碼 2 離開，第 2 筆沒有讀。"];
    default: return step.result === "OK" ? ["每一項都對，Controller 才說 OK。"] : ["Controller 說，這一輪不算數。", "當掉的這一輪不修補，也不猜哪一筆送到了。要繼續就開新的一輪。"];
  }
}

// ---- 最後把兩邊放在一起 ----

const seen = (steps, action) => steps.findIndex((step) => step.action.startsWith(action));
const valueIn = (step) => /=(\d+)/.exec(step.action)[1];

// 每一列是一件事，錯的在左，對的在右；key 是差最多的那一列
export const chapters = {
  1: {
    short: "都看到舊的", title: "兩邊都寫了，兩邊都看到舊的",
    intro: "佇列滿了。Producer 想睡，Consumer 剛好要還一格。",
    runs: { plain: "一般寫法", seqcst: "seq_cst" },
    draw: drawBuffers,
    say: (step, before, run) => Object.entries(run === "plain" ? buffered : direct).find(([name]) => (name ? step.action.startsWith(name) : !step.action))[1],
    both: ({ plain, seqcst }) => {
      const head = seen(plain, "P.wait.load head"), waiters = seen(plain, "C.load nf_waiters");
      return { say: [`差在第 ${head + 1}、${waiters + 1} 步，兩邊都看到舊的。`, "一般寫法用 release 和 acquire，管不到「先寫自己的，再讀對方的」這種先後。",
        `2026-12-26 在一台 x86 筆電上照一般寫法跑一百萬回合，有 3 萬到 7 萬次兩邊都讀到舊的，換成 seq_cst 是 0 次。專案的模型也把這個大小的佇列能走到的 ${seqcst.at(-1).explored.toLocaleString("en")} 種狀態看過，沒有一種會睡著叫不醒。代價是每次都要等 store buffer 清空。`],
      rows: [{ what: "Producer 看到 head", wrong: valueIn(plain[head]), right: valueIn(seqcst[seen(seqcst, "P.wait.load head")]), key: true },
        { what: "Consumer 看到 waiters", wrong: valueIn(plain[waiters]), right: valueIn(seqcst[seen(seqcst, "C.load nf_waiters")]), key: true },
        { what: "最後", wrong: plain.at(-1).asleep ? "睡著，沒人叫" : "沒有睡", right: seqcst.at(-1).asleep ? "睡著，沒人叫" : "沒有睡" }] };
    },
    origin: "每一步都是專案的模型檢查程式走出來的。",
  },
  2: {
    short: "還沒交出去", title: "寫好了，對方還看不到",
    intro: "佇列有兩格。Producer 想放三筆，寫好幾筆再一起交。",
    runs: { wait: "沒交就等", flush: "先交再等" },
    draw: drawQueue, say: sayQueue,
    both: ({ wait, flush }) => {
      const take = (steps) => steps.find(({ call }) => call === "ipc_recv_peek");
      return { say: ["差在去等以前，有沒有先交。", "Consumer 也一樣，讀完的格子要先還，才可以去等。引擎把這一步寫在等待函式裡，不用靠寫程式的人記得。"],
        rows: [{ what: "Consumer 來拿時的 tail", wrong: String(take(wait).tail), right: String(take(flush).tail), key: true },
          { what: "Consumer 拿到", wrong: take(wait).status === "OK" ? take(wait).slots[0] : "沒有東西", right: take(flush).status === "OK" ? take(flush).slots[0] : "沒有東西" },
          { what: "最後", wrong: wait.slice(-2).every(({ status }) => status === "WOULD_BLOCK") ? "兩邊都在等" : "繼續傳", right: flush.at(-1).status === "OK" ? "繼續傳" : "在等" }] };
    },
    origin: "每一步都是呼叫真的 C 引擎，再去讀那塊記憶體。程式是 c/tests/steps.c。",
  },
  4: {
    short: "真的結束了嗎", title: "怎樣才算真的結束",
    intro: "Producer 放三筆，Consumer 讀三筆。Controller 最後要說成不成功。",
    runs: { killed: "中途被殺", clean: "正常做完" },
    draw: drawEnding, say: sayEnding,
    both: ({ killed, clean }) => {
      const said = (steps) => (steps.some(({ frame }) => frame === "PRODUCER_DONE") ? "有" : "沒有"), cut = (steps) => (steps.at(-1).eof ? "斷了" : "還在");
      return { say: ["連線都斷了，差在有沒有說做完。", "說過做完了、連線斷了、結束碼是 0，是三件不同的事，少看一件都可能弄錯。"],
        rows: [{ what: "Producer 的連線", wrong: cut(killed), right: cut(clean) }, { what: "它說過做完了嗎", wrong: said(killed), right: said(clean), key: true },
          { what: "它怎麼結束的", wrong: leftWith(killed.at(-1).goneP), right: leftWith(clean.at(-1).goneP), key: true }, { what: "Controller 說", wrong: killed.at(-1).result, right: clean.at(-1).result }] };
    },
    origin: "三個程式真的跑過一次，另外用 strace 記下控制訊息和結束碼。",
  },
};
