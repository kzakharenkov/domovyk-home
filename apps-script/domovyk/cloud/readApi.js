// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// ============================================================
// Читання значень ззовні (з 1.2.10): інший скрипт (напр. повідомлення громади в іншому акаунті Google)
// раз на хвилину бере кілька значень з останнього знімка контролера — без керування й без секретів.
//
//   POST на адресу розгортання {"type":"read_values","key":"<ключ>"}
//   → {"result":"ok","values":[{"controller","key","label","value","valid","ageMin"}]}
//
// Ключ — свій (не ключ контролера й не конструктора: ті керують реле); у властивостях — лише SHA-256.
// Віддаємо тільки значення зі списку, який власник позначив на сторінці налаштувань.
// Бібліотеку з іншого акаунта підключити не можна — тому окремий запит.
// ============================================================

const READ_ACCESS_PROP = "read_access";       // {hash, created, lastUsed, allow:["<controllerId>/<key>", …]}
const READ_ALLOW_MAX = 20;                     // значень у списку
const READ_USED_EVERY_MS = 60 * 60 * 1000;     // «останній запит» пишемо не частіше разу на годину

function readOut_(obj) {
  return ContentService.createTextOutput(JSON.stringify(obj)).setMimeType(ContentService.MimeType.JSON);
}

function readSha_(s) {
  return Utilities.computeDigest(Utilities.DigestAlgorithm.SHA_256, String(s), Utilities.Charset.UTF_8)
    .map(b => ((b + 256) % 256).toString(16).padStart(2, "0")).join("");
}

function readLoad_() {
  try { return JSON.parse(PropertiesService.getScriptProperties().getProperty(READ_ACCESS_PROP) || "{}"); }
  catch (e) { return {}; }
}

function readSave_(cfg) {
  PropertiesService.getScriptProperties().setProperty(READ_ACCESS_PROP, JSON.stringify(cfg));
}

function readRequireOwner_() {
  const active = Session.getActiveUser().getEmail();
  if (!active || active !== Session.getEffectiveUser().getEmail())
    throw new Error("Лише для власника");
}

function readStatus_() {
  try { return JSON.parse(PropertiesService.getScriptProperties().getProperty("last_status") || "[]"); }
  catch (e) { return []; }
}

// ---------------------------------------------------------------- запит ззовні

function readValuesApi_(data) {
  const cfg = readLoad_();
  if (!cfg.hash || readSha_(data.key || "") !== cfg.hash)
    return readOut_({ result: "error", message: "bad read key" });

  const allow = {};
  (cfg.allow || []).forEach(a => { allow[a] = true; });

  const now = Date.now();
  const values = [];
  readStatus_().forEach(c => {
    const list = (c.values && c.values.values) || [];
    const ageMin = c.lastUpdate ? Math.round((now - new Date(c.lastUpdate).getTime()) / 60000) : null;
    list.forEach(v => {
      if (!allow[c.controllerId + "/" + v.key]) return;
      values.push({ controller: c.controllerId, key: v.key, label: v.label, value: v.value, valid: !!v.valid, ageMin: ageMin });
    });
  });

  if (!cfg.lastUsed || now - new Date(cfg.lastUsed).getTime() > READ_USED_EVERY_MS) {
    cfg.lastUsed = new Date(now).toISOString();
    readSave_(cfg);
  }

  return readOut_({ result: "ok", values: values });
}

// ---------------------------------------------------------------- сторінка налаштувань (власник)

// Стан доступу й усі значення контролерів, щоб позначити дозволені
function readAccessGet() {
  readRequireOwner_();
  const cfg = readLoad_();
  return {
    enabled: !!cfg.hash,
    created: cfg.created || null,
    lastUsed: cfg.lastUsed || null,
    allow: cfg.allow || [],
    url: asstBaseUrl_(),
    controllers: readStatus_().map(c => ({
      id: c.controllerId,
      name: c.name || c.controllerId,
      values: ((c.values && c.values.values) || []).map(v => ({ key: v.key, label: v.label, value: v.value, valid: !!v.valid }))
    }))
  };
}

function readAccessSaveAllow(allow) {
  readRequireOwner_();
  if (!Array.isArray(allow)) throw new Error("Список значень");
  const clean = allow.map(String).filter(a => /^[^/]{1,64}\/[0-9]{1,10}$/.test(a));
  if (clean.length > READ_ALLOW_MAX) throw new Error("Не більше " + READ_ALLOW_MAX + " значень");
  const cfg = readLoad_();
  cfg.allow = [...new Set(clean)];
  readSave_(cfg);
  return cfg.allow.length;
}

// Новий ключ показується ОДИН раз; попередній перестає діяти
function readAccessNewKey() {
  readRequireOwner_();
  const key = Utilities.getUuid().replace(/-/g, "") + Utilities.getUuid().replace(/-/g, "").slice(0, 16);
  const cfg = readLoad_();
  cfg.hash = readSha_(key);
  cfg.created = new Date().toISOString();
  cfg.lastUsed = null;
  readSave_(cfg);
  return { key: key, url: asstBaseUrl_() };
}

function readAccessDisable() {
  readRequireOwner_();
  const cfg = readLoad_();
  delete cfg.hash;
  delete cfg.created;
  delete cfg.lastUsed;
  readSave_(cfg);
  return true;
}
