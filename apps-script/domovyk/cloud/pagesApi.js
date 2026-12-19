// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
function serverGetWeatherConfig() {
  
  return getWeatherConfig();
}

function serverGetStatus() {
 
  return getStatus();
}

function serverGetControllers(){
 
 const data = getControllers();
 return data;
}

function serverGetHistory(key,date){
 
  return getHistory(
      key,
      date
    );
}

function serverGetSchedulerData(id){
 
 return getSchedulerData(id);
}

function serverqueueSaveScheduler(id,schedules){
 
 return queueSaveScheduler(id,schedules);
}

function serverForgetController(id){

 return forgetController(id);
}

function serverGetSettingsData(id){
 
 return getSettingsData(id);
}

function serverqueueSaveSettings(id,settings){
 
 return queueSaveSettings(id,settings);
}


function serverqueueControl(controllerId,control,settingsPayload){
 
 return queueControl(controllerId,control,settingsPayload);
}


 function servertest(){

  Logger.log(serverGetStatus());
 }


// ================== Енергоменеджер ==================

function serverGetEnergyConfig(controllerId) {

  return getEnergyConfig(controllerId);
}

function serverSaveEnergyConfig(controllerId, config) {

  return saveEnergyConfig(controllerId, config);
}

function serverGetEnergyStatus(controllerId) {

  return getEnergyStatus(controllerId);
}

function serverGetValuesList(controllerId) {

  return getValuesList(controllerId);
}

function serverGetControlsListForEnergy(controllerId) {

  return getControlsListForEnergy(controllerId);
}

// SmartESS: облікові дані лише записуються — назад повертається
// тільки логін і прапорці «задано»
function serverGetSmartEssInfo() {

  return getSmartEssCredsInfo();
}

function serverSaveSmartEssCreds(update) {

  return saveSmartEssCreds(update);
}

function serverDeleteSmartEssCreds() {

  return deleteSmartEssCreds();
}

function serverTestSmartEss() {

  return testSmartEssConnection();
}

// Доступи OAuth Apps Script визначає за кодом цього проєкту, а не бібліотеки:
// без згадки UrlFetchApp запити SmartESS з бібліотеки падають
// «You do not have permission to call UrlFetchApp.fetch». Google питає дозвіл
// лише під функцію, що запускається, тож після появи нового доступу цю функцію
// треба один раз запустити в редакторі (без «_» у кінці — інакше її не видно в списку).
// Діагностика: які хмарні елементи лежать у cloud_status (лише id, назва,
// іконка, вигляд) — запускати з редактора, результат у журналі виконання
function debugCloudStatusItems() {

  const items = getStatus()
    .filter(c => c.controllerId === "cloud")
    .flatMap(c => c.status || [])
    .map(i => [i.id, i.label, i.icon, i.view, i.status].join(" | "));

  Logger.log(items.join("\n"));
}

// Діагностика: коли востаннє вдався прогноз Open-Meteo (кеш картки й історія за датою)
function debugForecastTimes() {

  getControllers().forEach(c => {
    const st = getEnergyStatus(c.id);
    if (!st) return;

    const fmt = ts => ts ? Utilities.formatDate(new Date(ts), "Europe/Kyiv", "dd.MM HH:mm") : "—";

    Logger.log(c.id + ": кеш картки " + fmt(st.forecastCache && st.forecastCache.ts));

    Object.keys(st.forecastHistory || {}).sort().forEach(d => {
      const h = st.forecastHistory[d];
      Logger.log("  " + d + ": оновлено " + fmt(h.ts) +
        ", " + (h.kWh || 0).toFixed(1) + " кВт·год" +
        (h.decisionKWh !== undefined ? ", рішення " + h.decisionKWh.toFixed(1) : ""));
    });
  });
}

function authorizeExternalRequests() {

  UrlFetchApp.fetch("https://web.dessmonitor.com/");
}

// ================== Магазин застосунків ==================

function serverGetStoreApps() {

  return listStoreApps();
}

// Сторінка магазину — усе одним викликом замість ~14
function serverGetStoreBundle(controllerId) {

  return getStoreBundle(controllerId);
}

function serverGetStoreControllerData(controllerId) {

  return getStoreControllerData(controllerId);
}

function serverGetAllAppInstances(controllerId) {

  return getAllAppInstancesForController(controllerId);
}

function serverGetAppsFolderUrl() {

  return getAppsFolderUrl();
}

// Republish усіх збережених інстансів на дешборд одразу, без
// очікування власного тіка/наступного збереження кожного —
// потрібно після оновлення форми item (нові поля з'являються лише
// в тому, що republish-иться заново).
function serverRefreshAllPublishedStatuses() {

  refreshAllPublishedStatuses();

  return { ok: true };
}

function serverGetAppInstances(appId, controllerId) {

  return getAppInstances(appId, controllerId);
}

function serverSaveAppInstance(appId, controllerId, instance) {

  return saveAppInstance(appId, controllerId, instance);
}

function serverDeleteAppInstance(appId, controllerId, instanceId) {

  deleteAppInstance(appId, controllerId, instanceId);

  return { ok: true };
}

// Список values/controls на контролер — уже узагальнений у
// бібліотеці (лишився з "Energy"-назвою з історичних причин),
// перевикористовуємо для генерик-форм магазину.
function serverGetValuesListForStore(controllerId) {

  return getValuesList(controllerId);
}

function serverGetControlsListForStore(controllerId) {

  return getControlsListForEnergy(controllerId);
}


// ================== Чат-помічник: доступ ==================

function serverAssistantGetConfig() {
  return assistantGetConfig();
}

function serverAssistantSaveConfig(cfg) {
  return assistantSaveConfig(cfg);
}

function serverAssistantListKeys() {
  return assistantListKeys();
}

function serverAssistantAddKey(name) {
  return assistantAddKey(name);
}

function serverAssistantRevokeKey(id) {
  return assistantRevokeKey(id);
}

function serverAssistantGetLog() {
  return assistantGetLog();
}

// ================== Читання значень ззовні (readApi.js) ==================

function serverReadAccessGet() {
  return readAccessGet();
}

function serverReadAccessSaveAllow(allow) {
  return readAccessSaveAllow(allow);
}

function serverReadAccessNewKey() {
  return readAccessNewKey();
}

function serverReadAccessDisable() {
  return readAccessDisable();
}
