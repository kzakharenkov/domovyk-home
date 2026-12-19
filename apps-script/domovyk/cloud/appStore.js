// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// ============================================================
// Магазин застосунків: реєстр типів (каталог) + інстанси
// налаштувань на контролер.
//
// Зберігається у властивостях цієї бібліотеки (cloudless), бо
// PropertiesService застосунку, що викликає бібліотечну функцію,
// тут недоступний — властивості завжди належать скрипту, який
// їх реально читає/пише, а не тому, хто його покликав.
//
// Кожен застосунок магазину — окремий standalone Apps Script
// проєкт (свій scriptId), що залежить від бібліотеки cloudless і
// фізично лежить у папці Drive, яку повертає ensureAppsFolder().
// Проєкт реєструє себе викликом registerApp() на початку свого
// тіка, передаючи driveFileId: ScriptApp.getScriptId() (для
// standalone-скрипта id проєкту збігається з id файлу на Drive).
// ============================================================

const APPS_FOLDER_PROPERTY    = "apps_folder_id";
const APPS_CATALOG_PROPERTY   = "app_catalog";
const APPS_INSTANCES_PROPERTY = "app_instances";
const APPS_STATE_PROPERTY     = "app_state";
const APPS_INSTANCE_STATE_PROPERTY = "app_instance_state";

const APPS_FOLDER_NAME = "Cloudless Apps";

// --------------------------------------------------
// Допоміжне: JSON-властивість зі значенням за замовчуванням
// --------------------------------------------------

function loadJsonProperty_(key, fallback) {

  const json =
    PropertiesService
      .getScriptProperties()
      .getProperty(key);

  if (!json)
    return fallback;

  try {
    return JSON.parse(json);
  } catch (e) {
    console.error("loadJsonProperty_(" + key + "): " + e);
    return fallback;
  }
}

function saveJsonProperty_(key, value) {
  PropertiesService
    .getScriptProperties()
    .setProperty(key, JSON.stringify(value));
}

// --------------------------------------------------
// Папка на Google Drive для скриптів застосунків
// --------------------------------------------------

function ensureAppsFolder() {

  const props = PropertiesService.getScriptProperties();

  const existingId = props.getProperty(APPS_FOLDER_PROPERTY);

  if (existingId) {
    try {
      const folder = DriveApp.getFolderById(existingId);

      if (!folder.isTrashed())
        return existingId;

    } catch (e) {
      // папку видалили або вона недоступна — створимо нову нижче
    }
  }

  const folder = DriveApp.createFolder(APPS_FOLDER_NAME);

  props.setProperty(APPS_FOLDER_PROPERTY, folder.getId());

  return folder.getId();
}

function getAppsFolderUrl() {
  return "https://drive.google.com/drive/folders/" + ensureAppsFolder();
}

// --------------------------------------------------
// Каталог зареєстрованих застосунків
// --------------------------------------------------

function loadAppCatalog() {
  return loadJsonProperty_(APPS_CATALOG_PROPERTY, {});
}

function saveAppCatalog(catalog) {
  saveJsonProperty_(APPS_CATALOG_PROPERTY, catalog);
}

// Викликається кожним застосунком-проєктом на початку його тіка.
// meta.driveFileId — зазвичай ScriptApp.getScriptId() застосунку,
// що реєструється; для застосунків, вбудованих прямо в цю
// бібліотеку (напр. енергоменеджер), driveFileId лишають
// порожнім — їх ніщо не "прибирає" через pruneMissingApps().
function registerApp(meta) {

  if (!meta || !meta.id) {
    throw new Error("registerApp: потрібен meta.id");
  }

  const catalog = loadAppCatalog();

  const existing = catalog[meta.id] || {};

  catalog[meta.id] = {
    id:                 meta.id,
    name:               meta.name || existing.name || meta.id,
    icon:               meta.icon || existing.icon || "fa-puzzle-piece",
    singleton:          meta.singleton !== undefined ? !!meta.singleton : !!existing.singleton,
    hasCustomUI:        !!(meta.hasCustomUI !== undefined ? meta.hasCustomUI : existing.hasCustomUI),
    customPage:         meta.customPage !== undefined ? meta.customPage : (existing.customPage || null),
    settingsSchema:     meta.settingsSchema || existing.settingsSchema || [],
    // Ім'я поля зі схеми, що містить control-ключ для ручного
    // Увімк/Вимк прямо з картки магазину (напр. device_control,
    // charger) — без нього картка показує лише форму налаштувань.
    manualControlField: meta.manualControlField !== undefined ? meta.manualControlField : (existing.manualControlField || null),
    // Попередження в UI про ризик подвійного керування тим самим
    // реле локальним застосунком і цим хмарним автоматом.
    conflictRisk:       !!(meta.conflictRisk !== undefined ? meta.conflictRisk : existing.conflictRisk),
    // Чи показувати блок "текст алерта/нормалізації/ніч" у формі —
    // за зразком application.html: не кожен тип локально має alert
    // (напр. thermostat/device_control — ні, value_control — так).
    hasAlert:           !!(meta.hasAlert !== undefined ? meta.hasAlert : existing.hasAlert),
    alertDefaults:      meta.alertDefaults || existing.alertDefaults || {},
    defaultView:        meta.defaultView || existing.defaultView || "icon",
    driveFileId:        meta.driveFileId !== undefined ? meta.driveFileId : (existing.driveFileId || null),
    registeredAt:       existing.registeredAt || new Date().toISOString(),
    lastSeenAt:         new Date().toISOString()
  };

  saveAppCatalog(catalog);

  // Автоматично кладемо файл застосунку в папку магазину — без
  // цього кроку "наявність скрипта в папці" довелось би робити
  // вручну перетягуванням у Drive UI щоразу після реєстрації.
  if (meta.driveFileId) {
    try {
      ensureAppFileInFolder_(meta.driveFileId);
      delete catalog[meta.id].driveMoveError;
    } catch (e) {
      console.error("registerApp: не вдалося перемістити файл у папку: " + e);
      // Видно прямо в магазині (не лише в Stackdriver-логах), щоб
      // не гадати наосліп, чому файл не переїхав у папку.
      catalog[meta.id].driveMoveError = String(e);
    }

    saveAppCatalog(catalog);
  }

  return catalog[meta.id];
}

function ensureAppFileInFolder_(fileId) {

  const folderId = ensureAppsFolder();
  const folder = DriveApp.getFolderById(folderId);
  const file = DriveApp.getFileById(fileId);

  const parents = file.getParents();

  while (parents.hasNext()) {
    if (parents.next().getId() === folderId)
      return; // вже там
  }

  // File.moveTo() — сучасний спосіб, коректно прибирає файл з усіх
  // попередніх батьків одним викликом. Якщо з якоїсь причини
  // недоступний у цьому рантаймі — відкат на класичний addFile/
  // removeFile (може лишити файл із двома батьками замість
  // переміщення, але хоч додасть його в папку магазину).
  try {
    file.moveTo(folder);
  } catch (e) {
    console.error("ensureAppFileInFolder_: moveTo не спрацював (" + e + "), відкат на addFile/removeFile");

    const oldParents = file.getParents();

    while (oldParents.hasNext()) {
      oldParents.next().removeFile(file);
    }

    folder.addFile(file);
  }
}

function unregisterApp(appId) {

  const catalog = loadAppCatalog();

  delete catalog[appId];

  saveAppCatalog(catalog);
}

function isFilePresentInFolder_(fileId, folderId) {

  try {

    const file = DriveApp.getFileById(fileId);

    if (file.isTrashed())
      return false;

    const parents = file.getParents();

    while (parents.hasNext()) {
      if (parents.next().getId() === folderId)
        return true;
    }

    return false;

  } catch (e) {
    return false; // файл видалено остаточно
  }
}

// Прибирає з каталогу застосунки, чий файл більше не лежить у
// папці магазину (видалили або перемістили деінде на Drive).
function pruneMissingApps() {

  const catalog = loadAppCatalog();
  const folderId = ensureAppsFolder();

  let changed = false;

  Object.keys(catalog).forEach(appId => {

    const entry = catalog[appId];

    if (!entry.driveFileId)
      return; // вбудований застосунок — не прив'язаний до файлу

    if (isFilePresentInFolder_(entry.driveFileId, folderId))
      return;

    delete catalog[appId];
    changed = true;
  });

  if (changed)
    saveAppCatalog(catalog);

  return catalog;
}

// Каталог для UI магазину — з актуалізацією через pruneMissingApps().
function listStoreApps() {

  registerCustomAppType();

  try {
    return Object.values(pruneMissingApps());
  } catch (e) {
    console.error("listStoreApps: " + e);
    return Object.values(loadAppCatalog());
  }
}

// --------------------------------------------------
// Усе для сторінки магазину одним викликом. Кожен google.script.run
// коштує ~0,5–2 с, а сторінка робила ~14 послідовних викликів
// (по одному на кожен застосунок) — тепер один.
// Перевірка файлів на Drive (pruneMissingApps) і пошук папки — повільні,
// тож їх результат кешується на годину: застосунки видаляють рідко,
// а нові й так реєструються самі на своєму тіку.
// --------------------------------------------------

const STORE_CACHE_SECONDS = 3600;
const STORE_PRUNED_CACHE_KEY = "store_pruned";
const STORE_FOLDER_CACHE_KEY = "store_folder_url";

function listStoreAppsCached_() {

  const cache = CacheService.getScriptCache();

  if (!cache.get(STORE_PRUNED_CACHE_KEY)) {
    const apps = listStoreApps();
    cache.put(STORE_PRUNED_CACHE_KEY, "1", STORE_CACHE_SECONDS);
    return apps;
  }

  registerCustomAppType();

  return Object.values(loadAppCatalog());
}

function getAppsFolderUrlCached_() {

  const cache = CacheService.getScriptCache();

  let url = cache.get(STORE_FOLDER_CACHE_KEY);

  if (!url) {
    try {
      url = getAppsFolderUrl();
      cache.put(STORE_FOLDER_CACHE_KEY, url, STORE_CACHE_SECONDS);
    } catch (e) {
      console.error("getAppsFolderUrlCached_: " + e);
      url = "";
    }
  }

  return url;
}

// Інстанси всіх застосунків контролера: { appId: [instance, …] } — одне читання
function getAllAppInstancesForController(controllerId) {

  const all = loadAllAppInstances();
  const result = {};

  Object.keys(all).forEach(appId => {
    result[appId] = (all[appId] && all[appId][controllerId]) || [];
  });

  return result;
}

// Дані сторінки, що залежать від контролера
function getStoreControllerData(controllerId) {

  if (!controllerId)
    return { values: [], controls: [], instances: {} };

  return {
    values: getValuesList(controllerId),
    controls: getControlsListForEnergy(controllerId),
    instances: getAllAppInstancesForController(controllerId)
  };
}

// Перше відкриття сторінки: контролери, каталог, папка й дані контролера
function getStoreBundle(controllerId) {

  // лише контролери на зв'язку: застосунок керує тим, що реально є на контролері, а до того, що
  // мовчить, налаштування не дійдуть. Мовчать усі — показуємо всіх
  const all = getControllers();
  const live = all.filter(c => c.ageMin == null || c.ageMin <= 10);
  const controllers = live.length ? live : all;

  const selected =
    controllers.some(c => c.id === controllerId)
      ? controllerId
      : (controllers[0] ? controllers[0].id : "");

  return Object.assign(
    {
      controllers: controllers,
      controllerId: selected,
      apps: listStoreAppsCached_(),
      folderUrl: getAppsFolderUrlCached_()
    },
    getStoreControllerData(selected)
  );
}

// --------------------------------------------------
// "Конструктор додатків" — вбудований тип (як енергоменеджер,
// без driveFileId), завжди присутній у магазині. Виконання коду
// кожного інстансу робить окремий проєкт customAppRunner/ —
// сюди він лише кладе результати через publishInstanceStatus.
// --------------------------------------------------

const CUSTOM_APP_ID = "custom_app";

function registerCustomAppType() {
  registerApp({
    id: CUSTOM_APP_ID,
    name: "Конструктор додатків",
    icon: "fa-wand-magic-sparkles",
    singleton: false,
    hasCustomUI: false,
    hasAlert: false,
    defaultView: "icon",
    conflictRisk: false,
    settingsSchema: [
      { name: "description", label: "Опис: що повинен робити додаток", kind: "textarea" },
      { name: "code",        label: "Код (вставте відповідь AI)",       kind: "textarea" }
    ]
  });
}

// --------------------------------------------------
// Інстанси налаштувань: appId -> controllerId -> [instance]
//
// Навіть застосунки-синглтони (один конфіг на контролер, напр.
// енергоменеджер чи попередження про грозу) зберігаються як
// масив з одним елементом id:"default" — єдина модель даних
// для всього магазину, без розгалуження на два формати сховища.
// --------------------------------------------------

function loadAllAppInstances() {
  return loadJsonProperty_(APPS_INSTANCES_PROPERTY, {});
}

function saveAllAppInstances(all) {
  saveJsonProperty_(APPS_INSTANCES_PROPERTY, all);
}

function getAppInstances(appId, controllerId) {

  const all = loadAllAppInstances();

  return (all[appId] && all[appId][controllerId]) || [];
}

function saveAppInstance(appId, controllerId, instance) {

  if (!instance)
    instance = {};

  const all = loadAllAppInstances();

  if (!all[appId])
    all[appId] = {};

  if (!all[appId][controllerId])
    all[appId][controllerId] = [];

  const list = all[appId][controllerId];

  if (!instance.id)
    instance.id = appId + "_" + Date.now();

  const idx = list.findIndex(i => i.id === instance.id);

  if (idx >= 0) {
    list[idx] = instance;
  } else {
    list.push(instance);
  }

  saveAllAppInstances(all);

  // Миттєва картка-заглушка на дешборді одразу після збереження —
  // інакше застосунок "з'являється" лише після того, як спрацює
  // його тригер (раз на 5–30 хв, і лише якщо тригер уже поставлено
  // вручну). Реальне значення підставить перший тік застосунку.
  if (instance.enabled !== false) {
    try {

      const itemId = dashboardItemId_(appId, controllerId, instance.id);
      const existing = getCloudStatus().find(x => x.id === itemId);

      const catalogEntry = loadAppCatalog()[appId];

      if (existing) {
        // Картка вже є і її веде тік застосунку — заглушка перезаписала б
        // її вигляд і поля (енергоменеджер ставав іконкою «кружечок»).
        // Оновлюємо лише назву й увімкненість.
        addCloudStatusItem({
          id: itemId,
          label: instance.name || existing.label,
          enabled: true
        });
        return instance;
      }

      const manualControlField =
        catalogEntry && catalogEntry.manualControlField;

      publishInstanceStatus(appId, controllerId, instance, {
        online: true,
        status: "OK",
        defaultView: catalogEntry && catalogEntry.defaultView,
        defaultIcon: catalogEntry && catalogEntry.icon,
        control: manualControlField ? instance[manualControlField] : undefined
      });
    } catch (e) {
      console.error("saveAppInstance: publishInstanceStatus: " + e);
    }
  } else {
    retractInstanceStatus(appId, controllerId, instance.id);
  }

  return instance;
}

function deleteAppInstance(appId, controllerId, instanceId) {

  const all = loadAllAppInstances();

  if (!all[appId] || !all[appId][controllerId])
    return;

  all[appId][controllerId] =
    all[appId][controllerId].filter(i => i.id !== instanceId);

  saveAllAppInstances(all);

  retractInstanceStatus(appId, controllerId, instanceId);
}

// Для тіків самих застосунків: усі увімкнені інстанси одразу на
// всіх контролерах (щоб не перебирати controllerId вручну).
function getEnabledInstancesForAllControllers(appId) {

  const all = loadAllAppInstances();
  const byController = all[appId] || {};

  const result = [];

  Object.keys(byController).forEach(controllerId => {

    (byController[controllerId] || [])
      .filter(i => i.enabled !== false)
      .forEach(i => {
        result.push(
          Object.assign({ controllerId: controllerId }, i)
        );
      });
  });

  return result;
}

// --------------------------------------------------
// Рантайм-стан застосунків (не редагується користувачем) —
// окремо від інстансів налаштувань, за аналогією з тим, як
// energyManager.js тримає стан рішень окремо від конфігу.
// --------------------------------------------------

function getAppState(appId, controllerId) {

  const all = loadJsonProperty_(APPS_STATE_PROPERTY, {});

  return (all[appId] && all[appId][controllerId]) || null;
}

function saveAppState(appId, controllerId, state) {

  const all = loadJsonProperty_(APPS_STATE_PROPERTY, {});

  if (!all[appId])
    all[appId] = {};

  all[appId][controllerId] = state;

  saveJsonProperty_(APPS_STATE_PROPERTY, all);
}

// --------------------------------------------------
// Рантайм-стан ОКРЕМОГО ІНСТАНСУ (для застосунків з кількома
// інстансами на контролер, напр. декілька "Контроль значення") —
// окрема властивість від getAppState/saveAppState вище, щоб не
// ламати вже задеплоєні виклики застосунків-синглтонів.
// --------------------------------------------------

function getInstanceState(appId, controllerId, instanceId) {

  const all = loadJsonProperty_(APPS_INSTANCE_STATE_PROPERTY, {});
  const key = controllerId + ":" + instanceId;

  return (all[appId] && all[appId][key]) || null;
}

function saveInstanceState(appId, controllerId, instanceId, state) {

  const all = loadJsonProperty_(APPS_INSTANCE_STATE_PROPERTY, {});
  const key = controllerId + ":" + instanceId;

  if (!all[appId])
    all[appId] = {};

  all[appId][key] = state;

  saveJsonProperty_(APPS_INSTANCE_STATE_PROPERTY, all);
}

// --------------------------------------------------
// Публікація на дешборд (indexGoogle.html) — та сама модель, що й
// системні статуси з пристрою: addCloudStatusItem() кладе item у
// "cloud"-псевдоконтролер, який renderStatusBar() на дешборді
// малює за тим самим view (card/icon/value/alert/weather), що й
// локальні застосунки. Кожен тік хмарного застосунку викликає це
// один раз на інстанс — не потрібно нічого міняти в indexGoogle.html.
// --------------------------------------------------

function dashboardItemId_(appId, controllerId, instanceId) {
  return appId + "_" + controllerId + "_" + instanceId;
}

function publishInstanceStatus(appId, controllerId, instance, computed) {

  computed = computed || {};

  const item = {
    id: dashboardItemId_(appId, controllerId, instance.id),
    // без назви інстансу — назва з каталогу («Гроза»), а не технічний appId
    label: instance.name || computed.label || (loadAppCatalog()[appId] || {}).name || appId,
    enabled: instance.enabled !== false,
    view: instance.view || computed.defaultView || "icon",
    online: computed.online !== false,
    value: computed.value !== undefined ? computed.value : "--",
    unit: instance.unit || "",
    status: computed.status || "OK",
    icon: instance.icon || computed.defaultIcon || "fa-circle",

    // indexGoogle.html перезаписує item.controllerId "cloud"-псевдо-
    // контролером для ВСІХ хмарних айтемів (вони лежать в одному
    // синтетичному "кошику") — тож справжній controllerId і appId/
    // instanceId, потрібні для Vkl/Vidkl і для deep-link "Налаштування",
    // кладемо під окремими іменами, які дешборд не чіпає.
    appId: appId,
    instanceId: instance.id,
    realControllerId: controllerId
  };

  // control-ключ для ручного Увімк/Вимк прямо з модалки дешборда —
  // лише якщо викликач його передав (застосунки з manualControlField).
  if (computed.control) {
    item.control = computed.control;
  }

  // "card"-view показує meta[] — якщо викликач не зібрав власний
  // багатопольовий масив, публікуємо принаймні одне поле зі
  // значенням, щоб картка не була порожньою.
  if (computed.meta) {
    item.meta = computed.meta;
  } else if (computed.value !== undefined && computed.value !== null) {
    item.meta = [{
      name: computed.valueLabel || "Значення",
      val: String(computed.value),
      units: instance.unit || ""
    }];
  }

  addCloudStatusItem(item);
}

function retractInstanceStatus(appId, controllerId, instanceId) {
  removeCloudStatusItem(dashboardItemId_(appId, controllerId, instanceId));
}

// Одноразовий "самолікувальний" виклик — republish усіх уже
// збережених інстансів заглушкою (online/OK) з АКТУАЛЬНОЮ формою
// item (appId/instanceId/realControllerId/control), незалежно від
// того, коли востаннє тікав/зберігався кожен конкретний застосунок.
// Запускати вручну з редактора cloudless після зміни форми item —
// без цього старі картки на дешборді лишаються зі старим набором
// полів, доки не спрацює власний тік/збереження кожного інстансу.
function refreshAllPublishedStatuses() {

  const catalog = loadAppCatalog();
  const all = loadAllAppInstances();

  Object.keys(all).forEach(appId => {

    const catalogEntry = catalog[appId];
    const manualControlField = catalogEntry && catalogEntry.manualControlField;

    Object.keys(all[appId]).forEach(controllerId => {

      (all[appId][controllerId] || []).forEach(instance => {

        if (instance.enabled === false) {
          retractInstanceStatus(appId, controllerId, instance.id);
          return;
        }

        publishInstanceStatus(appId, controllerId, instance, {
          online: true,
          status: "OK",
          defaultView: catalogEntry && catalogEntry.defaultView,
          defaultIcon: catalogEntry && catalogEntry.icon,
          control: manualControlField ? instance[manualControlField] : undefined
        });
      });
    });
  });
}

// --------------------------------------------------
// Нічний режим для конкретного контролера — спільний хелпер,
// щоб не дублювати обчислення вікна ніч/день у кожному застосунку.
// Семантика night-прапорця як у main/notification.cpp:
// сповіщення пропускається, якщо зараз ніч І night !== true.
// --------------------------------------------------

function isNightHoursForController(controllerId) {

  const statusList = getStatus();

  const controller =
    statusList.find(c => c.controllerId === controllerId);

  if (!controller || !controller.localtime || !controller.localtime.iso)
    return false;

  const settings = getSettingsData(controllerId);

  const now =
    new Date(controller.localtime.iso.replace(" ", "T"));

  const hour = now.getHours() + now.getMinutes() / 60;

  return isInsideWindow(
    hour,
    settings.night_start ?? 23,
    settings.night_end ?? 8
  );
}

// Чи можна слати сповіщення зараз, з урахуванням прапорця "ніч"
// на конкретному інстансі (за замовчуванням — не можна вночі,
// як і типовий preset у локальному apps_catalog.json).
function isNotificationAllowedNow(controllerId, instanceNightFlag) {

  if (instanceNightFlag === true)
    return true;

  return !isNightHoursForController(controllerId);
}
