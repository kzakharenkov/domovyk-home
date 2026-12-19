// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// ============================================================
// Domovyk — оболонка хмарної частини (лежить у таблиці користувача, змінюється рідко).
//
// Увесь інший код — підписаний пакет (tools/publish/build_cloud_bundle.py). Оболонка:
//   • встановлює й оновлює пакет: маніфест + підпис ECDSA (ecdsa.js) → пакет → SHA-256;
//   • зберігає пакет на Диску (поточний і попередній — для відкату), хеш — у властивостях;
//   • на кожному запуску читає пакет з кешу (або з Диска), звіряє хеш і виконує;
//   • тримає входи: doGet / doPost, api() для сторінок, обгортки тригерів, меню.
// Секрети — лише у властивостях скрипта; пакет їх не містить і на Диск вони не пишуться.
// ============================================================

// Джерело пакета: гілка main репозиторію релізів, тека cloud/ (останній підписаний маніфест).
// До відкриття — domovyk-test (з 2026-11-29, раніше секретний gist); у день запуску — domovyk-home.
// Підпис і хеш перевіряються завжди, старшу версію оболонка не ставить — джерелу довіряти не треба
const BUNDLE_SOURCE = "https://raw.githubusercontent.com/kzakharenkov/domovyk-test/main/cloud/";

const BUNDLE_FOLDER_NAME = "Domovyk — хмарна частина";
const BP = {
  sha:     "bundle_sha256",
  version: "bundle_version",
  file:    "bundle_file_id",
  prevSha: "bundle_prev_sha256",
  prevVer: "bundle_prev_version",
  prevFile:"bundle_prev_file_id"
};
const BUNDLE_CACHE_TTL = 21600;     // с — максимум CacheService
const BUNDLE_CACHE_CHUNK = 25000;   // символів на ключ кешу (ліміт 100 КБ на значення, кирилиця — 2–3 байти)
const LOAD_STATS_KEY = "bundle_load_stats";

let __cloud = null;                 // пошук імен у пакеті: __cloud("назва") → функція / значення

// --------------------------------------------------
// Хеш і кеш
// --------------------------------------------------

function shellSha_(data) {          // рядок (UTF-8) або масив байтів
  const d = typeof data === "string"
    ? Utilities.computeDigest(Utilities.DigestAlgorithm.SHA_256, data, Utilities.Charset.UTF_8)
    : Utilities.computeDigest(Utilities.DigestAlgorithm.SHA_256, data);
  return d.map(b => ((b + 256) % 256).toString(16).padStart(2, "0")).join("");
}

function cacheKeys_(sha, n) {
  const keys = [];
  for (let i = 0; i < n; i++) keys.push("cb_" + sha.slice(0, 16) + "_" + i);
  return keys;
}

function cacheRead_(sha) {
  const cache = CacheService.getScriptCache();
  const n = Number(cache.get("cb_n_" + sha.slice(0, 16)) || 0);
  if (!n) return null;
  const keys = cacheKeys_(sha, n);
  const got = cache.getAll(keys);
  if (keys.some(k => got[k] == null)) return null;
  return keys.map(k => got[k]).join("");
}

function cacheWrite_(sha, src) {
  const n = Math.ceil(src.length / BUNDLE_CACHE_CHUNK);
  const keys = cacheKeys_(sha, n);
  const obj = {};
  keys.forEach((k, i) => { obj[k] = src.slice(i * BUNDLE_CACHE_CHUNK, (i + 1) * BUNDLE_CACHE_CHUNK); });
  obj["cb_n_" + sha.slice(0, 16)] = String(n);
  obj["cb_t_" + sha.slice(0, 16)] = String(Date.now());
  try { CacheService.getScriptCache().putAll(obj, BUNDLE_CACHE_TTL); } catch (e) { /* кеш — лише прискорення */ }
}

// --------------------------------------------------
// Завантаження пакета
// --------------------------------------------------

function cloud_() {
  if (__cloud) return __cloud;

  const t0 = Date.now();
  const p = PropertiesService.getScriptProperties();
  const sha = p.getProperty(BP.sha);
  if (!sha)
    throw new Error("Хмарну частину ще не встановлено: меню «🏠 Domovyk → Налаштувати», крок 1.");

  let src = cacheRead_(sha);
  const from = src === null ? "drive" : "cache";
  if (src === null)
    src = DriveApp.getFileById(p.getProperty(BP.file)).getBlob().getDataAsString("UTF-8");
  const tRead = Date.now();

  // Хеш перевіряємо завжди: і Диск (його бачать інші застосунки й синхронізація ПК), і кеш.
  // Не збігся — змінений код не виконуємо, а відновлюємо ту саму версію з підписаного джерела.
  if (shellSha_(src) !== sha) {
    src = repairBundle_(from === "cache" ? "кеш" : "файл на Диску");
  }
  const tHash = Date.now();

  // З Диска — 2+ с (заміри 25.11), з кешу — ~0,1 с. Кеш живе до 6 год, тож оновлюємо його
  // заздалегідь (за 1 год до кінця) кодом, що вже в пам'яті, — повільний шлях лишається
  // лише на випадок, коли Google сам витіснить кеш.
  if (from === "drive") {
    cacheWrite_(sha, src);
  } else {
    const t = Number(CacheService.getScriptCache().get("cb_t_" + sha.slice(0, 16)) || 0);
    if (Date.now() - t > (BUNDLE_CACHE_TTL - 3600) * 1000) cacheWrite_(sha, src);
  }

  __cloud = new Function(src + "\n;return function (n) { return eval(n); };")();
  loadStat_(from, tRead - t0, tHash - tRead, Date.now() - tHash);
  return __cloud;
}

// --------------------------------------------------
// Цілісність: самовідновлення і перевірка файлу на Диску
// --------------------------------------------------

// Пакет не збігся з хешем у властивостях. Якщо в джерелі лежить саме ця версія (той самий SHA-256
// у підписаному маніфесті) — завантажуємо, перевіряємо, кладемо новим файлом і працюємо далі.
// Інакше — тривога і зупинка: змінений код не виконується ніколи.
function repairBundle_(where) {
  const p = PropertiesService.getScriptProperties();
  const sha = p.getProperty(BP.sha);
  const lock = LockService.getScriptLock();
  lock.waitLock(30000);
  try {
    // інший запуск міг уже відновити, поки чекали
    let cur = "";
    try { cur = DriveApp.getFileById(p.getProperty(BP.file)).getBlob().getDataAsString("UTF-8"); }
    catch (e) { /* файл видалено */ }
    if (shellSha_(cur) === sha) { cacheWrite_(sha, cur); return cur; }

    let man = null, why = "";
    try { man = fetchRelease_(); } catch (e) { why = "джерело недоступне: " + (e.message || e); }
    if (man && man.sha256 !== sha)
      why = "встановлено " + p.getProperty(BP.version) + ", а в джерелі — " + man.version +
            " (іншу версію без вашої згоди не ставимо)";
    if (why) {
      shellAlert_("⚠️ Domovyk: " + where + " — пакет хмарної частини змінено, код НЕ виконано. " +
                  "Відновити автоматично не вдалося: " + why + ". " +
                  "Відкрийте таблицю: «🏠 Domovyk → Оновити» або «Відкотити оновлення».");
      throw new Error("Пакет хмарної частини змінено — не виконую. Автовідновлення: " + why +
                      ". Скористайтеся «🏠 Domovyk → Оновити».");
    }

    const bytes = fetchBytes_(BUNDLE_SOURCE + man.file).getContent();
    if (bytes.length !== man.size || shellSha_(bytes) !== sha)
      throw new Error("Відновлення: завантажений пакет не збігся з підписаним маніфестом.");

    const file = bundleFolder_().createFile(
      Utilities.newBlob(bytes, "text/plain", "domovyk-cloud-" + man.version + ".js"));
    const old = p.getProperty(BP.file);
    p.setProperty(BP.file, file.getId());
    if (old && old !== p.getProperty(BP.prevFile)) {
      try { DriveApp.getFileById(old).setTrashed(true); } catch (e) { /* уже немає */ }
    }

    const src = Utilities.newBlob(bytes).getDataAsString("UTF-8");
    cacheWrite_(sha, src);
    shellAlert_("⚠️ Domovyk: " + where + " — пакет хмарної частини було змінено. Змінений код не " +
                "виконувався; версію " + man.version + " відновлено з підписаного джерела.");
    return src;
  } finally {
    lock.releaseLock();
  }
}

// Перевірка файлу на Диску повз кеш: щодня тригером і кнопкою в майстрі
function checkBundleIntegrity_() {
  const p = PropertiesService.getScriptProperties();
  const sha = p.getProperty(BP.sha);
  if (!sha) return { ok: false, message: "Хмарну частину ще не встановлено." };
  let src;
  try {
    src = DriveApp.getFileById(p.getProperty(BP.file)).getBlob().getDataAsString("UTF-8");
  } catch (e) {
    src = "";   // файл видалено — теж відновлюємо
  }
  if (shellSha_(src) === sha)
    return { ok: true, message: "Пакет на Диску цілий (версія " + p.getProperty(BP.version) + ")." };
  repairBundle_("файл на Диску");
  return { ok: true, repaired: true,
           message: "Пакет на Диску було змінено — відновлено з підписаного джерела. Повідомлення — у Telegram." };
}

function bundleIntegrityCheck() { checkBundleIntegrity_(); }   // обробник щоденного тригера

function fn_(name) {
  const f = cloud_()(name);
  if (typeof f !== "function") throw new Error("У пакеті немає функції " + name);
  return f;
}

// Заміри завантаження (останні 30) — для оцінки затримки; дивиться майстер
function loadStat_(from, readMs, hashMs, evalMs) {
  try {
    const cache = CacheService.getScriptCache();
    const list = JSON.parse(cache.get(LOAD_STATS_KEY) || "[]");
    list.push({ t: Date.now(), from: from, read: readMs, hash: hashMs, eval: evalMs });
    cache.put(LOAD_STATS_KEY, JSON.stringify(list.slice(-30)), BUNDLE_CACHE_TTL);
  } catch (e) { /* не критично */ }
}

function shellAlert_(text) {
  const p = PropertiesService.getScriptProperties();
  const token = p.getProperty("telegram_token");
  const chats = String(p.getProperty("telegram_chat") || "").split(",").map(x => x.trim()).filter(Boolean);
  if (!token || !chats.length) return;
  chats.forEach(chat => {
    try {
      UrlFetchApp.fetch("https://api.telegram.org/bot" + token + "/sendMessage",
        { method: "post", payload: { chat_id: chat, text: text }, muteHttpExceptions: true });
    } catch (e) { /* не критично */ }
  });
}

// --------------------------------------------------
// Входи
// --------------------------------------------------

function isOwner_() {
  try {
    const active = Session.getActiveUser().getEmail();
    return !!active && active === Session.getEffectiveUser().getEmail();
  } catch (e) {
    return false;
  }
}

function doPost(e) {
  return fn_("controllerPost_")(e);
}

function doGet(e) {
  // Чат за особистим ключем — у розгортанні для контролера (без входу)
  if (e && e.parameter && e.parameter.k) return fn_("chatPage_")(e);

  // Сторінки — лише власнику: у розгортанні «Усі» Google не називає користувача
  if (!isOwner_()) {
    return HtmlService.createHtmlOutput(
      '<meta name="viewport" content="width=device-width, initial-scale=1">' +
      '<div style="font:16px/1.5 system-ui,sans-serif;padding:24px;max-width:420px;margin:auto">' +
      '<h2>🏠 Domovyk</h2><p>Ця адреса — для контролера. Сторінки будинку відкриваються ' +
      'за адресою розгортання «Лише я».</p></div>').setTitle("Domovyk");
  }
  return fn_("pagesPage_")(e);
}

// Виклики зі сторінок (google.script.run → __gsr → api). Без входу — лише чат.
const PUBLIC_API = ["assistantChat", "assistantConfirm"];

function api(name, args) {
  if (typeof name !== "string" || !/^[A-Za-z][A-Za-z0-9]*$/.test(name))
    throw new Error("Невідома функція");
  if (!isOwner_() && PUBLIC_API.indexOf(name) < 0)
    throw new Error("Доступ лише власнику");
  return fn_(name).apply(null, Array.isArray(args) ? args : []);
}

// Тригери — обгортки (обробник тригера має бути глобальною функцією оболонки)
function watchdog()          { fn_("watchdog")(); }
function energyManagerTick() { fn_("energyManagerTick")(); }
function archiveHistory()    { fn_("archiveHistory")(); }

const DOMOVYK_TRIGGERS = [
  { fn: "watchdog",          minutes: 5 },
  { fn: "energyManagerTick", minutes: 15 },
  { fn: "archiveHistory",    hours: 1 },
  { fn: "bundleIntegrityCheck", days: 1 }   // цілісність пакета на Диску, повз кеш
];

function installTriggers_() {
  const wanted = DOMOVYK_TRIGGERS.map(t => t.fn);
  ScriptApp.getProjectTriggers()
    .filter(t => wanted.indexOf(t.getHandlerFunction()) >= 0)
    .forEach(t => ScriptApp.deleteTrigger(t));
  DOMOVYK_TRIGGERS.forEach(t => {
    const b = ScriptApp.newTrigger(t.fn).timeBased();
    (t.days ? b.everyDays(t.days).atHour(4) : t.hours ? b.everyHours(t.hours) : b.everyMinutes(t.minutes)).create();
  });
  return wanted;
}

// --------------------------------------------------
// Встановлення, оновлення, відкат
// --------------------------------------------------

function cmpVer_(a, b) {
  const pa = String(a).split(".").map(Number), pb = String(b).split(".").map(Number);
  for (let i = 0; i < Math.max(pa.length, pb.length); i++) {
    const d = (pa[i] || 0) - (pb[i] || 0);
    if (d) return d;
  }
  return 0;
}

function fetchBytes_(url) {
  // ?t= — повз кеш CDN: інакше маніфест і підпис можуть прийти з різних ревізій
  const r = UrlFetchApp.fetch(url + "?t=" + Date.now(), { muteHttpExceptions: true, followRedirects: true });
  if (r.getResponseCode() !== 200) throw new Error("Не вдалося завантажити " + url + " (" + r.getResponseCode() + ")");
  return r;
}

// Маніфест з перевіреним підписом
function fetchRelease_() {
  const mBytes = fetchBytes_(BUNDLE_SOURCE + "manifest.json").getContent();
  const sig = fetchBytes_(BUNDLE_SOURCE + "manifest.sig.b64").getContentText();
  if (!verifyReleaseSignature_(mBytes, sig))
    throw new Error("Підпис маніфесту неправильний — пакет відхилено.");
  return JSON.parse(Utilities.newBlob(mBytes).getDataAsString("UTF-8"));
}

function bundleFolder_() {
  const it = DriveApp.getFoldersByName(BUNDLE_FOLDER_NAME);
  return it.hasNext() ? it.next() : DriveApp.createFolder(BUNDLE_FOLDER_NAME);
}

function installRelease_(man) {
  const p = PropertiesService.getScriptProperties();
  const current = p.getProperty(BP.version);
  if (current && cmpVer_(man.version, current) < 0)
    throw new Error("Версія " + man.version + " старша за встановлену " + current + " — не встановлюю.");

  const bytes = fetchBytes_(BUNDLE_SOURCE + man.file).getContent();
  if (bytes.length !== man.size || shellSha_(bytes) !== man.sha256)
    throw new Error("Пакет не збігся з підписаним маніфестом — відхилено.");

  const file = bundleFolder_().createFile(
    Utilities.newBlob(bytes, "text/plain", "domovyk-cloud-" + man.version + ".js"));

  // попередній → для відкату; ще старіший — у кошик
  const oldPrev = p.getProperty(BP.prevFile);
  if (oldPrev && oldPrev !== p.getProperty(BP.file)) {
    try { DriveApp.getFileById(oldPrev).setTrashed(true); } catch (e) { /* уже немає */ }
  }
  if (p.getProperty(BP.sha)) {
    p.setProperties({
      [BP.prevSha]: p.getProperty(BP.sha),
      [BP.prevVer]: p.getProperty(BP.version),
      [BP.prevFile]: p.getProperty(BP.file)
    });
  }
  p.setProperties({ [BP.sha]: man.sha256, [BP.version]: man.version, [BP.file]: file.getId() });
  __cloud = null;
  return man.version;
}

function rollbackBundle_() {
  const p = PropertiesService.getScriptProperties();
  const prev = { sha: p.getProperty(BP.prevSha), ver: p.getProperty(BP.prevVer), file: p.getProperty(BP.prevFile) };
  if (!prev.sha) throw new Error("Попередньої версії немає.");

  // Перевіряємо ДО перемикання: змінений файл не має стати поточним
  let src = "";
  try { src = DriveApp.getFileById(prev.file).getBlob().getDataAsString("UTF-8"); } catch (e) { /* немає */ }
  if (shellSha_(src) !== prev.sha)
    throw new Error("Попередню версію " + prev.ver + " на Диску змінено або видалено — відкат неможливий. " +
                    "Поточна версія лишається.");
  const cur = { sha: p.getProperty(BP.sha), ver: p.getProperty(BP.version), file: p.getProperty(BP.file) };
  p.setProperties({
    [BP.sha]: prev.sha, [BP.version]: prev.ver, [BP.file]: prev.file,
    [BP.prevSha]: cur.sha, [BP.prevVer]: cur.ver, [BP.prevFile]: cur.file
  });
  __cloud = null;
  return prev.ver;
}
