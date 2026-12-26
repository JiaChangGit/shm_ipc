// 畫面上的每一句話。狀態都從錄下來的資料來，這裡只負責用白話說。

export const names = { K: "廚房", W: "外場" };

export const scenes = {
  count: {
    title: "牌子上的數字錯了",
    goal: {
      bare: "架上有 5 份餐，牌子也寫 5。廚房要多放一份，外場要拿走一份，做完還是 5 份。找一個順序，讓牌子最後寫錯。",
      guarded: "牌子換成兩塊。「放過幾份」只有廚房會改，「拿走幾份」只有外場會改，相減就是架上有幾份。再找找看，還有沒有會錯的順序。",
    },
    steps: {
      put: "把一份餐放上架",
      take: "從架上拿走一份",
      look: { bare: "看牌子，記住數字", guarded: { K: "看「放過幾份」，記住數字", W: "看「拿走幾份」，記住數字" } },
      write: { bare: { K: "加一，寫回牌子", W: "減一，寫回牌子" }, guarded: "加一，寫回自己的牌子" },
    },
  },
  sleep: {
    title: "餐到了，人還在睡",
    goal: {
      bare: "架子是空的。外場看到沒有餐就去睡，廚房放好餐會喊一聲。找一個順序，讓外場一直睡，餐放在架上沒有人拿。",
      guarded: "多了一個有號碼的鈴，廚房喊人之前先把號碼加一。外場先記住號碼，再去看架子；要睡的時候請作業系統比一次，號碼變了就不睡。再找找看，還有沒有會睡過頭的順序。",
    },
    steps: {
      put: "把一份餐放上架",
      ring: "鈴的號碼加一",
      call: "喊一聲",
      mark: "記住鈴的號碼",
      look: "看架上有沒有餐",
      sleep: { bare: "沒有餐，去睡", guarded: "號碼沒變才去睡" },
      take: "拿走那一份",
    },
  },
  length: {
    title: "檢查過的單子被改了",
    goal: {
      bare: "單子寫著這一份有 4 顆水餃。外場的托盤只放得下 8 顆，所以搬之前會先看單子，超過 8 就不搬。托盤旁邊寫著桌號 No.7。找一個順序，讓水餃蓋掉桌號。",
      guarded: "外場先把單子上的數字抄到自己的紙上，檢查和搬都只看自己那張紙。再找找看，桌號還會不會被蓋掉。",
    },
    steps: {
      wrong: "單子打錯，變成 12",
      fix: "發現打錯，改回 4",
      copy: "把單子的數字抄到紙上",
      check: { bare: "看單子，超過 8 就不搬", guarded: "看自己的紙，超過 8 就不搬" },
      carry: { bare: "再看一次單子，照著搬", guarded: "照自己的紙搬" },
    },
  },
};

export const label = (scene, version, who, step) => {
  let text = scenes[scene].steps[step];
  if (typeof text === "object") text = text[version];
  return typeof text === "object" ? text[who] : text;
};

const dishes = (state) => state.dish.reduce((sum, one) => sum + one, 0);

// 剛才那一步發生了什麼。before、after 是那一步前後錄到的記憶體。
export function happened(scene, version, who, step, before, after) {
  const bare = version === "bare", note = after[who].note;
  switch (`${scene} ${step}`) {
    case "count put": return bare ? `廚房放上一份，架上有 ${dishes(after)} 份。牌子還沒改。` : `廚房放上一份，架上有 ${dishes(after)} 份。`;
    case "count take": return bare ? `外場拿走一份，架上有 ${dishes(after)} 份。牌子還沒改。` : `外場拿走一份，架上有 ${dishes(after)} 份。`;
    case "count look": return `${names[who]}看到 ${note}，記在自己這邊。${bare ? "之後別人改了牌子，它不會知道。" : "這塊牌子沒有別人會改。"}`;
    case "count write":
      if (!bare) return `${names[who]}把 ${note} 加一，寫回 ${note + 1}。`;
      return before.count === note
        ? `${names[who]}把記住的 ${note} ${who === "K" ? "加" : "減"}一，牌子寫成 ${after.count}。`
        : `${names[who]}還以為牌子是 ${note}，寫成 ${after.count}。剛才別人寫的 ${before.count} 被蓋掉了。`;
    case "sleep put": return after.W.at === "asleep" ? "廚房把餐放上架。外場在睡，看不到。" : "廚房把餐放上架。";
    case "sleep ring": return `廚房把鈴的號碼改成 ${after.bell}。`;
    case "sleep call": return after.woke === 1 ? "廚房喊了一聲，外場醒了，從頭再看一次。" : "廚房喊了一聲。這時沒有人在睡，喊聲過去就沒了。";
    case "sleep mark": return `外場記住鈴的號碼是 ${note}。`;
    case "sleep look": return after.W.at === "take" ? "外場看到架上有餐。" : "外場看到架子是空的，準備去睡。";
    case "sleep sleep":
      if (after.W.at === "asleep") return dishes(after) ? "外場睡著了。它不知道餐已經在架上。" : "外場睡著了，等廚房喊它。";
      return `作業系統比對號碼，外場記的是 ${note}，現在是 ${after.bell}。變了，所以不讓它睡，叫它從頭再看一次。`;
    case "sleep take": return "外場把餐拿走了。";
    case "length wrong": return "廚房打錯字，單子上變成 12 顆。";
    case "length fix": return "廚房發現打錯，把單子改回 4 顆。";
    case "length copy": return `外場把 ${note} 抄到自己的紙上。之後單子怎麼改，紙上都是 ${note}。`;
    case "length check": {
      const seen = bare ? before.pieces : note;
      return after.W.at === "done" ? `外場看到 ${seen}，托盤放不下，這一份不搬。` : `外場看到 ${seen}，沒有超過 8，可以搬。`;
    }
    case "length carry": {
      const count = [...after.own].filter((one) => one === "*").length;
      if (count > 8) return "外場又看了一次單子，這次是 12，就搬了 12 顆。後面 4 顆放到托盤外面，把桌號蓋掉了。";
      return bare ? `外場又看了一次單子，是 ${count}，搬了 ${count} 顆。` : `外場照紙上的 ${count}，搬了 ${count} 顆。`;
    }
  }
  return "";
}

// 走到底以後的結論。wrong 是這次有沒有出錯。
export function ending(scene, version, wrong, state, { orders, wrong: list }) {
  const chance = `這一題全部有 ${orders} 種走法，其中 ${list.length} 種會出錯。`;
  if (version === "guarded") return {
    count: ["牌子是對的", `每塊牌子只有一個人會寫，不會互相蓋掉。全部 ${orders} 種走法都對。`, "shm_ipc 就是這樣做的，兩個程式各寫各的數字，連等都不用等。"],
    sleep: ["餐有人拿", `放好餐一定會先改號碼，外場帶著舊號碼就睡不著。全部 ${orders} 種走法都對。`, "比號碼和睡著，作業系統當成一個動作做，中間插不進別人。Linux 的這個功能叫 futex，shm_ipc 用它來等對方。"],
    length: [state.own.startsWith("*") ? "桌號還在" : "桌號還在，這一份沒有搬", `檢查的和搬的是同一個數字，單子再怎麼改都沒關係。全部 ${orders} 種走法都對。`, "shm_ipc 接上別人給的記憶體時，每個數字只讀一次，抄下來檢查，之後只用抄下來的。"],
  }[scene];
  if (!wrong) return ["這次剛好沒事", chance, scene === "sleep" ? "只有一種會錯，所以平常很難碰到，碰到了又很難再弄出來一次。" : "結果對不對，要看誰剛好先走。"];
  return {
    count: [`架上有 ${dishes(state)} 份，牌子寫 ${state.count}`, state.count > dishes(state) ? "下一個人會去拿一份不存在的餐。" : "有一份餐會一直留在架上，沒有人知道。", `兩邊都看到 5，後寫的蓋掉先寫的。${chance}像這樣，對不對要看誰剛好先走，就叫 race condition。`],
    sleep: ["餐在架上，外場一直睡", "廚房已經喊過了，不會再喊。畫面上看起來就是程式卡住，也沒有錯誤訊息。", `外場看完架子、還沒睡著的那一小段時間，喊聲剛好過去。${chance}這種錯叫 lost wakeup，意思是喊的那一聲沒有人聽到。`],
    length: ["桌號被水餃蓋掉了", "外場檢查的時候是 4，搬的時候是 12。這一份該送去哪一桌，沒有人知道了。", `檢查沒有寫錯，只是後來又看了一次單子。${chance}這種錯叫 double fetch，意思是同一個數字讀了兩次。`],
  }[scene];
}
