// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
const QUEUE_PROPERTY = "command_queue";

function delete_que()
{
  
PropertiesService.getScriptProperties().deleteProperty('command_queue');
//PropertiesService.getScriptProperties().deleteProperty('watchdog_alerts');


}

function loadCommandQueue() {

  const raw =
    PropertiesService
      .getScriptProperties()
      .getProperty(QUEUE_PROPERTY);

  if (!raw)
    return [];

  try {
    return JSON.parse(raw);
  }
  catch (e) {
    return [];
  }
}

function saveCommandQueue(queue) {

  PropertiesService
    .getScriptProperties()
    .setProperty(
      QUEUE_PROPERTY,
      JSON.stringify(queue)
    );
}

function enqueueCommand(type, payload, controllerId)
{
  const queue =
    loadCommandQueue();

  // save_settings/save_scheduler
  const existing =
    queue.find(cmd =>
      cmd.status === "pending" &&
      cmd.type === type &&
      cmd.controllerId === controllerId
    );

  if (
    existing &&
    (
      type === "save_settings" ||
      type === "save_scheduler"
    )
  )
  {
    existing.payload = payload;
    existing.created = Date.now();

    saveCommandQueue(queue);

    return existing.id;
  }

  // set_control
  if (
    type === "set_control" &&
    payload &&
    payload.key
  )
  {
    const existingControl =
      queue.find(cmd =>
        cmd.status === "pending" &&
        cmd.type === "set_control" &&
        cmd.controllerId === controllerId &&
        cmd.payload &&
        cmd.payload.key === payload.key
      );

    if (existingControl)
    {
      existingControl.payload = payload;
      existingControl.created = Date.now();

      saveCommandQueue(queue);

      return existingControl.id;
    }
  }

  // універсальна перевірка дубля
  const payloadJson =
    JSON.stringify(payload || {});

  const duplicate =
    queue.find(cmd =>
      cmd.status === "pending" &&
      cmd.type === type &&
      cmd.controllerId === controllerId &&
      JSON.stringify(cmd.payload || {}) === payloadJson
    );

  if (duplicate)
    return duplicate.id;

  const cmd = {
    id: "cmd_" + Date.now(),
    type: type,
    created: Date.now(),
    status: "pending",
    payload: payload,
    controllerId: controllerId
  };

  queue.push(cmd);

  saveCommandQueue(queue);

  return cmd.id;
}

function getPendingCommands() {

  const queue =
    loadCommandQueue();

  return queue.filter(
    c => c.status === "pending"
  );
}

function acknowledgeCommand(cmdId) {

  let queue =
    loadCommandQueue();

  queue = queue.filter(
    c => c.id !== cmdId
  );

  saveCommandQueue(queue);

  return true;
}

function queueSaveSettings(
  controllerId,
  settings
) {
  return enqueueCommand(
    
    "save_settings",
    settings,
    controllerId
  );
}

function queueSaveScheduler(
  controllerId,
  events
)
{
  return enqueueCommand(
    
    "save_scheduler",
    {
      events: events
    },
    controllerId
  );
}

// Контролер бере прогноз Open-Meteo по HTTP зі своєї IP і шле його в наступному
// знімку (поле forecast). urls — лише http://api.open-meteo.com/…, sig — підпис
// конфігурації масивів, контролер повертає його разом із відповідями.
// Одна команда в черзі: нова замінює payload попередньої
function queueFetchForecast(controllerId, urls, sig)
{
  // Попередні fetch_forecast цього контролера прибираємо в будь-якому статусі:
  // стара прошивка відповідає на невідому команду помилкою, і без цього
  // в черзі щогодини лишалась би ще одна
  const queue =
    loadCommandQueue().filter(cmd =>
      !(cmd.type === "fetch_forecast" && cmd.controllerId === controllerId)
    );

  saveCommandQueue(queue);

  return enqueueCommand("fetch_forecast", { urls: urls, sig: sig }, controllerId);
}

function queueControl(
  controllerId,
  controlKey,
  state
) {

  return enqueueCommand(
    "set_control",
    {
      key: controlKey,
      value: state
    },
    controllerId
  );
}

function queueRestartController(controllerId)
{
  return enqueueCommand(
    "restart",
    {},
    controllerId
  );
}

function acknowledgeCommands(ids)
{
  const props =
    PropertiesService.getScriptProperties();

  let queue =
    JSON.parse(
      props.getProperty("command_queue") || "[]"
    );

  queue = queue.filter(
    cmd => !ids.includes(cmd.id)
  );

  props.setProperty(
    "command_queue",
    JSON.stringify(queue)
  );
}