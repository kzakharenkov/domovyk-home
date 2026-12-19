// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// ============================================================
// Мова сторінок контролера.
//
// Ключ перекладу — сам український текст: сторінки написані українською, для іншої мови —
// словник i18n/<мова>.json («український текст» → переклад). Українською словник не
// вантажиться взагалі. Перекладається текст, placeholder/title/alt і все, що сторінка
// домальовує пізніше (MutationObserver). Шаблони з {n} — для рядків із числами:
//   "Немає вільних слотів: потрібно {need}, вільно {free}" → "No free slots: need {need}, free {free}"
// Не перекладати (назви, які ввів користувач): атрибут data-i18n-skip на елементі або предку.
//
// Мова: вибір у цьому браузері (localStorage) → налаштування контролера (/api/info → lang) → uk.
// Перемикач UA / EN — у шапці кожної сторінки (додається сам).
// ============================================================

// Повтор GET-запитів на 503. Контролер відповідає 503, коли на мить бракує пам'яті (LOW_MEMORY — поки
// віддаються файли сторінки) або черга зайнята (BUSY); через секунду-дві той самий запит проходить.
// Без повтору сторінка ламалась на першому ж r.json() і показувалась порожньою (застосунки, 2026-12-06).
// Файл підключають усі сторінки першим — тож повтор діє скрізь. POST тощо не повторюємо.
(function () {
  if (!window.fetch || window.fetch.retry503) return;
  var orig = window.fetch.bind(window);
  var DELAYS = [500, 1000, 2000, 3000];   // разом до 6,5 с
  var f = function (input, init) {
    var method = (init && init.method) || (input && input.method) || "GET";
    if (String(method).toUpperCase() !== "GET") return orig(input, init);
    var i = 0;
    var attempt = function () {
      return orig(input, init).then(function (r) {
        if (r.status !== 503 || i >= DELAYS.length) return r;
        return new Promise(function (res) { setTimeout(res, DELAYS[i++]); }).then(attempt);
      });
    };
    return attempt();
  };
  f.retry503 = true;
  window.fetch = f;
})();

// Підтвердження у стилі сторінок замість системного confirm() (видалення застосунку, пристрою тощо).
// uiConfirm(текст, напис кнопки, заголовок) → Promise<true|false>. Стилі — .modal-backdrop / .modal у common.css;
// тексти перекладає MutationObserver нижче, як і решту сторінки. Esc або клік повз вікно — «ні»
window.uiConfirm = function (text, okText, title) {
  return new Promise(function (resolve) {
    var bd = document.createElement("div");
    bd.className = "modal-backdrop show";
    bd.innerHTML = '<div class="modal" role="dialog" aria-modal="true"><h3></h3><p></p>' +
      '<div class="modal-actions"><button type="button" class="btn btn-secondary">Скасувати</button>' +
      '<button type="button" class="btn btn-danger"></button></div></div>';
    bd.querySelector("h3").textContent = title || "Підтвердіть";
    bd.querySelector("p").textContent = text;
    var btns = bd.querySelectorAll("button");
    btns[1].textContent = okText || "Видалити";
    var done = false;
    var close = function (v) {
      if (done) return;
      done = true;
      document.removeEventListener("keydown", key);
      bd.remove();
      resolve(v);
    };
    var key = function (e) { if (e.key === "Escape") close(false); };   // Enter — кнопка у фокусі
    btns[0].onclick = function () { close(false); };
    btns[1].onclick = function () { close(true); };
    bd.addEventListener("click", function (e) { if (e.target === bd) close(false); });
    document.addEventListener("keydown", key);
    document.body.appendChild(bd);
    btns[0].focus();   // за замовчуванням — «Скасувати»: випадковий Enter нічого не видаляє
  });
};

(function () {
  var STORE = "domovyk-lang";
  var LANGS = ["uk", "en"];
  var lang = "uk";
  var exact = {};
  var patterns = [];        // [regexp, переклад з {імена}, [імена]]
  var ready;

  var local = null;
  try { local = localStorage.getItem(STORE); } catch (e) {}

  // поки словник не прийшов — сторінку не показуємо (без мигання українських слів)
  if (local && local !== "uk") document.documentElement.classList.add("i18n-wait");
  var st = document.createElement("style");
  st.textContent = "html.i18n-wait body{visibility:hidden}" +
    // кнопки під палець: не менше 44 пікселів заввишки (рекомендація для сенсорних екранів)
    ".i18n-switch{margin-left:auto;display:inline-flex;gap:4px;font-size:16px;font-weight:600;flex:none}" +
    ".i18n-switch button{background:transparent;border:1px solid rgba(255,255,255,.55);color:inherit;" +
    "min-width:48px;min-height:44px;padding:0 12px;border-radius:9px;cursor:pointer;font:inherit;line-height:1;" +
    "margin:0;width:auto;touch-action:manipulation}" +
    ".i18n-switch button[aria-pressed=true]{background:#fff;color:#00796b;border-color:#fff}" +
    // без шапки — у рядку з заголовком сторінки (data-i18n-slot), щоб не накривати дату
    ".i18n-switch.i18n-slot{color:#fff;background:rgba(0,0,0,.6);padding:4px;border-radius:12px}" +
    ".i18n-switch.i18n-float{position:fixed;top:6px;right:8px;z-index:9999;margin:0;color:#fff;" +
    "background:rgba(0,0,0,.6);padding:4px;border-radius:12px}" +
    ".i18n-switch.i18n-inline{float:right;font-size:14px}" +
    ".i18n-switch.i18n-inline button{border-color:rgba(0,0,0,.3);min-height:40px;min-width:44px}" +
    ".i18n-switch.i18n-inline button[aria-pressed=true]{background:#00796b;color:#fff;border-color:#00796b}";
  document.head.appendChild(st);

  function esc(s) { return s.replace(/[.*+?^$()|[\]\\]/g, "\\$&"); }

  function compile(dict) {
    exact = {}; patterns = [];
    Object.keys(dict).forEach(function (k) {
      if (k.charAt(0) === "_") return;
      if (k.indexOf("{") < 0) { exact[k] = dict[k]; return; }
      var names = [];
      var rx = "^" + k.split(/(\{\w+\})/).map(function (part) {
        var m = part.match(/^\{(\w+)\}$/);
        if (m) { names.push(m[1]); return "([\\s\\S]*?)"; }
        return esc(part);
      }).join("") + "$";
      patterns.push([new RegExp(rx), dict[k], names]);
    });
  }

  // Переклад одного рядка (з пробілами по краях — як у тексті сторінки)
  function tr(s) {
    if (lang === "uk" || !s) return s;
    var m = s.match(/^(\s*)([\s\S]*?)(\s*)$/);
    var core = m[2].replace(/\s+/g, " ");   // абзац у HTML буває розбитий на рядки — ключ словника в один рядок
    if (!core || !/[А-ЯҐЄІЇа-яґєії]/.test(core)) return s;
    var out = exact[core];
    if (out === undefined) {
      for (var i = 0; i < patterns.length; i++) {
        var p = patterns[i], r = core.match(p[0]);
        if (!r) continue;
        out = p[1];
        p[2].forEach(function (name, j) { out = out.split("{" + name + "}").join(tr(r[j + 1])); });
        break;
      }
    }
    return out === undefined ? s : m[1] + out + m[3];
  }
  // для значень полів вводу (їх MutationObserver не бачить), напр. назва іконки у вікні вибору
  window.i18nTr = tr;

  var ATTRS =["placeholder", "title", "alt", "aria-label", "label"];

  function skip(el) { return el && el.closest && el.closest("[data-i18n-skip],script,style,textarea,code,pre"); }

  function apply(root) {
    if (lang === "uk" || !root) return;
    if (root.nodeType === 3) {
      if (!skip(root.parentElement)) { var v = tr(root.nodeValue); if (v !== root.nodeValue) root.nodeValue = v; }
      return;
    }
    if (root.nodeType !== 1 || skip(root)) return;
    var w = document.createTreeWalker(root, NodeFilter.SHOW_TEXT, null);
    var n, list = [];
    while ((n = w.nextNode())) list.push(n);
    list.forEach(function (t) {
      if (skip(t.parentElement)) return;
      var v = tr(t.nodeValue);
      if (v !== t.nodeValue) t.nodeValue = v;
    });
    var els = [root].concat(Array.prototype.slice.call(root.querySelectorAll("*")));
    els.forEach(function (el) {
      if (skip(el)) return;
      ATTRS.forEach(function (a) {
        if (el.hasAttribute && el.hasAttribute(a)) {
          var v = el.getAttribute(a), t2 = tr(v);
          if (t2 !== v) el.setAttribute(a, t2);
        }
      });
      if (el.tagName === "INPUT" && /^(button|submit)$/i.test(el.type)) {
        var v2 = tr(el.value); if (v2 !== el.value) el.value = v2;
      }
    });
  }

  function fillSwitch(box) {
    box.setAttribute("data-i18n-skip", "");
    LANGS.forEach(function (l) {
      var b = document.createElement("button");
      b.type = "button";
      b.textContent = l === "uk" ? "UA" : "EN";
      b.setAttribute("aria-pressed", String(l === lang));
      b.onclick = function () { setLang(l); };
      box.appendChild(b);
    });
  }

  function addSwitch() {
    // окремі перемикачі там, де шапку закриває вікно (майстер першого входу): <span data-i18n-switch>
    Array.prototype.forEach.call(document.querySelectorAll("[data-i18n-switch]"), function (box) {
      if (box.firstChild) return;
      box.className = "i18n-switch i18n-inline";
      fillSwitch(box);
    });
    if (document.querySelector(".i18n-switch:not(.i18n-inline)")) return;
    // у шапці сторінки; на головній — у рядку заголовка (data-i18n-slot); інакше — у правому верхньому куті
    var header = document.querySelector("header");
    var slot = header ? null : document.querySelector("[data-i18n-slot]");
    var box = document.createElement("span");
    box.className = header ? "i18n-switch" : slot ? "i18n-switch i18n-slot" : "i18n-switch i18n-float";
    fillSwitch(box);
    (header || slot || document.body).appendChild(box);
  }

  function setLang(l) {
    try { localStorage.setItem(STORE, l); } catch (e) {}
    location.reload();
  }

  function observe() {
    if (lang === "uk") return;
    new MutationObserver(function (muts) {
      muts.forEach(function (m) {
        if (m.type === "characterData") apply(m.target);
        else if (m.type === "attributes") apply(m.target);
        else m.addedNodes.forEach(apply);
      });
    }).observe(document.body, { childList: true, subtree: true, characterData: true,
                                attributes: true, attributeFilter: ATTRS });
  }

  function detect() {
    if (local && LANGS.indexOf(local) >= 0) return Promise.resolve(local);
    return fetch("/api/info").then(function (r) { return r.json(); })
      .then(function (j) { return LANGS.indexOf(j.lang) >= 0 ? j.lang : "uk"; })
      .catch(function () { return "uk"; });
  }

  ready = detect().then(function (l) {
    lang = l;
    document.documentElement.lang = lang;
    if (lang === "uk") return;
    return fetch("i18n/" + lang + ".json").then(function (r) { return r.json(); })
      .then(compile).catch(function () { lang = "uk"; });
  }).then(function () {
    var go = function () {
      apply(document.body);
      document.title = tr(document.title);
      addSwitch();
      observe();
      document.documentElement.classList.remove("i18n-wait");
    };
    if (document.readyState === "loading") document.addEventListener("DOMContentLoaded", go); else go();
  });

  // запасний вихід: що б не сталося — сторінку показати
  setTimeout(function () { document.documentElement.classList.remove("i18n-wait"); }, 3000);

  window.I18N = { t: tr, apply: apply, ready: ready, setLang: setLang, get lang() { return lang; } };
})();
