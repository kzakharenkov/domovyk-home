// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// ============================================================
// Вибір іконки застосунку (application.html), рішення 2026-12-11 (docs/PROJECT-STATE.md).
//
// Іконки — Font Awesome Free solid з самої карти (fa.css + fa-solid.woff2), без інтернету.
// Вкладка «Мої» — набір, який бачать усі пристрої: /api/icons ↔ /icons.json на контролері; файлу немає —
// типовий набір DEF. Вкладка «Усі» — уся бібліотека (~1390), пошук англійською за назвами,
// псевдонімами й пошуковими словами FA; fa-search.js (~100 КБ) вантажиться лише при її відкритті.
// Іконку з «Усіх» можна додати до «Моїх» зі своєю назвою, у «Змінити набір» — перейменувати чи прибрати.
// Прибрана з «Моїх» іконка лишається в застосунку (вона є в шрифті); коло — лише для класу поза шрифтом.
//
//   IconPicker.open("fa-cat", cls => …)  — cls з префіксом "fa-"
//   IconPicker.known("fa-cat")           — чи є клас у шрифті
// Назви типового набору — українською, англійською їх перекладає i18n.js (словник i18n/en.json).
// ============================================================
(function () {
  const DEF = [
    ['fire', 'Вогонь, котел'], ['temperature-half', 'Температура'], ['fire-burner', 'Плита'], ['snowflake', 'Холод, кондиціонер'],
    ['fan', 'Вентилятор'], ['wind', 'Вітер, витяжка'], ['faucet', 'Кран, полив'], ['droplet', 'Вода'], ['shower', 'Душ, бойлер'],
    ['bath', 'Ванна'], ['toilet', 'Унітаз'], ['water', 'Затоплення'], ['lightbulb', 'Світло'], ['sun', 'День, сонце'], ['moon', 'Ніч'],
    ['plug', 'Розетка'], ['bolt', 'Електрика'], ['solar-panel', 'Сонячна панель'], ['car-battery', 'Акумулятор'],
    ['battery-three-quarters', 'Батарея'], ['charging-station', 'Зарядна станція'], ['power-off', 'Живлення'], ['tachometer-alt', 'Лічильник'],
    ['tv', 'Телевізор'], ['wifi', 'Мережа'], ['microchip', 'Пристрій'], ['blender', 'Кухонний прилад'], ['mug-hot', 'Чайник, кава'],
    ['shirt', 'Пральна машина'], ['soap', 'Посудомийка'], ['car', 'Автомобіль'], ['motorcycle', 'Мотоцикл'], ['bicycle', 'Велосипед'],
    ['seedling', 'Розсада'], ['leaf', 'Рослини'], ['carrot', 'Город'], ['tree', 'Сад'], ['house', 'Дім'], ['door-open', 'Двері'],
    ['warehouse', 'Гараж, склад'], ['cat', 'Кіт'], ['dog', 'Собака'], ['fish', 'Акваріум'], ['paw', 'Тварини'], ['lock', 'Замок'],
    ['shield-halved', 'Охорона'], ['bell', 'Дзвінок, тривога'], ['video', 'Камера'], ['eye', 'Спостереження'], ['clock', 'Таймер'],
    ['tag', 'Мітка'], ['prescription-bottle', 'Ліки'], ['box', 'Інше']
  ];
  const MAX_MINE = 300;          // /api/icons приймає до 16 КБ

  const esc = s => String(s).replace(/[&<>"']/g, m => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[m]));
  const human = c => c.replace(/-/g, ' ').replace(/^./, m => m.toUpperCase());
  const tr = s => (window.i18nTr ? window.i18nTr(s) : s);
  const bare = c => String(c || '').replace(/^fa-/, '');

  // Чи є клас у шрифті — за стилем ::before, без переліку іконок
  const knownCache = {};
  function known(cls) {
    const c = bare(cls);
    if (!/^[a-z0-9-]+$/.test(c)) return false;
    if (c in knownCache) return knownCache[c];
    const i = document.createElement('i');
    i.className = 'fa-solid fa-' + c;
    i.style.cssText = 'position:absolute;visibility:hidden';
    document.body.appendChild(i);
    const v = getComputedStyle(i, '::before').content;
    i.remove();
    return (knownCache[c] = !!v && v !== 'none' && v !== 'normal' && v !== '""');
  }

  // ---- «Мої»: [{c, n}] ----
  let mine = null;
  let loadP = null;
  function loadMine() {
    if (mine) return Promise.resolve(mine);
    if (!loadP) loadP = fetch('/api/icons').then(r => (r.ok ? r.json() : null)).catch(() => null).then(j => {
      const list = j && Array.isArray(j.icons) ? j.icons.filter(x => x && typeof x.c === 'string' && /^[a-z0-9-]+$/.test(x.c)) : null;
      mine = list && list.length ? list.map(x => ({ c: x.c, n: typeof x.n === 'string' ? x.n : '' })) : DEF.map(([c, n]) => ({ c, n }));
      return mine;
    });
    return loadP;
  }
  async function saveMine() {
    try {
      const r = await fetch('/api/icons', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ icons: mine }) });
      return r.ok;
    } catch (e) { return false; }
  }

  // ---- «Усі»: fa-search.js → window.FA_ICONS = [[назва, псевдоніми, слова], …] ----
  let lib = null, alias = {};
  let libP = null;
  function loadLib() {
    if (lib) return Promise.resolve(lib);
    if (!libP) libP = new Promise(res => {
      const s = document.createElement('script');
      s.src = 'fa-search.js';
      s.onload = () => {
        lib = (window.FA_ICONS || []).map(([c, a, w]) => ({ c, a, s: (c.replace(/-/g, ' ') + ' ' + a + ' ' + w).toLowerCase() }));
        lib.forEach(x => x.a && x.a.split(' ').forEach(n => { alias[n] = x.c; }));
        res(lib);
      };
      s.onerror = () => { libP = null; res(null); };
      document.head.appendChild(s);
    });
    return libP;
  }
  const canon = c => alias[c] || c;
  const findMine = c => mine.find(x => canon(x.c) === canon(c));
  const nameOf = x => (x.n ? tr(x.n) : human(x.c));

  const CSS = `
.ip-bd{position:fixed;inset:0;background:rgba(0,0,0,.45);display:flex;align-items:center;justify-content:center;z-index:300;padding:12px}
.ip-m{position:relative;background:#fff;border-radius:12px;padding:18px;width:100%;max-width:460px;height:min(640px,92vh);height:min(640px,92dvh);display:flex;flex-direction:column;animation:modalIn .18s ease;color:#333}
.ip-m h3{margin:0 0 12px;color:#009688;font-size:18px}
.ip-x{position:absolute;top:8px;right:10px;background:none;border:0;font-size:22px;color:#667;cursor:pointer;padding:4px 8px;width:auto}
.ip-tabs{display:flex;gap:6px;margin-bottom:10px}
.ip-tabs button{flex:1;min-height:40px;border:1px solid #dde2e5;border-radius:8px;background:#fff;color:#333;cursor:pointer;font:inherit;margin:0}
.ip-tabs button span{color:#66707a;font-size:13px;margin-left:4px}
.ip-tabs button.on{background:#e0f2f1;border-color:#009688;color:#00796b;font-weight:600}
.ip-srch{position:relative;margin-bottom:8px}
.ip-srch i{position:absolute;left:12px;top:50%;transform:translateY(-50%);color:#66707a;font-size:14px}
.ip-srch input{width:100%;font-size:16px;padding:9px 10px 9px 34px;border:1px solid #dde2e5;border-radius:8px;margin:0}
.ip-srch input:focus{outline:none;border-color:#009688}
.ip-tools{display:flex;justify-content:space-between;align-items:center;gap:8px;min-height:30px;margin-bottom:6px;font-size:14px;color:#66707a}
.ip-link{background:none;border:0;color:#00796b;cursor:pointer;padding:4px 0;font-size:14px;width:auto;margin:0}
.ip-link.red{color:#c62828}
.ip-scroll{flex:1;min-height:0;overflow-y:auto;margin:0 -4px;padding:6px 6px 2px}
.ip-grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(52px,1fr));gap:8px}
.ip-grid button{position:relative;aspect-ratio:1;border:1px solid #dde2e5;border-radius:10px;background:#fff;color:#1d2327;font-size:21px;cursor:pointer;display:grid;place-items:center;touch-action:manipulation;padding:0;margin:0;width:auto}
.ip-grid button:hover,.ip-grid button:focus-visible{border-color:#009688;color:#009688;outline:none}
.ip-grid button.on{background:#009688;border-color:#009688;color:#fff}
.ip-grid button.sel{box-shadow:0 0 0 2px #009688 inset;color:#009688}
.ip-grid button.on.sel{color:#fff;box-shadow:0 0 0 3px #fff inset}
.ip-grid .st{position:absolute;top:2px;right:4px;font-size:10px;color:#e0a100}
.ip-edit .ip-grid button::after{content:"×";position:absolute;top:-6px;right:-6px;width:20px;height:20px;border-radius:50%;background:#c62828;color:#fff;font-size:15px;line-height:19px;text-align:center}
.ip-empty{color:#66707a;text-align:center;padding:28px 8px;font-size:15px;grid-column:1/-1}
.ip-bar{border-top:1px solid #dde2e5;margin-top:10px;padding-top:12px;min-height:64px}
.ip-cap{text-align:center;color:#66707a;font-size:15px;padding-top:8px}
.ip-cap b{color:#1d2327}
.ip-cap.err{color:#c62828}
.ip-det{display:flex;gap:12px;align-items:center}
.ip-big{width:52px;height:52px;border-radius:10px;background:#e0f2f1;color:#009688;display:grid;place-items:center;font-size:24px;flex:none}
.ip-txt{flex:1;min-width:0}
.ip-txt b{display:block}
.ip-txt code{font-size:13px;color:#66707a;overflow-wrap:anywhere}
.ip-txt label{font-size:13px;color:#66707a}
.ip-txt input{width:100%;font-size:16px;padding:7px 9px;border:1px solid #dde2e5;border-radius:8px;margin:2px 0 0}
.ip-acts{display:flex;flex-wrap:wrap;gap:8px;margin-top:10px;justify-content:flex-end}
.ip-btn{min-height:40px;padding:0 14px;border-radius:8px;border:1px solid #dde2e5;background:#fff;color:#333;cursor:pointer;font:inherit;width:auto;margin:0}
.ip-btn.pri{background:#009688;border-color:#009688;color:#fff}
.ip-btn.star i{color:#e0a100}
.ip-btn.red{color:#c62828;border-color:#efc4c4}
@media(max-width:480px){.ip-bd{padding:0;align-items:flex-end}.ip-m{border-radius:12px 12px 0 0;height:94vh;height:94dvh;max-width:none;padding-bottom:max(18px,env(safe-area-inset-bottom))}}
@media(prefers-reduced-motion:reduce){.ip-m{animation:none}}`;
  let cssDone = false;

  async function open(current, onPick) {
    if (!cssDone) { const st = document.createElement('style'); st.textContent = CSS; document.head.appendChild(st); cssDone = true; }
    await loadMine();
    const cur = bare(current);
    let tab = 'mine', editing = false, sel = '', q = '', undo = null, adding = false, msg = '';

    const bd = document.createElement('div');
    bd.className = 'ip-bd';
    bd.innerHTML = `<div class="ip-m" role="dialog" aria-modal="true" aria-label="Іконка застосунку">
      <button type="button" class="ip-x" aria-label="Закрити">×</button><h3>Іконка застосунку</h3>
      <div class="ip-tabs" role="tablist"><button type="button" data-tab="mine" role="tab">Мої<span></span></button><button type="button" data-tab="all" role="tab">Усі<span></span></button></div>
      <div class="ip-srch"><i class="fa-solid fa-magnifying-glass"></i><input type="search" autocomplete="off" placeholder="Пошук"></div>
      <div class="ip-tools"></div>
      <div class="ip-scroll"><div class="ip-grid"></div></div>
      <div class="ip-bar"></div></div>`;
    const $ = s => bd.querySelector(s);
    const modal = $('.ip-m'), grid = $('.ip-grid'), bar = $('.ip-bar'), tools = $('.ip-tools'), inp = $('.ip-srch input');
    const tabs = bd.querySelectorAll('.ip-tabs button');

    const list = () => {
      const s = q.trim().toLowerCase();
      if (tab === 'mine') return mine.filter(x => !s || [nameOf(x), x.n, x.c].some(v => v && v.toLowerCase().includes(s))).map(x => x.c);
      if (!lib) return [];
      return (s ? lib.filter(x => x.s.includes(s)) : lib).map(x => x.c);
    };
    function draw() {
      tabs[0].querySelector('span').textContent = mine.length;
      tabs[1].querySelector('span').textContent = lib ? lib.length : '';
      tabs.forEach(b => { b.classList.toggle('on', b.dataset.tab === tab); b.setAttribute('aria-selected', b.dataset.tab === tab); });
      inp.placeholder = tab === 'all' ? 'Пошук англійською: car, water, lamp…' : 'Пошук';
      modal.classList.toggle('ip-edit', editing && tab === 'mine');
      tools.innerHTML = tab === 'mine'
        ? (editing
          ? `<span>Натисніть іконку, щоб перейменувати чи прибрати</span><span><button type="button" class="ip-link red" data-a="reset">Типовий набір</button> · <button type="button" class="ip-link" data-a="edit">Готово</button></span>`
          : `<span></span><button type="button" class="ip-link" data-a="edit"><i class="fa-solid fa-pen"></i> Змінити набір</button>`)
        : `<span>${lib ? '' : 'Завантажую бібліотеку…'}</span>`;
      const L = list();
      if (!L.length) {
        const toAll = tab === 'mine' && q ? '<br><button type="button" class="ip-link" data-a="toall">Шукати в усіх →</button>' : '';
        grid.innerHTML = tab === 'all' && !lib ? '' : '<div class="ip-empty"><span>Нічого не знайдено</span>' + toAll + '</div>';
      } else {
        grid.innerHTML = L.map(c => {
          const x = findMine(c), label = x ? nameOf(x) : human(c), k = canon(c);
          const cls = (k === canon(cur) ? 'on ' : '') + (k === sel ? 'sel' : '');
          return `<button type="button" data-c="${esc(c)}" title="${esc(label)}" aria-label="${esc(label)}" class="${cls}" data-i18n-skip><i class="fa-solid fa-${esc(c)}"></i>${tab === 'all' && x ? '<span class="st"><i class="fa-solid fa-star"></i></span>' : ''}</button>`;
        }).join('');
      }
      drawBar();
    }
    const cap = (text, bold) => { bar.innerHTML = bold ? '<div class="ip-cap" data-i18n-skip><b></b></div>' : '<div class="ip-cap"></div>'; (bar.querySelector('b') || bar.firstChild).textContent = text; };
    function drawBar(hover) {
      if (msg) { bar.innerHTML = '<div class="ip-cap err"></div>'; bar.firstChild.textContent = msg; return; }
      if (undo) { bar.innerHTML = `<div class="ip-cap"><span></span> <button type="button" class="ip-link" data-a="undo">Повернути</button></div>`; bar.querySelector('span').textContent = undo.text; return; }
      const h = hover && hover !== sel ? hover : '';
      if (h || !sel) {
        if (!h) return cap(tr('Наведіть або затримайте палець — побачите назву'));
        const x = findMine(h);
        return cap(x ? nameOf(x) : human(h), true);
      }
      const x = findMine(sel), big = `<span class="ip-big"><i class="fa-solid fa-${esc(sel)}"></i></span>`;
      if (tab === 'mine' || adding) {          // перейменувати / прибрати або назва нової іконки
        bar.innerHTML = `<div class="ip-det">${big}<div class="ip-txt"><label for="ipName">Назва в наборі</label><input id="ipName" maxlength="40"></div></div>` +
          (adding
            ? `<div class="ip-acts"><button type="button" class="ip-btn" data-a="desel">Скасувати</button><button type="button" class="ip-btn pri" data-a="addok"><i class="fa-solid fa-star"></i> Додати</button></div>`
            : `<div class="ip-acts"><button type="button" class="ip-btn red" data-a="remove"><i class="fa-solid fa-trash-can"></i> Прибрати з моїх</button><button type="button" class="ip-btn pri" data-a="rename">Готово</button></div>`);
        const ni = bar.querySelector('#ipName');
        ni.value = adding ? human(sel) : (x ? nameOf(x) : '');
        ni.addEventListener('keydown', e => { if (e.key === 'Enter') act(adding ? 'addok' : 'rename'); });
        if (adding) { ni.focus(); ni.select(); }
        return;
      }
      bar.innerHTML = `<div class="ip-det">${big}<div class="ip-txt" data-i18n-skip><b></b><code>fa-${esc(sel)}</code></div></div><div class="ip-acts">` +
        (x ? `<button type="button" class="ip-btn red" data-a="remove">Прибрати з моїх</button>`
           : `<button type="button" class="ip-btn star" data-a="add"><i class="fa-solid fa-star"></i> До моїх</button>`) +
        `<button type="button" class="ip-btn pri" data-a="choose">Вибрати</button></div>`;
      bar.querySelector('b').textContent = x ? nameOf(x) : human(sel);
    }
    async function commit(old, undoText) {
      const ok = await saveMine();
      if (!ok) { mine = old; msg = tr('Не вдалося зберегти набір на контролері — спробуйте ще раз'); setTimeout(() => { msg = ''; drawBar(); }, 4000); }
      else if (undoText) undo = { text: tr(undoText), old };
      draw();
    }
    async function act(a) {
      msg = '';
      if (a === 'edit') { editing = !editing; sel = ''; undo = null; adding = false; draw(); }
      else if (a === 'toall') { switchTab('all'); }
      else if (a === 'desel') { sel = ''; adding = false; draw(); }
      else if (a === 'choose') close(sel);
      else if (a === 'add') {
        if (mine.length >= MAX_MINE) { msg = tr('У наборі вже 300 іконок — приберіть зайві'); return drawBar(); }
        adding = true; drawBar();
      }
      else if (a === 'addok') {
        const v = (bar.querySelector('#ipName') || {}).value || '';
        const old = mine.slice(); mine = mine.concat([{ c: sel, n: v.trim().slice(0, 40) }]); adding = false; await commit(old);
      }
      else if (a === 'rename') {
        const x = findMine(sel), v = ((bar.querySelector('#ipName') || {}).value || '').trim().slice(0, 40);
        if (x && v !== nameOf(x)) { const old = mine.slice(); mine = mine.map(m => (m === x ? { c: m.c, n: v } : m)); sel = ''; await commit(old); }
        else { sel = ''; draw(); }
      }
      else if (a === 'remove') {
        const x = findMine(sel); if (!x) return;
        const old = mine.slice(); mine = mine.filter(m => m !== x); sel = ''; await commit(old, 'Прибрано з моїх.');
      }
      else if (a === 'reset') {
        const old = mine.slice(); mine = DEF.map(([c, n]) => ({ c, n })); sel = ''; await commit(old, 'Повернуто типовий набір.');
      }
      else if (a === 'undo') { const back = undo.old, old = mine.slice(); mine = back; undo = null; await commit(old); }
    }
    function switchTab(t) {
      tab = t; editing = false; sel = ''; undo = null; adding = false; msg = '';
      draw();
      if (t === 'all' && !lib) loadLib().then(() => { if (bd.isConnected) draw(); });
    }

    let press = 0, longDone = false;
    const key = e => { if (e.key === 'Escape') close(); };
    function close(pick) {
      bd.remove(); document.removeEventListener('keydown', key);
      if (onPick) onPick(pick ? 'fa-' + pick : null);
    }
    bd.addEventListener('click', e => {
      if (e.target === bd || e.target.closest('.ip-x')) return close();
      const tb = e.target.closest('[data-tab]'); if (tb) return switchTab(tb.dataset.tab);
      const ab = e.target.closest('[data-a]'); if (ab) return act(ab.dataset.a);
      const b = e.target.closest('[data-c]'); if (!b) return;
      if (longDone) { longDone = false; return; }          // довге натискання — лише назва
      undo = null; msg = ''; adding = false;
      if (tab === 'mine' && !editing) return close(b.dataset.c);   // звичайний вибір — одним дотиком
      sel = canon(b.dataset.c) === sel ? '' : canon(b.dataset.c);
      grid.querySelectorAll('.sel').forEach(x => x.classList.remove('sel'));
      if (sel) b.classList.add('sel');
      drawBar();
    });
    let qt = 0;
    inp.addEventListener('input', () => { clearTimeout(qt); qt = setTimeout(() => { q = inp.value; draw(); }, 150); });
    bd.addEventListener('mouseover', e => { const b = e.target.closest('[data-c]'); if (b && !sel) drawBar(b.dataset.c); });
    bd.addEventListener('mouseout', e => { if (e.target.closest('[data-c]') && !sel) drawBar(); });
    bd.addEventListener('pointerdown', e => {
      const b = e.target.closest('[data-c]'); if (!b || e.pointerType === 'mouse') return;
      longDone = false; press = setTimeout(() => { longDone = true; drawBar(b.dataset.c); }, 450);
    });
    ['pointerup', 'pointercancel', 'pointerleave'].forEach(ev => bd.addEventListener(ev, () => clearTimeout(press)));
    bd.addEventListener('contextmenu', e => { if (e.target.closest('[data-c]')) e.preventDefault(); });
    document.addEventListener('keydown', key);
    document.body.appendChild(bd);
    draw();
    (grid.querySelector('.on') || grid.querySelector('[data-c]') || inp).focus();
  }

  window.IconPicker = { open, known };
})();
