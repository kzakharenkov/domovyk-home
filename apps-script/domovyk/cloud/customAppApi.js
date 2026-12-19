// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// ============================================================
// Вікно для конструктора додатків (окремий проєкт «Domovyk — конструктор»,
// apps-script/domovyk/runner/). Код користувача виконується ТАМ, а не тут: у цього
// проєкту — секрети (Telegram, SmartESS, ключі), у виконавця — лише свій ключ.
//
// Два запити на прохід виконавця (POST на розгортання контролера, type "custom_app_runner"):
//   op "tick"   — увімкнені додатки конструктора, їхній стан, значення й керування контролерів;
//   op "commit" — результати: стан, статус картки, команди реле, повідомлення в Telegram.
// Кожну дію перевіряємо: додаток увімкнений і справді «custom_app», керування існує, ліміти.
// Ключ — SHA-256 у властивостях (майстер «Налаштувати», крок «Конструктор»).
// ============================================================

const RUNNER_KEY_HASH_PROP = "runner_key_sha256";
const RUNNER_MAX_ACTIONS = 50;      // дій за один прохід
const RUNNER_MAX_TG = 1000;         // символів у повідомленні Telegram
const RUNNER_MAX_STATE = 8000;      // символів JSON стану одного додатка

function runnerOut_(obj) {
  return ContentService.createTextOutput(JSON.stringify(obj)).setMimeType(ContentService.MimeType.JSON);
}

function customAppRunnerApi_(data) {
  const want = PropertiesService.getScriptProperties().getProperty(RUNNER_KEY_HASH_PROP);
  if (!want || sha256Hex_(String(data.key || "")) !== want)
    return runnerOut_({ result: "error", message: "bad runner key" });

  if (data.op === "tick") return runnerOut_(runnerTick_());
  if (data.op === "commit") return runnerOut_(runnerCommit_(data.actions));
  return runnerOut_({ result: "error", message: "unknown op" });
}

function runnerTick_() {
  registerCustomAppType();
  const instances = getEnabledInstancesForAllControllers(CUSTOM_APP_ID);
  const ids = [...new Set(instances.map(i => i.controllerId))];
  return {
    result: "ok",
    instances: instances.map(i => Object.assign({}, i, {
      state: getInstanceState(CUSTOM_APP_ID, i.controllerId, i.id)
    })),
    controllers: ids.map(id => ({
      id: id,
      values: getValuesList(id),
      controls: getControlsListForEnergy(id)
    }))
  };
}

function runnerCommit_(actions) {
  if (!Array.isArray(actions)) return { result: "error", message: "actions" };
  if (actions.length > RUNNER_MAX_ACTIONS) actions = actions.slice(0, RUNNER_MAX_ACTIONS);

  // дозволені додатки: лише увімкнені custom_app — за ключем controllerId/instanceId
  const enabled = {};
  getEnabledInstancesForAllControllers(CUSTOM_APP_ID).forEach(i => { enabled[i.controllerId + "/" + i.id] = i; });
  const controlsOf = {};
  const done = [], rejected = [];

  actions.forEach((a, n) => {
    const inst = a && enabled[a.controllerId + "/" + a.instanceId];
    if (!inst) { rejected.push(n + ": додаток не знайдено або вимкнено"); return; }

    switch (a.t) {
      case "state": {
        const json = JSON.stringify(a.state === undefined ? null : a.state);
        if (json.length > RUNNER_MAX_STATE) { rejected.push(n + ": стан завеликий"); return; }
        saveInstanceState(CUSTOM_APP_ID, inst.controllerId, inst.id, JSON.parse(json));
        break;
      }
      case "status":
        publishInstanceStatus(CUSTOM_APP_ID, inst.controllerId, inst, a.status || {});
        break;
      case "control": {
        const list = controlsOf[inst.controllerId] ||
                     (controlsOf[inst.controllerId] = getControlsListForEnergy(inst.controllerId));
        if (!list.some(c => String(c.key) === String(a.key))) { rejected.push(n + ": немає керування " + a.key); return; }
        const v = a.value;
        const value = v !== null && typeof v === "object" ? v : { state: Number(v) || 0 };
        queueControl(inst.controllerId, a.key, value);
        break;
      }
      case "telegram":
        sendTelegram(String(a.text || "").slice(0, RUNNER_MAX_TG));
        break;
      default:
        rejected.push(n + ": невідома дія " + a.t);
        return;
    }
    done.push(n);
  });

  return { result: "ok", done: done.length, rejected: rejected };
}
