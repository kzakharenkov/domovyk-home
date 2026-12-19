// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// ============================================================
// Меню «🏠 Domovyk» і майстер «Налаштувати» (бічна панель wizard.html).
// Функції без «_» у кінці викликає панель через google.script.run.
// Кожен крок показує стан і повторюється; секрети — лише у властивостях скрипта.
// ============================================================

const DEPLOY_PROP = { controller: "deploy_controller_id", pages: "deploy_pages_id" };
const CONTROLLER_KEY_PROP = "controller_key_sha256";
const RUNNER_KEY_PROP = "runner_key_sha256";     // ключ окремого проєкту «конструктор» (cloud/customAppApi.js)

function onOpen() {
  SpreadsheetApp.getUi()
    .createMenu("🏠 Domovyk")
    .addItem("Налаштувати", "showWizard")
    .addItem("Оновити", "showUpdate")
    .addSeparator()
    .addItem("Відкотити оновлення", "confirmRollback")
    .addToUi();
}

function showPanel_(mode, title) {
  // Без шаблону: шаблонна обробка ламала JS панелі (SyntaxError у браузері, 25.11).
  // Режим — окремим скриптом перед сторінкою.
  const out = HtmlService.createHtmlOutput("<script>window.WIZARD_MODE = " + JSON.stringify(mode) + ";</script>")
    .append(HtmlService.createHtmlOutputFromFile("wizard").getContent())
    .setTitle(title);
  SpreadsheetApp.getUi().showSidebar(out);
}

function showWizard() { showPanel_("setup", "Domovyk — налаштування"); }
function showUpdate() { showPanel_("update", "Domovyk — оновлення"); }

function confirmRollback() {
  const ui = SpreadsheetApp.getUi();
  const r = ui.alert("Відкотити оновлення",
    "Повернути попередню версію хмарної частини? Налаштування, дані й адреси не зміняться.",
    ui.ButtonSet.YES_NO);
  if (r !== ui.Button.YES) return;
  try {
    ui.alert("Готово: версія " + rollbackBundle_() + ".");
  } catch (e) {
    ui.alert("Не вдалося: " + (e.message || e));
  }
}

// --------------------------------------------------
// Стан кроків
// --------------------------------------------------

function wizardState() {
  const p = PropertiesService.getScriptProperties();
  return {
    version: p.getProperty(BP.version) || "",
    telegram: { hasToken: !!p.getProperty("telegram_token"), hasChat: !!p.getProperty("telegram_chat"), chats: savedChats_() },
    controllerId: p.getProperty(DEPLOY_PROP.controller) || "",
    pagesId: p.getProperty(DEPLOY_PROP.pages) || "",
    hasKey: !!p.getProperty(CONTROLLER_KEY_PROP),
    hasRunnerKey: !!p.getProperty(RUNNER_KEY_PROP),
    controllers: wizardControllers_(),
    editorUrl: "https://script.google.com/d/" + ScriptApp.getScriptId() + "/edit"
  };
}

// --------------------------------------------------
// Крок 1: хмарна частина (підписаний пакет)
// --------------------------------------------------

function wizardCheckBundle() { return checkBundleIntegrity_(); }

function wizardInstall() {
  const v = installRelease_(fetchRelease_());
  return { version: v };
}

// --------------------------------------------------
// Крок 2: Telegram
// --------------------------------------------------

function tgApi_(token, method, payload) {
  const res = UrlFetchApp.fetch("https://api.telegram.org/bot" + token + "/" + method, {
    method: "post", payload: payload || {}, muteHttpExceptions: true
  });
  const j = JSON.parse(res.getContentText() || "{}");
  if (!j.ok) throw new Error(j.description || ("Telegram " + res.getResponseCode()));
  return j.result;
}

function wizardSaveTelegramToken(token) {
  token = String(token || "").trim();
  if (!/^\d{6,12}:[A-Za-z0-9_-]{30,}$/.test(token))
    throw new Error("Це не схоже на токен бота. Візьміть його в @BotFather → /mybots → API Token.");
  const me = tgApi_(token, "getMe");
  PropertiesService.getScriptProperties().setProperty("telegram_token", token);
  return { bot: me.username };
}

// Чати: властивість telegram_chat — ID через кому (сповіщення йдуть у всі), назви — telegram_chat_titles.
const TG_TITLES_PROP = "telegram_chat_titles";

function chatTitle_(c) {
  return c.title || [c.first_name, c.last_name].filter(Boolean).join(" ") || (c.username ? "@" + c.username : String(c.id));
}

function savedChats_() {
  const p = PropertiesService.getScriptProperties();
  const titles = JSON.parse(p.getProperty(TG_TITLES_PROP) || "{}");
  return String(p.getProperty("telegram_chat") || "").split(",").map(s => s.trim()).filter(Boolean)
    .map(id => ({ id: id, title: titles[id] || "" }));
}

// Збережені чати + усі, де бот бачив повідомлення (особисті, групи, канали; група → супергрупа — новий id)
function wizardTelegramChats() {
  const token = PropertiesService.getScriptProperties().getProperty("telegram_token");
  if (!token) throw new Error("Спершу збережіть токен бота.");
  const found = {};
  let webhook = false;
  try {
    tgApi_(token, "getUpdates", { limit: 100, timeout: 0 }).forEach(u => {
      const m = u.message || u.edited_message || u.channel_post || u.my_chat_member;
      if (!m || !m.chat) return;
      const id = String((u.message && u.message.migrate_to_chat_id) || m.chat.id);
      found[id] = { id: id, title: chatTitle_(m.chat), type: m.chat.type };
    });
  } catch (e) {
    // у бота webhook (напр. стара хмара) — список недоступний, лишається ручний ID
    if (/webhook/i.test(String(e.message || e))) webhook = true; else throw e;
  }
  return { saved: savedChats_(), found: Object.keys(found).map(k => found[k]), webhook: webhook };
}

// Зберегти вибрані чати: у кожен — перевірочне повідомлення; зберігаються лише ті, куди воно дійшло
function wizardSaveTelegramChats(ids) {
  const p = PropertiesService.getScriptProperties();
  const token = p.getProperty("telegram_token");
  if (!token) throw new Error("Спершу збережіть токен бота.");
  const titles = JSON.parse(p.getProperty(TG_TITLES_PROP) || "{}");
  const ok = [], failed = [];
  [...new Set((ids || []).map(x => String(x).trim()).filter(x => /^-?\d{3,20}$/.test(x)))].forEach(id => {
    try {
      const r = tgApi_(token, "sendMessage", { chat_id: id, text: "✅ Domovyk: сповіщення будуть надходити сюди." });
      titles[id] = chatTitle_(r.chat);
      ok.push({ id: id, title: titles[id] });
    } catch (e) {
      failed.push(id + ": " + (e.message || e));
    }
  });
  if (!ok.length) throw new Error("Жоден чат не підійшов:\n" + failed.join("\n") +
    "\nНапишіть боту в особисті (Start) або додайте його в групу й повторіть.");
  p.setProperties({ telegram_chat: ok.map(c => c.id).join(","), [TG_TITLES_PROP]: JSON.stringify(titles) });
  return { saved: ok, failed: failed };
}

// --------------------------------------------------
// Крок 3: два розгортання (вручну, адреси вставляє користувач)
// --------------------------------------------------

function deploymentIdFrom_(url) {
  const m = String(url || "").match(/\/macros\/s\/([A-Za-z0-9_-]{20,})\/(exec|dev)/);
  return m ? m[1] : "";
}

function wizardSaveDeployments(controllerUrl, pagesUrl) {
  const c = deploymentIdFrom_(controllerUrl);
  const pg = deploymentIdFrom_(pagesUrl);
  if (!c || !pg) throw new Error("Потрібні дві адреси виду https://script.google.com/macros/s/…/exec");
  if (c === pg) throw new Error("Адреси однакові — потрібні два різні розгортання.");

  // Розгортання для контролера має відкриватися без входу
  const r = UrlFetchApp.fetch("https://script.google.com/macros/s/" + c + "/exec",
                              { muteHttpExceptions: true, followRedirects: true });
  if (r.getResponseCode() !== 200 || /accounts\.google\.com/.test(r.getContentText().slice(0, 3000)))
    throw new Error("Адреса для контролера просить вхід — у цьому розгортанні доступ має бути «Усі».");

  PropertiesService.getScriptProperties().setProperties({
    [DEPLOY_PROP.controller]: c, [DEPLOY_PROP.pages]: pg
  });
  return { triggers: installTriggers_() };
}

// --------------------------------------------------
// Крок 4: ключ контролера (показуємо один раз — у властивостях лише SHA-256)
// --------------------------------------------------

function wizardNewControllerKey() {
  const p = PropertiesService.getScriptProperties();
  const dep = p.getProperty(DEPLOY_PROP.controller);
  if (!dep) throw new Error("Спершу збережіть адреси розгортань (крок 3).");
  const key = Utilities.getUuid().replace(/-/g, "") + Utilities.getUuid().replace(/-/g, "").slice(0, 16);
  p.setProperty(CONTROLLER_KEY_PROP, shellSha_(key));
  return { deploymentId: dep, key: key };
}

// --------------------------------------------------
// Крок 6 (за бажанням): конструктор додатків — окремий проєкт зі своїм ключем,
// щоб вставлений код не бачив секретів цієї таблиці
// --------------------------------------------------

function wizardNewRunnerKey() {
  const p = PropertiesService.getScriptProperties();
  const dep = p.getProperty(DEPLOY_PROP.controller);
  if (!dep) throw new Error("Спершу збережіть адреси розгортань (крок 3).");
  const key = Utilities.getUuid().replace(/-/g, "") + Utilities.getUuid().replace(/-/g, "").slice(0, 16);
  p.setProperty(RUNNER_KEY_PROP, shellSha_(key));
  return { url: "https:" + "/" + "/script.google.com/macros/s/" + dep + "/exec", key: key };
}

// --------------------------------------------------
// Крок 5: контролер на зв'язку + заміри завантаження пакета
// --------------------------------------------------

function wizardControllers_() {
  const list = JSON.parse(PropertiesService.getScriptProperties().getProperty("last_status") || "[]");
  const now = Date.now();
  return list.map(c => ({
    id: c.controllerId || "?",
    minutesAgo: c.lastUpdate ? Math.round((now - new Date(c.lastUpdate).getTime()) / 60000) : null
  }));
}

function wizardCheckController() { return wizardControllers_(); }

function wizardLoadStats() {
  return JSON.parse(CacheService.getScriptCache().get(LOAD_STATS_KEY) || "[]");
}

// --------------------------------------------------
// Оновлення
// --------------------------------------------------

function wizardUpdatePreview() {
  const man = fetchRelease_();
  const current = PropertiesService.getScriptProperties().getProperty(BP.version) || "";
  return {
    current: current,
    next: man.version,
    changes: man.changes || [],
    newer: !current || cmpVer_(man.version, current) > 0,
    size: man.size
  };
}

function wizardUpdateApply() {
  return { version: installRelease_(fetchRelease_()) };
}
