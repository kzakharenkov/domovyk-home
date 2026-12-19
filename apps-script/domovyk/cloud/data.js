// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
function testGetStatus()
{
  Logger.log(JSON.stringify(getStatus()));
  Logger.log(getWeatherController());

}

function getHistorySheet() {
  //throw new Error("Get hisory sheet entered");
  const props =
    PropertiesService.getScriptProperties();

  let spreadsheetId =
    props.getProperty("history_sheet_id");

  let ss;

  //--------------------------------------------------
  // Перше створення Spreadsheet
  //--------------------------------------------------

  if (!spreadsheetId) {
    ss =
      SpreadsheetApp.create(
        "SmartHome History"
      );

    spreadsheetId =
      ss.getId();

    props.setProperty(
      "history_sheet_id",
      spreadsheetId
    );

    props.setProperty(
      "history_sheet_url",
      ss.getUrl()
    );

    let sheet =
      ss.getSheets()[0];

    sheet.setName("History");

    sheet.appendRow([
      "Timestamp",
      "Controller",
      "Key",
      "Label",
      "Value",
      "Unit"
    ]);

    sheet
      .getRange(1, 1, 1, 6)
      .setFontWeight("bold");

    sheet.setFrozenRows(1);

    Logger.log(
      "History spreadsheet created: " +
      ss.getUrl()
    );

    return sheet;
  }

  //--------------------------------------------------
  // Відкриваємо існуючу таблицю
  //--------------------------------------------------

  ss =
    SpreadsheetApp.openById(
      spreadsheetId
    );

  let sheet =
    ss.getSheetByName("History");

  //--------------------------------------------------
  // Якщо лист видалили
  //--------------------------------------------------

  if (!sheet) {
    sheet =
      ss.insertSheet("History");

    sheet.appendRow([
      "Timestamp",
      "Controller",
      "Key",
      "Label",
      "Value",
      "Unit"
    ]);

    sheet
      .getRange(1, 1, 1, 6)
      .setFontWeight("bold");

    sheet.setFrozenRows(1);
  }

  // Зайві порожні стовпці (новий аркуш має 26) теж рахуються в ліміт клітинок файлу —
  // 2026-11-16 на 769 тис. рядків × 26 запис зупинився. Даних — лише 6 стовпців
  const maxCols = sheet.getMaxColumns();
  if (maxCols > 6)
    sheet.deleteColumns(7, maxCols - 6);

  return sheet;
}

function shouldSaveHistory(
  cache,
  controllerId,
  key,
  value,
  unit,
  ts,
  historyRules) {
  const cacheKey =
    controllerId + ":" + key;

  const prevText =
    cache.get(cacheKey);

  const now =
    Math.floor(
      ts.getTime() / 1000
    );

  //--------------------------------------------------
  // Перший запис
  //--------------------------------------------------

  if (!prevText) {
    cache.put(
      cacheKey,
      JSON.stringify({
        value: value,
        ts: now
      }),
      21600      // 6 годин
    );

    return true;
  }

  const prev =
    JSON.parse(prevText);

  //--------------------------------------------------
  // Для дискретних параметрів
  //--------------------------------------------------

  if (!unit) {
    if (String(prev.value) === String(value))
      return false;

    cache.put(
      cacheKey,
      JSON.stringify({
        value: value,
        ts: now
      }),
      21600
    );

    return true;
  }

  //--------------------------------------------------
  // Аналогові параметри
  //--------------------------------------------------

  const rule =
    historyRules[unit];

  if (!rule) {
    cache.put(
      cacheKey,
      JSON.stringify({
        value: value,
        ts: now
      }),
      21600
    );

    return true;
  }

  const delta =
    Math.abs(
      Number(value) -
      Number(prev.value)
    );

  const elapsed =
    now - prev.ts;

  if (
    delta >= rule.threshold ||
    elapsed >= rule.period
  ) {
    cache.put(
      cacheKey,
      JSON.stringify({
        value: value,
        ts: now
      }),
      21600
    );

    return true;
  }

  return false;
}

function saveHistory(data)
{
  const sheet =
    getHistorySheet();

  const rows = [];

  const cache =
    CacheService.getScriptCache();

  const historyRules =
  {
    "°C": { period: 300, threshold: 0.2 },
    "%":  { period: 300, threshold: 1 },
    "В":  { period: 60,  threshold: 1 },
    "Вт": { period: 60,  threshold: 20 },
    "кВт":{ period: 60,  threshold: 0.02 }
  };

  //--------------------------------------------------
  // Час контролера
  //--------------------------------------------------

  const ts =
    data.status &&
    data.status.localtime &&
    data.status.localtime.iso
      ? new Date(
          data.status.localtime.iso.replace(" ","T")
        )
      : new Date();

  const controllerId =
    data.controllerId || "";

  //--------------------------------------------------
  // values[]
  //--------------------------------------------------

  if (
    data.values &&
    data.values.values
  )
  {
    data.values.values.forEach(v =>
    {
      if (v.valid !== true)
        return;

      if (
        shouldSaveHistory(
          cache,
          controllerId,
          v.key,
          v.value,
          "",
          ts,
          historyRules
        )
      )
      {
        rows.push([
          ts,
          controllerId,
          v.key,
          v.label || "",
          v.value,
          ""
        ]);
      }
    });
  }

  //--------------------------------------------------
  // status[]
  //--------------------------------------------------

  if (
    data.status &&
    data.status.status
  )
  {
    data.status.status.forEach(s =>
    {
      if (
        s.key === undefined ||
        s.value === undefined
      )
      {
        return;
      }

      if (
        shouldSaveHistory(
          cache,
          controllerId,
          s.key,
          s.value,
          s.unit || "",
          ts,
          historyRules
        )
      )
      {
        rows.push([
          ts,
          controllerId,
          s.key,
          s.label || "",
          s.value,
          s.unit || ""
        ]);
      }
    });
  }

  //--------------------------------------------------
  // Запис у таблицю
  //--------------------------------------------------

  if (rows.length)
  {
    sheet
      .getRange(
        sheet.getLastRow() + 1,
        1,
        rows.length,
        6
      )
      .setValues(rows);
  }
}

// --------------------------------------------------
// Історія: робочий файл — останні N днів; старше — у місячних файлах архіву
// --------------------------------------------------
// Таблиця Google має ліміт клітинок на файл: «SmartHome History» за 4 місяці (≈6 тис. рядків
// на добу) уперся в нього 2026-11-16, і запис зупинився. Тепер щогодини archiveHistory()
// переносить рядки, старші за history_keep_days (60), у файли «SmartHome History РРРР-ММ»
// (тека «SmartHome History — архів»): спершу копія, потім видалення з робочого.
// getHistory() читає робочий файл з кінця шматками — лише до потрібної дати; старші дати —
// з місячного файлу архіву.

const HISTORY_KEEP_DAYS_DEFAULT = 60;
const HISTORY_ARCHIVE_PROP = "history_archive_files";   // {"2026-07": fileId}
const HISTORY_ARCHIVE_FOLDER = "SmartHome History — архів";
const HISTORY_CHUNK = 20000;                             // рядків за одне читання
const HISTORY_HEADER = ["Timestamp", "Controller", "Key", "Label", "Value", "Unit"];

function historyKeepDays_() {
  const v = Number(PropertiesService.getScriptProperties().getProperty("history_keep_days"));
  return v >= 7 ? v : HISTORY_KEEP_DAYS_DEFAULT;
}

function getHistoryKeepDays() {
  return historyKeepDays_();
}

function setHistoryKeepDays(days) {
  const v = Math.round(Number(days));
  if (!(v >= 7 && v <= 365)) throw new Error("від 7 до 365 днів");
  PropertiesService.getScriptProperties().setProperty("history_keep_days", String(v));
  return v;
}

// Місячний файл архіву; create — створити, якщо ще немає
function historyArchiveSheet_(month, create) {
  const props = PropertiesService.getScriptProperties();
  const map = JSON.parse(props.getProperty(HISTORY_ARCHIVE_PROP) || "{}");

  if (map[month]) {
    try {
      return SpreadsheetApp.openById(map[month]).getSheetByName("History");
    } catch (e) {
      if (!create) return null;   // файл видалили — створимо заново
    }
  }
  if (!create) return null;

  const folders = DriveApp.getFoldersByName(HISTORY_ARCHIVE_FOLDER);
  const folder = folders.hasNext() ? folders.next() : DriveApp.createFolder(HISTORY_ARCHIVE_FOLDER);

  const ss = SpreadsheetApp.create("SmartHome History " + month);
  DriveApp.getFileById(ss.getId()).moveTo(folder);

  const sheet = ss.getSheets()[0];
  sheet.setName("History");
  sheet.getRange(1, 1, 1, 6).setValues([HISTORY_HEADER]).setFontWeight("bold");
  sheet.setFrozenRows(1);
  sheet.deleteColumns(7, sheet.getMaxColumns() - 6);

  map[month] = ss.getId();
  props.setProperty(HISTORY_ARCHIVE_PROP, JSON.stringify(map));
  return sheet;
}

// Перелік місячних файлів архіву (для сторінки налаштувань)
function getHistoryArchiveList() {
  const map = JSON.parse(PropertiesService.getScriptProperties().getProperty(HISTORY_ARCHIVE_PROP) || "{}");
  return Object.keys(map).sort().map(m => ({ month: m, url: "https://docs.google.com/spreadsheets/d/" + map[m] }));
}

// Щогодини (тригер installHistoryArchiveTrigger): старі рядки — в архів. Не довше ~4 хв за раз:
// перший прогін (місяці історії) розтягнеться на кілька годин, далі — секунди
function archiveHistory() {
  const lock = LockService.getScriptLock();
  if (!lock.tryLock(1000)) return;

  try {
    const sheet = getHistorySheet();
    const cutoff = new Date();
    cutoff.setHours(0, 0, 0, 0);
    cutoff.setDate(cutoff.getDate() - historyKeepDays_());

    const tz = Session.getScriptTimeZone();
    const t0 = Date.now();

    while (Date.now() - t0 < 4 * 60000) {
      const last = sheet.getLastRow();
      if (last < 2) break;

      const n = Math.min(HISTORY_CHUNK, last - 1);
      const vals = sheet.getRange(2, 1, n, 6).getValues();

      // рядки йдуть за часом — старі на початку (порожні рядки без дати теж прибираємо)
      let k = 0;
      while (k < vals.length && (!(vals[k][0] instanceof Date) || vals[k][0] < cutoff)) k++;
      if (!k) break;

      const byMonth = {};
      for (let i = 0; i < k; i++) {
        const ts = vals[i][0];
        if (!(ts instanceof Date)) continue;
        const m = Utilities.formatDate(ts, tz, "yyyy-MM");
        (byMonth[m] = byMonth[m] || []).push(vals[i]);
      }

      Object.keys(byMonth).forEach(m => {
        const arch = historyArchiveSheet_(m, true);
        const rows = byMonth[m];
        arch.getRange(arch.getLastRow() + 1, 1, rows.length, 6).setValues(rows);
      });
      SpreadsheetApp.flush();

      // копія записана — лише тепер видаляємо з робочого файлу
      sheet.deleteRows(2, k);

      if (k < n) break;
    }
  } finally {
    lock.releaseLock();
  }
}

function installHistoryArchiveTrigger() {
  ScriptApp.getProjectTriggers()
    .filter(t => t.getHandlerFunction() === "archiveHistory")
    .forEach(t => ScriptApp.deleteTrigger(t));
  ScriptApp.newTrigger("archiveHistory").timeBased().everyHours(1).create();
}

// Точки ключа за день з одного аркуша — з кінця, шматками, поки не дійдемо до дня раніше.
// reachedStart — дійшли до першого рядка аркуша, а день ще не почався (може бути в архіві)
function historyScan_(sheet, key, day, nextDay) {
  const result = [];
  let end = sheet.getLastRow();
  let reachedStart = false;

  while (end >= 2) {
    const start = Math.max(2, end - HISTORY_CHUNK + 1);
    const vals = sheet.getRange(start, 1, end - start + 1, 5).getValues();
    let earlier = false;

    for (let i = vals.length - 1; i >= 0; i--) {
      const ts = vals[i][0];
      if (!(ts instanceof Date)) continue;
      if (ts < day) { earlier = true; break; }
      if (ts >= nextDay || String(vals[i][2]) !== String(key)) continue;
      result.push({ ts: ts.getTime() / 1000, value: Number(vals[i][4]) });
    }

    if (earlier) break;
    if (start === 2) reachedStart = true;
    end = start - 1;
  }

  return { points: result.reverse(), reachedStart: reachedStart };
}

function getHistory(key, dateStr)
{
  const day = dateStr ? new Date(dateStr) : new Date();
  day.setHours(0, 0, 0, 0);

  const nextDay = new Date(day);
  nextDay.setDate(nextDay.getDate() + 1);

  const work = historyScan_(getHistorySheet(), key, day, nextDay);
  if (work.points.length || !work.reachedStart)
    return work.points;

  // у робочому файлі такого дня вже немає — місячний файл архіву
  const arch = historyArchiveSheet_(Utilities.formatDate(day, Session.getScriptTimeZone(), "yyyy-MM"), false);
  return arch ? historyScan_(arch, key, day, nextDay).points : [];
}

    function test1() {

      Logger.log(getSettingsData("AA:BB:CC:DD:EE:FF"));
    }
    function getSettingsData(controllerId) {
      const json =
        PropertiesService
          .getScriptProperties()
          .getProperty("last_status");

      if (!json) {
        return {
          night_start: 23,
          night_end: 8,
          lat: 0,
          lon: 0
        };
      }

      const controllers =
        JSON.parse(json);

      const controller =
        controllers.find(
          c => c.controllerId === controllerId
        );

      if (!controller) {
        return {
          night_start: 23,
          night_end: 8,
          lat: 0,
          lon: 0
        };
      }

      return {
        night_start:
          controller?.status?.localtime?.night_start ?? 23,

        night_end:
          controller?.status?.localtime?.night_end ?? 8,

        lat:
          controller?.status?.localtime?.lat ?? 0,

        lon:
          controller?.status?.localtime?.lon ?? 0
      };
    }

    function getSchedulerData(controllerId) {
      const json =
        PropertiesService
          .getScriptProperties()
          .getProperty("last_status");

      if (!json) {
        return {
          controls: [],
          events: []
        };
      }

      const controllers =
        JSON.parse(json);

      const controller =
        controllers.find(
          c => c.controllerId === controllerId
        );

      if (!controller) {
        return {
          controls: [],
          events: []
        };
      }

      return {
        controls:
          controller.controls?.controls || [],

        // термостати з заданою температурою (S3 з 2.0.1: у стані є base) — для події «Задана температура»
        thermos:
          (controller.status?.status || [])
            .filter(a => a.base !== undefined)
            .map(a => ({ id: a.id, label: a.label || a.id })),

        events:
          controller.scheduler?.events || []
      };
    }

    function getStatus() {
      const props =
        PropertiesService.getScriptProperties();

      const json =
        props.getProperty("last_status");

      if (!json)
        return [];

      const controllers =
        JSON.parse(json);

      const result = controllers.map(c => ({
        fwVersion: c.fwVersion,
        controllerId: c.controllerId,
        name: c.name || c.controllerId,
        // хвилин від останнього знімка: дешборд сірить застосунки контролера, що замовк
        ageMin: c.lastUpdate ? Math.round((Date.now() - new Date(c.lastUpdate).getTime()) / 60000) : null,
        localtime: c.status?.localtime || {},
        status: c.status?.status || []
      }));


  result.push({
    fwVersion: "",
    controllerId: "cloud",
    localtime: {},
    status: getCloudStatus()
  });

return result;
    }

    function getWeatherController() {
      const props =
        PropertiesService.getScriptProperties();

      const json =
        props.getProperty("last_status");

      if (!json)
        return null;

      const controllers =
        JSON.parse(json);

      return controllers.find(c =>
        c &&
        c.status &&
        c.status.localtime &&
        typeof c.status.localtime.lat === "number" &&
        typeof c.status.localtime.lon === "number" &&
        c.status.localtime.lat !== 0 &&
        c.status.localtime.lon !== 0
      ) || null;
    }

    function getWeatherConfig() {
      const controller =
        getWeatherController();

      if (!controller) {
        return {
          error: "weather config not found"
        };
      }

      return {
        controllerId:
          controller.controllerId,

        // погодинний прогноз сонця енергоменеджера — рядок під температурою у віджеті погоди
        solar:
          solarHourlyForPage(controller.controllerId),

        lat:
          controller.status.localtime.lat,

        lon:
          controller.status.localtime.lon
      };
    }

    // «Забути контролер» (налаштування): знімок, прогноз і тривогу watchdog. Контролер, що ще працює,
    // з'явиться знову з наступним знімком — тож кнопка безпечна й для живого
    function forgetController(id) {
      const lock = LockService.getScriptLock();
      lock.waitLock(10000);
      try {
        const props = PropertiesService.getScriptProperties();
        const list = JSON.parse(props.getProperty("last_status") || "[]");
        const rest = list.filter(c => c.controllerId !== id);
        props.setProperty("last_status", JSON.stringify(rest));
        props.deleteProperty(CONTROLLER_FORECAST_PREFIX + id);
        const alerts = JSON.parse(props.getProperty("watchdog_alerts") || "{}");
        delete alerts[id];
        props.setProperty("watchdog_alerts", JSON.stringify(alerts));
        return list.length - rest.length;
      } finally {
        lock.releaseLock();
      }
    }

    function getControllers() {
      const json =
        PropertiesService
          .getScriptProperties()
          .getProperty("last_status");

      if (!json)
        return [];

      return JSON.parse(json).map(c => ({
        id: c.controllerId,
        name: c.name || c.controllerId,
        fwVersion: c.fwVersion,
        // хвилин від останнього знімка: у списку й «Забути контролер» видно, який мовчить
        ageMin: c.lastUpdate ? Math.round((Date.now() - new Date(c.lastUpdate).getTime()) / 60000) : null
      }));
    }
