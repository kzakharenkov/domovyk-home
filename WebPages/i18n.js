// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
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
    ".i18n-switch{margin-left:auto;display:inline-flex;gap:2px;font-size:13px}" +
    ".i18n-switch button{background:transparent;border:1px solid rgba(255,255,255,.45);color:inherit;" +
    "padding:2px 7px;border-radius:6px;cursor:pointer;font:inherit;line-height:1.4;margin:0}" +
    ".i18n-switch button[aria-pressed=true]{background:rgba(255,255,255,.25)}" +
    ".i18n-switch.i18n-float{position:fixed;top:8px;right:10px;z-index:9999;margin:0;color:#fff;" +
    "background:rgba(0,0,0,.55);padding:3px;border-radius:8px}";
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
    var core = m[2];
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

  var ATTRS = ["placeholder", "title", "alt", "aria-label"];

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

  function addSwitch() {
    if (document.querySelector(".i18n-switch")) return;
    // у шапці сторінки; де шапки немає (головна) — у правому верхньому куті
    var header = document.querySelector("header");
    var box = document.createElement("span");
    box.className = header ? "i18n-switch" : "i18n-switch i18n-float";
    box.setAttribute("data-i18n-skip", "");
    LANGS.forEach(function (l) {
      var b = document.createElement("button");
      b.type = "button";
      b.textContent = l === "uk" ? "UA" : "EN";
      b.setAttribute("aria-pressed", String(l === lang));
      b.onclick = function () { setLang(l); };
      box.appendChild(b);
    });
    (header || document.body).appendChild(box);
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
