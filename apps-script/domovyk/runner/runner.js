// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// ============================================================
// Domovyk — конструктор додатків: виконавець коду користувача.
//
// Окремий проєкт (своя таблиця «Domovyk — конструктор»), щоб вставлений код НЕ мав доступу
// до секретів основної хмари (Telegram, SmartESS, ключі). Тут лише адреса основної хмари
// (розгортання для контролера) і ключ конструктора — їх видає майстер основної таблиці.
//
// Прохід (тригер кожні 5 хв): запит «tick» → для кожного увімкненого додатка виконати код
// з ctx → один запит «commit» з усіма діями. Перевіряє дії основна хмара
// (apps-script/domovyk/cloud/customAppApi.js).
//
// Контракт ctx — як у старому customAppRunner (магазин генерує під нього підказку для ШІ):
//   controllerId, instance, getValues(), getControls(), queueControl(key, 0|1|об'єкт),
//   sendTelegram(text), getState(), setState(state), publishStatus(status)
// ============================================================

const RUNNER_PROPS = { url: "domovyk_controller_url", key: "domovyk_runner_key" };
const RUNNER_TRIGGER = "customAppRunnerTick";

function onOpen() {
  SpreadsheetApp.getUi()
    .createMenu("🧩 Domovyk конструктор")
    .addItem("Підключити до основної хмари", "connectRunner")
    .addItem("Виконати зараз", "runNow")
    .addToUi();
}

function connectRunner() {
  const ui = SpreadsheetApp.getUi();
  const u = ui.prompt("Підключення",
    "Адреса для контролера з майстра основної таблиці (крок «Конструктор»), …/exec:", ui.ButtonSet.OK_CANCEL);
  if (u.getSelectedButton() !== ui.Button.OK) return;
  const k = ui.prompt("Підключення", "Ключ конструктора з того самого кроку:", ui.ButtonSet.OK_CANCEL);
  if (k.getSelectedButton() !== ui.Button.OK) return;

  const url = u.getResponseText().trim();
  const key = k.getResponseText().trim();
  if (!/^https:\/\/script\.google\.com\/macros\/s\/[\w-]+\/exec$/.test(url)) {
    ui.alert("Адреса має бути виду https://script.google.com/macros/s/…/exec");
    return;
  }

  PropertiesService.getScriptProperties().setProperties({ [RUNNER_PROPS.url]: url, [RUNNER_PROPS.key]: key });
  try {
    const r = runnerCall_({ op: "tick" });
    installRunnerTrigger_();
    ui.alert("Підключено. Увімкнених додатків конструктора: " + r.instances.length +
             ". Вони виконуватимуться кожні 5 хвилин.");
  } catch (e) {
    ui.alert("Не вдалося підключитись: " + (e.message || e));
  }
}

function runNow() {
  const r = customAppRunnerTick();
  SpreadsheetApp.getUi().alert("Виконано додатків: " + r.ran + ", дій: " + r.actions +
    (r.rejected.length ? "\nВідхилено:\n" + r.rejected.join("\n") : ""));
}

function installRunnerTrigger_() {
  ScriptApp.getProjectTriggers()
    .filter(t => t.getHandlerFunction() === RUNNER_TRIGGER)
    .forEach(t => ScriptApp.deleteTrigger(t));
  ScriptApp.newTrigger(RUNNER_TRIGGER).timeBased().everyMinutes(5).create();
}

function runnerCall_(body) {
  const p = PropertiesService.getScriptProperties();
  const url = p.getProperty(RUNNER_PROPS.url);
  if (!url) throw new Error("Конструктор не підключено: меню «🧩 Domovyk конструктор → Підключити».");
  const res = UrlFetchApp.fetch(url, {
    method: "post",
    contentType: "application/json",
    payload: JSON.stringify(Object.assign({ type: "custom_app_runner", key: p.getProperty(RUNNER_PROPS.key) }, body)),
    muteHttpExceptions: true,
    followRedirects: true
  });
  let j;
  try { j = JSON.parse(res.getContentText()); } catch (e) { throw new Error("Відповідь не JSON (" + res.getResponseCode() + ")"); }
  if (j.result !== "ok") throw new Error(j.message || "помилка");
  return j;
}

// --------------------------------------------------
// Прохід
// --------------------------------------------------

function customAppRunnerTick() {
  const work = runnerCall_({ op: "tick" });
  const byCtl = {};
  (work.controllers || []).forEach(c => { byCtl[c.id] = c; });

  const actions = [];
  let ran = 0;
  (work.instances || []).forEach(inst => {
    const code = String(inst.code || "").trim();
    if (!code) return;                 // код ще не вставлено
    ran++;
    runInstance_(inst, code, byCtl[inst.controllerId] || { values: [], controls: [] }, actions);
  });

  let res = { done: 0, rejected: [] };
  if (actions.length) res = runnerCall_({ op: "commit", actions: actions });
  if (res.rejected && res.rejected.length) console.warn("Відхилено: " + res.rejected.join("; "));
  return { ran: ran, actions: actions.length, rejected: res.rejected || [] };
}

function runInstance_(inst, code, ctl, actions) {
  const base = { controllerId: inst.controllerId, instanceId: inst.id };
  const act = a => actions.push(Object.assign({}, base, a));
  let state = inst.state;
  let stateChanged = false;

  const ctx = {
    controllerId: inst.controllerId,
    instance: inst,
    getValues: () => ctl.values,
    getControls: () => ctl.controls,
    queueControl: (key, value) => act({ t: "control", key: key, value: value }),
    sendTelegram: text => act({ t: "telegram", text: String(text) }),
    getState: () => state,
    setState: s => { state = s; stateChanged = true; },
    publishStatus: st => act({ t: "status", status: st || {} })
  };

  let fn;
  try {
    fn = new Function("ctx", code + "\nreturn runCustomApp(ctx);");
  } catch (e) {
    console.error(inst.id + ": помилка компіляції: " + e);
    act({ t: "status", status: { online: true, status: "ERROR", value: "Помилка коду", defaultIcon: "fa-triangle-exclamation" } });
    return;
  }

  try {
    fn(ctx);
  } catch (e) {
    console.error(inst.id + ": помилка виконання: " + e);
    act({ t: "status", status: { online: true, status: "ERROR", value: "Помилка виконання", defaultIcon: "fa-wand-magic-sparkles" } });
  }

  if (stateChanged) act({ t: "state", state: state });
}
