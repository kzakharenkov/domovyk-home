// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// =====================================================================
// Чат-помічник для людей, незнайомих із системою (OpenRouter)
// =====================================================================
// Людина відкриває сторінку чату за особистим посиланням із ключем (doGet у
// assistantWeb.js). Цикл «модель → інструмент → модель» крутиться тут, на сервері:
// ключ OpenRouter не потрапляє в браузер. Історію розмови тримає браузер і
// надсилає останні повідомлення з кожним питанням.
//
// Користувач керує лише ЗАСТОСУНКАМИ (не пристроями). Дії модель лише пропонує —
// виконуються вони після кнопки «Так» (assistantConfirm), у чергу команд контролера.
//
// Script Properties:
//   assistant_keys   — [{id, name, hash, created, lastUsed}] (ключі — лише SHA-256)
//   assistant_config — {apiKey, model, fallbackModel, baseUrl}
//   assistant_log    — останні дії / підтвердження
//   assistant_base_url — адреса /exec, запам'ятовується при відкритті чату

const ASST_KEYS_PROP   = 'assistant_keys';
const ASST_CONFIG_PROP = 'assistant_config';
const ASST_LOG_PROP    = 'assistant_log';
const ASST_URL_PROP    = 'assistant_base_url';

const ASST_DEFAULT_MODEL  = 'google/gemma-4-31b-it:free';
const ASST_FALLBACK_MODEL = 'nvidia/nemotron-3-super-120b-a12b:free';

const ASST_MAX_STEPS   = 6;     // викликів моделі на одне питання
const ASST_HISTORY_MAX = 12;    // повідомлень розмови, що йдуть у модель
const ASST_LOG_MAX     = 100;
const ASST_PENDING_TTL = 900;   // с — скільки чекає непідтверджена дія
const ASST_STALE_MIN   = 5;     // хв — після цього контролер «не на зв'язку»

// ------------------------------------------------------------------ сховище

function asstProps_() {
  return PropertiesService.getScriptProperties();
}

function asstLoad_(prop, fallback) {
  try {
    return JSON.parse(asstProps_().getProperty(prop) || 'null') || fallback;
  } catch (e) {
    return fallback;
  }
}

function asstSave_(prop, value) {
  asstProps_().setProperty(prop, JSON.stringify(value));
}

function asstHash_(s) {
  return Utilities.base64EncodeWebSafe(
    Utilities.computeDigest(Utilities.DigestAlgorithm.SHA_256, String(s), Utilities.Charset.UTF_8));
}

// Адмін-функції (ключі, налаштування) — лише для власника: їх викликає приватний
// інтерфейс через бібліотеку від імені власника. Сторінка чату анонімна, і її
// google.script.run технічно бачить усі публічні функції бібліотеки.
function asstRequireOwner_() {
  const active = Session.getActiveUser().getEmail();
  if (!active || active !== Session.getEffectiveUser().getEmail())
    throw new Error('Лише для власника');
}

// ------------------------------------------------------------------ ключі людей

// Ім'я людини за ключем або null
function asstWho_(key) {
  if (!key || typeof key !== 'string' || key.length < 16) return null;
  const h = asstHash_(key);
  const k = asstLoad_(ASST_KEYS_PROP, []).find(x => x.hash === h);
  return k ? k.name : null;
}

function asstTouchKey_(key) {
  const h = asstHash_(key);
  const keys = asstLoad_(ASST_KEYS_PROP, []);
  const k = keys.find(x => x.hash === h);
  if (!k) return;
  k.lastUsed = new Date().toISOString();
  asstSave_(ASST_KEYS_PROP, keys);
}

function asstBaseUrl_() {
  const cfg = asstLoad_(ASST_CONFIG_PROP, {});
  return cfg.baseUrl || controllerUrl_() || asstProps_().getProperty(ASST_URL_PROP) || '';
}

function assistantListKeys() {
  asstRequireOwner_();
  return asstLoad_(ASST_KEYS_PROP, []).map(k => ({
    id: k.id, name: k.name, created: k.created, lastUsed: k.lastUsed || null
  }));
}

// Новий ключ показується ОДИН раз — зберігається лише його хеш
function assistantAddKey(name) {
  asstRequireOwner_();
  name = String(name || '').trim().slice(0, 40);
  if (!name) throw new Error('Вкажіть ім\'я');

  const raw = Utilities.getUuid().replace(/-/g, '') + Utilities.getUuid().replace(/-/g, '').slice(0, 8);
  const keys = asstLoad_(ASST_KEYS_PROP, []);
  const entry = { id: 'k' + Date.now(), name: name, hash: asstHash_(raw), created: new Date().toISOString() };
  keys.push(entry);
  asstSave_(ASST_KEYS_PROP, keys);

  const base = asstBaseUrl_();
  return { id: entry.id, name: name, key: raw, url: base ? base + '?k=' + raw : '' };
}

function assistantRevokeKey(id) {
  asstRequireOwner_();
  asstSave_(ASST_KEYS_PROP, asstLoad_(ASST_KEYS_PROP, []).filter(k => k.id !== id));
  return true;
}

// ------------------------------------------------------------------ налаштування

function assistantGetConfig() {
  asstRequireOwner_();
  const cfg = asstLoad_(ASST_CONFIG_PROP, {});
  return {
    hasApiKey: !!cfg.apiKey,
    apiKeyMask: cfg.apiKey ? '…' + cfg.apiKey.slice(-4) : '',
    model: cfg.model || ASST_DEFAULT_MODEL,
    fallbackModel: cfg.fallbackModel === undefined ? ASST_FALLBACK_MODEL : cfg.fallbackModel,
    baseUrl: cfg.baseUrl || '',
    detectedUrl: controllerUrl_() || asstProps_().getProperty(ASST_URL_PROP) || '',
    defaults: { model: ASST_DEFAULT_MODEL, fallbackModel: ASST_FALLBACK_MODEL }
  };
}

// Порожній apiKey — лишити наявний
function assistantSaveConfig(c) {
  asstRequireOwner_();
  const cfg = asstLoad_(ASST_CONFIG_PROP, {});
  if (c.apiKey) cfg.apiKey = String(c.apiKey).trim();
  if (c.model !== undefined) cfg.model = String(c.model).trim();
  if (c.fallbackModel !== undefined) cfg.fallbackModel = String(c.fallbackModel).trim();
  if (c.baseUrl !== undefined) cfg.baseUrl = String(c.baseUrl).trim();
  asstSave_(ASST_CONFIG_PROP, cfg);
  return assistantGetConfig();
}

function assistantGetLog() {
  asstRequireOwner_();
  return asstLoad_(ASST_LOG_PROP, []).slice(-50).reverse();
}

function asstLog_(entry) {
  const log = asstLoad_(ASST_LOG_PROP, []);
  log.push(Object.assign({ t: new Date().toISOString() }, entry));
  while (log.length > ASST_LOG_MAX) log.shift();
  asstSave_(ASST_LOG_PROP, log);
}

// ------------------------------------------------------------------ дані будинку

function asstControllers_() {
  return asstLoad_('last_status', []);
}

// Усі застосунки всіх контролерів; name — з назвою контролера лише при збігу імен
function asstApps_() {
  const ctrls = asstControllers_();
  const apps = [];

  ctrls.forEach(c => {
    ((c.status && c.status.status) || []).forEach(a => {
      apps.push({
        ctrl: c.controllerId,
        ctrlName: c.name || c.controllerId,
        id: a.id,
        label: String(a.label || a.id),
        raw: a
      });
    });
  });

  const count = {};
  apps.forEach(a => { count[a.label.toLowerCase()] = (count[a.label.toLowerCase()] || 0) + 1; });
  apps.forEach(a => { a.name = count[a.label.toLowerCase()] > 1 ? a.ctrlName + ' / ' + a.label : a.label; });

  return apps;
}

function asstNorm_(s) {
  return String(s || '').toLowerCase().replace(/[«»"'’`]/g, '').replace(/\s+/g, ' ').trim();
}

// {app} або {error}
function asstFindApp_(query, apps) {
  const q = asstNorm_(query);
  if (!q) return { error: 'Не вказано застосунок.' };

  let hits = apps.filter(a => asstNorm_(a.name) === q || asstNorm_(a.label) === q);
  if (!hits.length) hits = apps.filter(a => asstNorm_(a.name).indexOf(q) >= 0 || q.indexOf(asstNorm_(a.label)) >= 0);

  if (hits.length === 1) return { app: hits[0] };

  const list = (hits.length ? hits : apps).map(a => '«' + a.name + '»').join(', ');
  return {
    error: hits.length
      ? 'Під «' + query + '» підходить кілька застосунків: ' + list + '. Уточни, який саме.'
      : 'Застосунку «' + query + '» немає. Є: ' + list + '.'
  };
}

function asstAgo_(iso) {
  if (!iso) return 'невідомо коли';
  const min = Math.round((Date.now() - new Date(iso).getTime()) / 60000);
  if (min < 1) return 'щойно';
  if (min < 60) return min + ' хв тому';
  const h = Math.round(min / 60);
  return h < 48 ? h + ' год тому' : Math.round(h / 24) + ' дн тому';
}

function asstStaleMin_(c) {
  return c.lastUpdate ? (Date.now() - new Date(c.lastUpdate).getTime()) / 60000 : Infinity;
}

const ASST_STATUS_TEXT = {
  OK: 'норма', WARN: 'увага', ALERT: 'тривога', ALARM: 'тривога',
  OFFLINE: 'немає зв\'язку з датчиком', UNKNOWN: 'невідомо'
};

// Людський опис стану з налаштувань тривоги застосунку (прошивка ≥ 1.1.54):
// тривога → alertText, норма → normalText. Значки на початку прибираємо.
function asstStateText_(r) {
  if (r.status === 'OFFLINE' || r.status === 'UNKNOWN') return '';
  const alarm = r.status === 'WARN' || r.status === 'ALERT' || r.status === 'ALARM';
  const t = alarm ? r.alertText : r.normalText;
  return t ? String(t).replace(/^[^0-9A-Za-zА-Яа-яІіЇїЄєҐґ]+/, '').trim() : '';
}

function asstAppLine_(a) {
  const r = a.raw;
  const parts = [];

  // є опис стану — він і є відповіддю («Двері двору відчинено»), без «увага, значення 1, межі»
  const state = r.enabled === false ? '' : asstStateText_(r);
  if (state) {
    parts.push(state + ((r.status === 'WARN' || r.status === 'ALERT') ? ' (потребує уваги)' : ''));
    if (r.control) parts.push('можна вмикати/вимикати');
    return '«' + a.name + '» — ' + parts.join('; ');
  }

  parts.push(r.enabled === false ? 'вимкнений' : (ASST_STATUS_TEXT[r.status] || String(r.status || '')));

  if (r.value !== undefined && r.value !== '--' && r.value !== '')
    parts.push('значення ' + r.value + (r.unit ? ' ' + r.unit : ''));

  const meta = (r.meta || [])
    .filter(m => m && m.name && m.val !== undefined && m.val !== '')
    .map(m => m.name + ': ' + m.val + (m.units ? ' ' + m.units : ''));
  if (meta.length) parts.push(meta.join(', '));

  if (r.control) parts.push('можна вмикати/вимикати');

  return '«' + a.name + '» — ' + parts.join('; ');
}

// Ключ значення застосунку для історії: власний key або перший key із meta
function asstHistoryKey_(a) {
  if (a.raw.key) return { key: a.raw.key, unit: a.raw.unit || '' };
  const m = (a.raw.meta || []).find(x => x && x.key);
  return m ? { key: m.key, unit: m.units || '' } : null;
}

// Розклад контролера: спершу непідтверджений save_scheduler з черги (новіший), далі знімок
function asstSchedule_(ctrlId) {
  const pending = loadCommandQueue().find(c =>
    c.status === 'pending' && c.type === 'save_scheduler' && c.controllerId === ctrlId);
  if (pending && pending.payload && pending.payload.events)
    return { events: JSON.parse(JSON.stringify(pending.payload.events)), pending: true };

  const c = asstControllers_().find(x => x.controllerId === ctrlId);
  return { events: ((c && c.scheduler && c.scheduler.events) || []).slice(), pending: false };
}

const ASST_DAYS = ['нд', 'пн', 'вт', 'ср', 'чт', 'пт', 'сб'];
const ASST_MONTHS = ['січня', 'лютого', 'березня', 'квітня', 'травня', 'червня',
                     'липня', 'серпня', 'вересня', 'жовтня', 'листопада', 'грудня'];

// «2026-10-22» → «22 жовтня 2026»
function asstDateUk_(iso) {
  const p = String(iso).split('-').map(Number);
  return p.length === 3 ? p[2] + ' ' + ASST_MONTHS[p[1] - 1] + ' ' + p[0] : String(iso);
}

function asstEventText_(e, appName) {
  const when = e.repeat === 'custom' && (e.days || []).length
    ? (e.days || []).slice().sort().map(d => ASST_DAYS[d]).join(', ')
    : 'щодня';
  const span = e.timeMode === 'duration'
    ? 'з ' + e.startTime + ' на ' + e.durationMinutes + ' хв'
    : 'з ' + e.startTime + ' до ' + e.endTime;
  return '#' + e.id + ' «' + appName + '»: ' + (e.startAction ? 'увімкнути ' : 'вимкнути ') +
         span + ', ' + when + (e.enabled === false ? ' (подію вимкнено)' : '');
}

// ------------------------------------------------------------------ інструменти

const ASST_TOOLS = [
  {
    name: 'get_status',
    description: 'Поточний стан будинку: усі застосунки (полив, зарядка, термостати, датчики) зі значеннями й станом. ' +
                 'Якщо вказано app — лише цей застосунок.',
    parameters: { type: 'object', properties: { app: { type: 'string', description: 'Назва застосунку (необов\'язково)' } } }
  },
  {
    name: 'get_problems',
    description: 'Що зараз не працює або потребує уваги: тривоги, датчики без зв\'язку, контролер не на зв\'язку, команди з помилкою.',
    parameters: { type: 'object', properties: {} }
  },
  {
    name: 'get_history',
    description: 'Історія значення застосунку (наприклад температури) за один день: мінімум, максимум, погодинні значення.',
    parameters: {
      type: 'object',
      properties: {
        app: { type: 'string', description: 'Назва застосунку' },
        date: { type: 'string', description: 'Дата РРРР-ММ-ДД; без неї — сьогодні' }
      },
      required: ['app']
    }
  },
  {
    name: 'control_app',
    description: 'Запропонувати увімкнути або вимкнути застосунок (полив, зарядку тощо). Людина підтвердить кнопкою — ' +
                 'до підтвердження нічого не виконується.',
    parameters: {
      type: 'object',
      properties: {
        app: { type: 'string', description: 'Назва застосунку' },
        action: { type: 'string', enum: ['on', 'off'] }
      },
      required: ['app', 'action']
    }
  },
  {
    name: 'get_schedule',
    description: 'Розклад: коли застосунки вмикаються й вимикаються автоматично. Якщо вказано app — лише його події.',
    parameters: { type: 'object', properties: { app: { type: 'string' } } }
  },
  {
    name: 'set_schedule',
    description: 'Запропонувати зміну розкладу застосунку: додати подію, змінити або видалити наявну (за event_id з get_schedule). ' +
                 'Людина підтвердить кнопкою. Час — ГГ:ХХ. Тривалість — або end, або duration_minutes.',
    parameters: {
      type: 'object',
      properties: {
        app: { type: 'string', description: 'Назва застосунку' },
        op: { type: 'string', enum: ['add', 'change', 'delete'] },
        event_id: { type: 'number', description: 'Для change/delete' },
        start: { type: 'string', description: 'Час увімкнення ГГ:ХХ' },
        end: { type: 'string', description: 'Час вимкнення ГГ:ХХ' },
        duration_minutes: { type: 'number', description: 'Скільки хвилин працювати' },
        days: { type: 'array', items: { type: 'integer' }, description: 'Дні тижня 0=нд…6=сб; порожньо — щодня' },
        enabled: { type: 'boolean' }
      },
      required: ['app', 'op']
    }
  },
  {
    name: 'get_commands',
    description: 'Чи виконано нещодавні команди (увімкнення, розклад): виконано / ще в черзі / помилка.',
    parameters: { type: 'object', properties: {} }
  },
  {
    name: 'get_guide',
    description: 'Інструкція для людей: як працює будинок і як зробити типові речі. Використовуй для питань «як…».',
    parameters: { type: 'object', properties: {} }
  }
];

const ASST_ACTION_TOOLS = { control_app: true, set_schedule: true };

// Інструмент читання → текст
function asstRunTool_(name, args) {
  const apps = asstApps_();

  if (name === 'get_status') {
    if (args.app) {
      const f = asstFindApp_(args.app, apps);
      return f.error || asstAppLine_(f.app);
    }
    const lines = [];
    asstControllers_().forEach(c => {
      lines.push('Дані контролера «' + (c.name || c.controllerId) + '» оновлено ' + asstAgo_(c.lastUpdate) + '.');
    });
    apps.forEach(a => lines.push('- ' + asstAppLine_(a)));
    return lines.join('\n') || 'Даних від контролера ще немає.';
  }

  if (name === 'get_problems') {
    const lines = [];
    asstControllers_().forEach(c => {
      if (asstStaleMin_(c) > ASST_STALE_MIN)
        lines.push('Контролер «' + (c.name || c.controllerId) + '» не виходив на зв\'язок ' + asstAgo_(c.lastUpdate) +
                   ' — дані можуть бути застарілими (немає інтернету чи живлення?).');
    });
    apps.forEach(a => {
      if (a.raw.enabled === false) return;
      if (a.raw.status && a.raw.status !== 'OK') lines.push('- ' + asstAppLine_(a));
    });
    loadCommandQueue().forEach(c => {
      if (c.status === 'error') lines.push('Команда ' + c.id + ' завершилась помилкою: ' + (c.lastError || ''));
      else if (Date.now() - c.created > ASST_STALE_MIN * 60000)
        lines.push('Команда ' + c.id + ' чекає в черзі вже ' + asstAgo_(new Date(c.created).toISOString()) + '.');
    });
    return lines.length ? lines.join('\n') : 'Проблем не видно: усе в нормі.';
  }

  if (name === 'get_history') {
    const f = asstFindApp_(args.app, apps);
    if (f.error) return f.error;
    const hk = asstHistoryKey_(f.app);
    if (!hk) return 'Для «' + f.app.name + '» історія не ведеться.';

    const date = /^\d{4}-\d{2}-\d{2}$/.test(args.date || '') ? args.date
      : Utilities.formatDate(new Date(), Session.getScriptTimeZone(), 'yyyy-MM-dd');
    const pts = getHistory(hk.key, date);
    if (!pts.length) return 'За ' + asstDateUk_(date) + ' для «' + f.app.name + '» записів немає.';

    const tz = Session.getScriptTimeZone();
    const hm = ts => Utilities.formatDate(new Date(ts * 1000), tz, 'HH:mm');
    let mn = pts[0], mx = pts[0];
    pts.forEach(p => { if (p.value < mn.value) mn = p; if (p.value > mx.value) mx = p; });

    const hourly = {};
    pts.forEach(p => { hourly[Utilities.formatDate(new Date(p.ts * 1000), tz, 'HH')] = p.value; });
    const u = hk.unit ? ' ' + hk.unit : '';

    return '«' + f.app.name + '» за ' + asstDateUk_(date) + ': мінімум ' + mn.value + u + ' о ' + hm(mn.ts) +
           ', максимум ' + mx.value + u + ' о ' + hm(mx.ts) + ', останнє ' + pts[pts.length - 1].value + u +
           ' о ' + hm(pts[pts.length - 1].ts) + '.\nПогодинно (останнє значення в годині): ' +
           Object.keys(hourly).sort().map(h => h + ':00 ' + hourly[h]).join('; ');
  }

  if (name === 'get_schedule') {
    let only = null;
    if (args.app) {
      const f = asstFindApp_(args.app, apps);
      if (f.error) return f.error;
      only = f.app;
    }
    const lines = [];
    const ctrlIds = only ? [only.ctrl] : asstControllers_().map(c => c.controllerId);

    ctrlIds.forEach(id => {
      const sch = asstSchedule_(id);
      sch.events.forEach(e => {
        const a = apps.find(x => x.ctrl === id && x.raw.control && String(x.raw.control) === String(e.controlKey));
        if (!a || (only && a !== only)) return;      // події без застосунку — не показуємо
        lines.push(asstEventText_(e, a.name));
      });
      if (sch.pending) lines.push('(Є зміни розкладу, які контролер ще не забрав — застосуються протягом хвилини.)');
    });
    return lines.length ? lines.join('\n') : (only ? 'Для «' + only.name + '» подій у розкладі немає.' : 'Розклад порожній.');
  }

  if (name === 'get_commands') {
    const queue = loadCommandQueue();
    const mine = asstLoad_(ASST_LOG_PROP, []).filter(l => l.cmdId &&
      Date.now() - new Date(l.t).getTime() < 24 * 3600000).slice(-10);
    if (!mine.length) return 'За добу через помічника команд не було.';
    return mine.map(l => {
      const q = queue.find(c => c.id === l.cmdId);
      const st = !q ? 'виконано' : q.status === 'error' ? 'помилка (' + (q.lastError || '') + ')' : 'ще в черзі';
      return l.text + ' — ' + st + ' (' + asstAgo_(l.t) + ', ' + l.who + ')';
    }).join('\n');
  }

  if (name === 'get_guide')
    return ASSISTANT_GUIDE;

  return 'Невідомий інструмент ' + name;
}

function asstTime_(s) {
  const m = /^(\d{1,2}):(\d{2})$/.exec(String(s || '').trim());
  if (!m || +m[1] > 23 || +m[2] > 59) return null;
  return ('0' + m[1]).slice(-2) + ':' + m[2];
}

// Дія → {proposal} або {error}. Нічого не виконує.
function asstPropose_(name, args) {
  const apps = asstApps_();
  const f = asstFindApp_(args.app, apps);
  if (f.error) return { error: f.error };
  const a = f.app;

  if (name === 'control_app') {
    if (!a.raw.control) return { error: '«' + a.name + '» не вмикається вручну.' };
    const on = args.action === 'on';
    const p = {
      kind: 'control', ctrl: a.ctrl, control: a.raw.control, state: on ? 1 : 0,
      text: (on ? 'Увімкнути' : 'Вимкнути') + ' «' + a.name + '»'
    };
    if (!on && /^thermostat_/.test(a.id))
      p.warn = 'Вимкнення термостата: кімната перестане опалюватися.';
    return { proposal: p };
  }

  if (name === 'set_schedule') {
    if (!a.raw.control) return { error: '«' + a.name + '» не має керування — розклад для нього неможливий.' };

    const sch = asstSchedule_(a.ctrl);
    const events = sch.events;
    const op = args.op;
    let text;

    if (op === 'delete' || op === 'change') {
      const idx = events.findIndex(e => String(e.id) === String(args.event_id) &&
                                        String(e.controlKey) === String(a.raw.control));
      if (idx < 0) return { error: 'Подію #' + args.event_id + ' для «' + a.name + '» не знайдено — подивись get_schedule.' };

      if (op === 'delete') {
        text = 'Видалити з розкладу: ' + asstEventText_(events[idx], a.name);
        events.splice(idx, 1);
      } else {
        const e = events[idx];
        const err = asstApplyEventArgs_(e, args);
        if (err) return { error: err };
        text = 'Змінити розклад: ' + asstEventText_(e, a.name);
      }
    } else if (op === 'add') {
      const e = {
        id: Date.now(), name: a.label, controlKey: a.raw.control, controlLabel: a.label,
        startAction: 1, endAction: 0, enabled: true, repeat: 'daily', days: [],
        timeMode: 'end', startTime: '', endTime: '00:00', durationMinutes: 0
      };
      if (!args.start) return { error: 'Потрібен час увімкнення (start).' };
      if (!args.end && !args.duration_minutes) return { error: 'Потрібен час вимкнення (end) або тривалість (duration_minutes).' };
      const err = asstApplyEventArgs_(e, args);
      if (err) return { error: err };
      events.push(e);
      text = 'Додати в розклад: ' + asstEventText_(e, a.name);
    } else {
      return { error: 'Невідома операція ' + op };
    }

    return { proposal: { kind: 'schedule', ctrl: a.ctrl, events: events, text: text } };
  }

  return { error: 'Невідома дія ' + name };
}

function asstApplyEventArgs_(e, args) {
  if (args.start !== undefined) {
    const t = asstTime_(args.start);
    if (!t) return 'Неправильний час увімкнення: ' + args.start;
    e.startTime = t;
  }
  if (args.end !== undefined && args.end !== null && args.end !== '') {
    const t = asstTime_(args.end);
    if (!t) return 'Неправильний час вимкнення: ' + args.end;
    e.endTime = t; e.timeMode = 'end'; e.durationMinutes = 0;
  } else if (args.duration_minutes) {
    const d = Math.round(Number(args.duration_minutes));
    if (!(d > 0 && d <= 24 * 60)) return 'Тривалість має бути від 1 до 1440 хв.';
    e.durationMinutes = d; e.timeMode = 'duration'; e.endTime = '00:00';
  }
  if (Array.isArray(args.days)) {
    const days = args.days.map(Number).filter(d => d >= 0 && d <= 6);
    e.days = days; e.repeat = days.length && days.length < 7 ? 'custom' : 'daily';
    if (e.repeat === 'daily') e.days = [];
  }
  if (typeof args.enabled === 'boolean') e.enabled = args.enabled;
  return null;
}

// ------------------------------------------------------------------ модель

function asstSystemPrompt_(who) {
  const tz = Session.getScriptTimeZone();
  const now = Utilities.formatDate(new Date(), tz, "yyyy-MM-dd HH:mm, EEEE");
  const names = asstApps_().map(a => '«' + a.name + '»').join(', ');

  return [
    'Ти — помічник розумного будинку Cloudless. Говориш українською, коротко і простими словами, ' +
      'звертаєшся на «ви».',
    'Співрозмовник — ' + who + '; людина не знає, як влаштована система, тож не вживай технічних термінів ' +
      '(ключі, контролер, JSON, ідентифікатори), окрім номерів подій розкладу, якщо треба їх уточнити.',
    'Зараз ' + now + ' (' + tz + ').',
    'Застосунки будинку: ' + (names || 'немає даних') + '.',
    'Правила:',
    '1. Факти бери лише з інструментів. Не вигадуй значень і не обіцяй того, чого інструменти не вміють.',
    '2. Дії (control_app, set_schedule) ти лише пропонуєш: щойно ти викличеш інструмент, людина побачить ' +
      'кнопки «Так» / «Ні». Тому не питай дозволу текстом — одразу викликай інструмент з розумними значеннями ' +
      '(їх видно на кнопці). Не кажи «зроблено», доки людина не підтвердила; після підтвердження команда ' +
      'застосується протягом хвилини.',
    '3. Змінити межі термостатів чи інші налаштування застосунків ти поки не можеш — скажи, що це робиться ' +
      'на сторінці налаштувань будинку або через власника.',
    '4. На питання «як…» спершу подивись get_guide, а якщо дію можна виконати — запропонуй виконати її.',
    '5. Якщо не впевнений, про який застосунок мова, — перепитай.',
    '6. Пиши лише українською: жодних російських слів, дати — по-українському («22 жовтня»).',
    '7. Описуй стан словами, як він записаний («Мережа 220 В відключена», «Двері двору зачинено»), ' +
      'а не числами чи межами («значення 1», «межі -1…0»). «Немає зв\'язку з датчиком» — так і кажи.'
  ].join('\n');
}

function asstOpenAiTools_() {
  return ASST_TOOLS.map(t => ({ type: 'function', function: t }));
}

const ASST_MAX_MODEL_TRIES = 6;

// Безкоштовні моделі з підтримкою інструментів — зі списку OpenRouter (кеш 6 год).
// Безкоштовні канали то перевантажені (429), то зникають (404), тож одна запасна не рятує.
function asstFreeToolModels_() {
  const cache = CacheService.getScriptCache();
  const hit = cache.get('asst_free_models');
  if (hit) return JSON.parse(hit);

  let ids = [];
  try {
    const res = UrlFetchApp.fetch('https://openrouter.ai/api/v1/models', { muteHttpExceptions: true });
    if (res.getResponseCode() === 200) {
      ids = (JSON.parse(res.getContentText()).data || [])
        .filter(m => /:free$/.test(m.id) && (m.supported_parameters || []).indexOf('tools') >= 0 &&
                     (m.context_length || 0) >= 100000)
        .sort((a, b) => (b.context_length || 0) - (a.context_length || 0))
        .map(m => m.id);
    }
  } catch (e) { /* без резерву */ }

  cache.put('asst_free_models', JSON.stringify(ids), 6 * 3600);
  return ids;
}

function asstModelList_(cfg) {
  const split = s => String(s || '').split(',').map(x => x.trim()).filter(x => x);
  const fb = cfg.fallbackModel === undefined ? ASST_FALLBACK_MODEL : cfg.fallbackModel;
  const list = split(cfg.model || ASST_DEFAULT_MODEL).concat(split(fb));

  // основна модель безкоштовна — резервом пробуємо інші безкоштовні
  if (/:free$/.test(list[0] || ''))
    asstFreeToolModels_().forEach(id => { if (list.indexOf(id) < 0) list.push(id); });

  // модель, що нещодавно відповіла, — першою (не витрачати спроби на перевантажену)
  const last = CacheService.getScriptCache().get('asst_last_model');
  if (last && list.indexOf(last) > 0) { list.splice(list.indexOf(last), 1); list.unshift(last); }

  return list.filter((m, i) => list.indexOf(m) === i).slice(0, ASST_MAX_MODEL_TRIES);
}

// Один запит до OpenRouter; при 429/404/5xx — наступна модель. {message} або {error}
function asstLlm_(cfg, messages) {
  const models = asstModelList_(cfg);

  const errs = [];
  for (const model of models) {
    const res = UrlFetchApp.fetch('https://openrouter.ai/api/v1/chat/completions', {
      method: 'post',
      contentType: 'application/json',
      headers: { Authorization: 'Bearer ' + cfg.apiKey, 'X-Title': 'Cloudless' },
      payload: JSON.stringify({ model: model, messages: messages, tools: asstOpenAiTools_(), temperature: 0.2 }),
      muteHttpExceptions: true
    });

    const code = res.getResponseCode();
    let body = null;
    try { body = JSON.parse(res.getContentText()); } catch (e) { /* нижче */ }

    if (code === 200 && body && body.choices && body.choices[0]) {
      CacheService.getScriptCache().put('asst_last_model', model, 600);
      return { message: body.choices[0].message, model: model };
    }

    const be = (body && body.error) || {};
    const raw = be.metadata && (be.metadata.raw || be.metadata.provider_name) ? ' [' +
      String(be.metadata.provider_name || '') + ' ' + String(be.metadata.raw || '').slice(0, 200) + ']' : '';

    errs.push(code === 429 ? 'ліміт запитів вичерпано (' + model + ')'
      : code === 401 ? 'неправильний ключ OpenRouter'
      : code === 402 ? 'на рахунку OpenRouter закінчились кошти'
      : model + ': помилка ' + code + (be.message ? ' — ' + be.message : '') + raw);

    if (code === 401 || code === 402) break;   // запасна модель не допоможе
  }
  return { error: errs.join('; ') };
}

// ------------------------------------------------------------------ API чату

// messages: [{role:'user'|'assistant', content}] — з браузера
// → {reply, confirm?: {token, text, warn}} або {error}
function assistantChat(key, messages, debug) {
  const who = asstWho_(key);
  if (!who) return { error: 'Доступ закрито. Зверніться до власника будинку.' };

  const cfg = asstLoad_(ASST_CONFIG_PROP, {});
  if (!cfg.apiKey)
    return { reply: 'Помічник ще не налаштований: власнику треба вказати ключ OpenRouter на сторінці «Доступ».' };

  asstTouchKey_(key);

  const hist = (Array.isArray(messages) ? messages : [])
    .filter(m => m && (m.role === 'user' || m.role === 'assistant') && typeof m.content === 'string' && m.content)
    .slice(-ASST_HISTORY_MAX)
    .map(m => ({ role: m.role, content: m.content.slice(0, 2000) }));

  if (!hist.length || hist[hist.length - 1].role !== 'user') return { error: 'Порожнє питання' };

  const msgs = [{ role: 'system', content: asstSystemPrompt_(who) }].concat(hist);
  const trace = [];
  const done = r => {
    if (debug) { r.trace = trace; }
    return r;
  };

  for (let step = 0; step < ASST_MAX_STEPS; step++) {
    const r = asstLlm_(cfg, msgs);
    if (r.error)
      return { reply: 'Не можу відповісти: ' + r.error + '. Спробуйте пізніше.' + (r.error.indexOf('ліміт') >= 0
        ? ' Безкоштовна модель має денний ліміт — власник може підключити платну.' : '') };

    const m = r.message;
    const calls = m.tool_calls || [];
    trace.push({ model: r.model });
    if (!calls.length) return done({ reply: (m.content || '').trim() || 'Не зрозумів питання — переформулюйте, будь ласка.' });

    msgs.push({ role: 'assistant', content: m.content || '', tool_calls: calls });

    for (const call of calls) {
      const name = call.function && call.function.name;
      let args = {};
      try { args = JSON.parse((call.function && call.function.arguments) || '{}') || {}; } catch (e) { args = {}; }

      if (ASST_ACTION_TOOLS[name]) {
        const p = asstPropose_(name, args);
        if (p.proposal) {
          const token = Utilities.getUuid();
          p.proposal.who = who;
          CacheService.getScriptCache().put('asst_' + token, JSON.stringify(p.proposal), ASST_PENDING_TTL);
          return done({
            reply: (m.content || '').trim(),
            confirm: { token: token, text: p.proposal.text, warn: p.proposal.warn || '' }
          });
        }
        msgs.push({ role: 'tool', tool_call_id: call.id, content: p.error });
        trace.push({ tool: name, args: args, out: p.error });
        continue;
      }

      let out;
      try { out = asstRunTool_(name, args); } catch (e) { out = 'Помилка: ' + e; }
      msgs.push({ role: 'tool', tool_call_id: call.id, content: String(out).slice(0, 6000) });
      trace.push({ tool: name, args: args, out: String(out).slice(0, 1500) });
    }
  }

  return done({ reply: 'Не вдалося знайти відповідь — спробуйте спитати інакше.' });
}

// Кнопка «Так» / «Ні» під запропонованою дією
function assistantConfirm(key, token, accept) {
  const who = asstWho_(key);
  if (!who) return { error: 'Доступ закрито.' };

  const cache = CacheService.getScriptCache();
  const raw = cache.get('asst_' + token);
  if (!raw) return { reply: 'Пропозиція застаріла — попросіть ще раз.' };
  cache.remove('asst_' + token);

  const p = JSON.parse(raw);
  if (p.who !== who) return { error: 'Цю дію пропонували іншій людині.' };

  if (!accept) {
    asstLog_({ who: who, text: p.text, result: 'скасовано' });
    return { reply: 'Скасовано, нічого не змінено.' };
  }

  let cmdId;
  if (p.kind === 'control') cmdId = queueControl(p.ctrl, p.control, { state: p.state });
  else if (p.kind === 'schedule') cmdId = queueSaveScheduler(p.ctrl, p.events);
  else return { error: 'Невідома дія' };

  asstLog_({ who: who, text: p.text, cmdId: cmdId });
  try {
    sendTelegram('🤖 ' + asstTgEscape_(who + ': ' + p.text));
  } catch (e) { /* сповіщення не критичне */ }

  return { reply: 'Готово: ' + p.text + '. Будинок застосує це протягом хвилини.', cmdId: cmdId };
}

// sendTelegram шле з parse_mode Markdown — екрануємо службові символи
function asstTgEscape_(s) {
  return String(s).replace(/([_*`\[])/g, '\\$1');
}

// JSON-API (doPost type: "assistant") — той самий чат для скриптів і перевірки
function assistantApi_(data) {
  if (data.type === 'assistant_confirm') return assistantConfirm(data.k, data.token, !!data.accept);
  return assistantChat(data.k, data.messages, !!data.debug);
}
