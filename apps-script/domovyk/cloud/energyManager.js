// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
// ============================================================
// Енергоменеджер: рішення про зарядку домашньої батареї від
// мережі на основі SOC, середнього споживання та прогнозу сонця
// (Open-Meteo, радіація на площину кожного масиву панелей).
//
// Одноразове налаштування після clasp push:
//   виконати installEnergyManagerTrigger() вручну в редакторі
//   Apps Script (створює time-driven тригер energyManagerTick).
// ============================================================

const ENERGY_APP_ID = "energy_manager";

const ENERGY_CONFIG_PROPERTY = "energy_manager_config"; // legacy, лише для міграції
const ENERGY_STATE_PROPERTY  = "energy_manager_state";

const ENERGY_DEFAULTS = {
  batteryCapacityKWh: 12,
  targetSocPercent:   90,
  reserveSocPercent:  30,    // нижче цього SOC батарея не має опускатися (запас на відключення)
  performanceRatio:   0.8,   // втрати інвертора, нагрів панелей, дроти
  defaultTilt:        35,    // масив за замовчуванням, поки геометрію не задано
  defaultAzimuth:     180,   // за компасом: 180° — південь
  reportLeadHours:    1.5,   // щоденне рішення — за 1,5 год до нічного тарифу (21:30)
  morningLeadHours:   0.5,   // ранковий звіт «прогноз vs факт» — через 0,5 год після ночі (08:30)
  fullSocPercent:     98,    // SOC, з якого батарея «повна» і генерацію могло бути обмежено
  immediateTriggerPercent: 3,  // негайний заряд — лише коли прогноз до ночі нижче резерву більше ніж на 3 %
  immediateMarginPercent:  5   // і лише до SOC, з яким прогноз до ночі на 5 % вище резерву (не вище цілі)
};

// Фіксований id «своєї» події в scheduler.json. Має влазити в int32: більші
// числа ArduinoJson на контролері зберігає як float (7 значущих цифр) —
// 900000000001 поверталось як 900000000000, подія не впізнавалась і щовечора
// додавалась нова (дублікати «Нічна зарядка (енергоменеджер)»)
const ENERGY_NIGHT_EVENT_ID = 900000001;
const ENERGY_NIGHT_EVENT_LEGACY_IDS = [900000000001, 900000000000];
const ENERGY_NIGHT_EVENT_NAME = "Нічна зарядка (енергоменеджер)";

// Формат команди реле: payload.value = { state } (так його читає контролер).
// Зберігається в стані — за ним видно, чи останню команду вже слали правильно
const ENERGY_CONTROL_PAYLOAD = "state_obj";

// --------------------------------------------------
// Реєстрація в магазині застосунків
// --------------------------------------------------

function registerEnergyManagerApp() {
  registerApp({
    id: ENERGY_APP_ID,
    name: "Енергоменеджер",
    icon: "fa-bolt",
    defaultView: "card",   // картка з SOC, генерацією, споживанням і прогнозом
    singleton: true,
    hasCustomUI: true,
    customPage: "energy"
    // driveFileId навмисно не передаємо — застосунок вбудований
    // прямо в бібліотеку cloudless, а не лежить окремим файлом
    // у папці магазину.
  });
}

// --------------------------------------------------
// Одноразова міграція старого формату конфігу
// (energy_manager_config: { [controllerId]: cfg }) у generic
// сховище інстансів магазину застосунків (appStore.js).
// --------------------------------------------------

function migrateLegacyEnergyConfig_() {

  const props = PropertiesService.getScriptProperties();

  const legacyJson = props.getProperty(ENERGY_CONFIG_PROPERTY);

  if (!legacyJson)
    return;

  let legacyConfigs;

  try {
    legacyConfigs = JSON.parse(legacyJson);
  } catch (e) {
    props.deleteProperty(ENERGY_CONFIG_PROPERTY);
    return;
  }

  Object.keys(legacyConfigs).forEach(controllerId => {

    const alreadyMigrated =
      getAppInstances(ENERGY_APP_ID, controllerId).length > 0;

    if (alreadyMigrated)
      return;

    saveAppInstance(
      ENERGY_APP_ID,
      controllerId,
      Object.assign({ id: "default" }, legacyConfigs[controllerId])
    );
  });

  props.deleteProperty(ENERGY_CONFIG_PROPERTY);
}

// --------------------------------------------------
// Конфігурація (per controllerId, інстанс id:"default")
// --------------------------------------------------

function getEnergyConfig(controllerId) {

  registerEnergyManagerApp();
  migrateLegacyEnergyConfig_();

  const existing =
    getAppInstances(ENERGY_APP_ID, controllerId)
      .find(i => i.id === "default") || {};

  return Object.assign(
    {
      controllerId: controllerId,
      id: "default",
      enabled: false,
      socKey: null,
      controlKey: null,
      batteryCapacityKWh: ENERGY_DEFAULTS.batteryCapacityKWh,
      avgConsumptionKW: null,
      solarDesignPowerW: null,   // legacy: використовується, лише поки solarArrays порожній
      solarArrays: [],           // [{ powerW, tilt, azimuth }], азимут за компасом
      targetSocPercent: ENERGY_DEFAULTS.targetSocPercent,
      reserveSocPercent: ENERGY_DEFAULTS.reserveSocPercent,
      fullSocPercent: ENERGY_DEFAULTS.fullSocPercent
    },
    existing
  );
}

function saveEnergyConfig(controllerId, config) {

  const merged =
    Object.assign(
      getEnergyConfig(controllerId),
      config,
      { id: "default", controllerId: controllerId }
    );

  saveAppInstance(ENERGY_APP_ID, controllerId, merged);

  if (!merged.enabled) {
    retractInstanceStatus(ENERGY_APP_ID, controllerId, "default");
  }

  return merged;
}

// --------------------------------------------------
// Стан (останнє прийняте рішення, per controllerId)
// --------------------------------------------------

function getEnergyStates() {
  const json =
    PropertiesService
      .getScriptProperties()
      .getProperty(ENERGY_STATE_PROPERTY);

  if (!json)
    return {};

  try {
    return JSON.parse(json);
  } catch (e) {
    return {};
  }
}

function saveEnergyStates(states) {
  PropertiesService
    .getScriptProperties()
    .setProperty(
      ENERGY_STATE_PROPERTY,
      JSON.stringify(states)
    );
}

function getEnergyStatus(controllerId) {
  return getEnergyStates()[controllerId] || null;
}

// --------------------------------------------------
// Дані контролера — доступні values/controls для UI вибору
// --------------------------------------------------

function getValuesList(controllerId) {
  const json =
    PropertiesService
      .getScriptProperties()
      .getProperty("last_status");

  if (!json)
    return [];

  const controllers = JSON.parse(json);

  const controller =
    controllers.find(c => c.controllerId === controllerId);

  if (!controller || !controller.values || !controller.values.values)
    return [];

  return controller.values.values.map(v => ({
    key: v.key,
    label: v.label,
    value: v.value,
    valid: v.valid
  }));
}

function getControlsListForEnergy(controllerId) {
  return getSchedulerData(controllerId).controls || [];
}

// --------------------------------------------------
// Прогноз сонця — Open-Meteo: радіація на площину кожного масиву
// з урахуванням хмарності, нахилу й орієнтації
// --------------------------------------------------

// Масиви з налаштувань. Якщо їх не задано — один умовний масив
// потужністю solarDesignPowerW (35°, південь), прогноз наближений.
function getSolarArrays_(cfg) {
  const arrays =
    (cfg.solarArrays || []).filter(a => Number(a.powerW) > 0);

  if (arrays.length)
    return { arrays: arrays, approximate: false };

  if (!(Number(cfg.solarDesignPowerW) > 0))
    return { arrays: [], approximate: true };

  return {
    arrays: [{
      powerW: Number(cfg.solarDesignPowerW),
      tilt: ENERGY_DEFAULTS.defaultTilt,
      azimuth: ENERGY_DEFAULTS.defaultAzimuth
    }],
    approximate: true
  };
}

// Компас (0° — північ, 180° — південь) → Open-Meteo (0° — південь, −90° — схід, 90° — захід)
function compassToOpenMeteoAzimuth_(compass) {
  let az = Number(compass) - 180;

  while (az > 180) az -= 360;
  while (az < -180) az += 360;

  return az;
}

// URL Open-Meteo для одного масиву. scheme "http" — для контролера: йому TLS дорогий,
// а дані публічні
function openMeteoUrl_(scheme, lat, lon, tilt, azimuth, fromStr, toStr) {
  return scheme + "://api.open-meteo.com/v1/forecast" +
    "?latitude=" + lat +
    "&longitude=" + lon +
    "&hourly=global_tilted_irradiance,cloud_cover,is_day" +
    "&tilt=" + tilt +
    "&azimuth=" + compassToOpenMeteoAzimuth_(azimuth) +
    "&timezone=auto" +
    "&start_date=" + fromStr +
    "&end_date=" + toStr;
}

function arrayOpenMeteoUrl_(scheme, a, lat, lon, fromStr, toStr) {
  return openMeteoUrl_(
    scheme, lat, lon,
    Number(a.tilt) || 0,
    a.azimuth ?? ENERGY_DEFAULTS.defaultAzimuth,
    fromStr, toStr);
}

function fetchOpenMeteo_(url) {
  // Три спроби з паузами: Open-Meteo час від часу відмовляє (з Google — HTTP 429,
  // спільний добовий ліміт на IP). Причину — у журнал виконань.
  const pauses = [0, 2000, 5000];

  for (let attempt = 0; attempt < pauses.length; attempt++) {
    if (pauses[attempt]) Utilities.sleep(pauses[attempt]);

    try {
      const res = UrlFetchApp.fetch(url, { muteHttpExceptions: true });

      if (res.getResponseCode() !== 200) {
        console.error("Open-Meteo HTTP " + res.getResponseCode() + ": " +
          res.getContentText().slice(0, 200));

        // добовий ліміт вичерпано — повтори марні
        if (res.getResponseCode() === 429) return null;
        continue;
      }

      const hourly = JSON.parse(res.getContentText()).hourly;

      if (hourly && hourly.time) return hourly;

      console.error("Open-Meteo: відповідь без hourly");
    } catch (e) {
      console.error("Open-Meteo: " + e);
    }
  }

  return null;
}

// Енергія сонця по днях з погодинних відповідей Open-Meteo (по одній на масив,
// у порядку масивів). GTI — середня потужність за годину, Вт/м², тож сума за
// день — Вт·год/м²; при 1000 Вт/м² масив віддає паспортну потужність (мінус
// performanceRatio). Без калібрування — коефіцієнт застосовує викликач.
function solarDaysFromHourly_(solar, hourlyList, fromStr, toStr) {
  const days = {};
  const day = dateStr =>
    (days[dateStr] = days[dateStr] || { kWh: 0, hourly: new Array(24).fill(0), cloudSum: 0, cloudHours: 0 });

  for (let n = 0; n < solar.arrays.length; n++) {
    const a = solar.arrays[n];
    const hourly = hourlyList[n];

    if (!hourly || !hourly.time)
      return null; // неповний прогноз гірший за відсутній

    hourly.time.forEach((t, i) => {
      const date = t.slice(0, 10);
      if (date < fromStr || date > toStr) return;

      const d = day(date);
      const gti = hourly.global_tilted_irradiance[i] || 0;

      const kWh =
        gti / 1000 * Number(a.powerW) / 1000 * ENERGY_DEFAULTS.performanceRatio;

      d.kWh += kWh;
      d.hourly[Number(t.slice(11, 13))] += kWh;

      // хмарність однакова для всіх масивів — рахуємо з першого
      if (n === 0 && hourly.is_day[i]) {
        d.cloudSum += hourly.cloud_cover[i] || 0;
        d.cloudHours++;
      }
    });
  }

  const result = {};

  Object.keys(days).forEach(k => {
    result[k] = {
      kWh: days[k].kWh,
      hourly: days[k].hourly.map(v => Math.round(v * 1000) / 1000),
      cloudPercent: days[k].cloudHours ? days[k].cloudSum / days[k].cloudHours : null,
      approximate: solar.approximate,
      source: "open-meteo"
    };
  });

  return Object.keys(result).length ? result : null;
}

// Прямий запит Open-Meteo з Apps Script, по днях fromStr..toStr.
// null — масиви не задано або Open-Meteo не відповів
function forecastSolarDays(cfg, lat, lon, fromStr, toStr) {
  const solar = getSolarArrays_(cfg);

  if (!solar.arrays.length || !lat || !lon)
    return null;

  const hourlyList = [];

  for (const a of solar.arrays) {
    const hourly = fetchOpenMeteo_(arrayOpenMeteoUrl_("https", a, lat, lon, fromStr, toStr));
    if (!hourly) return null;
    hourlyList.push(hourly);
  }

  return solarDaysFromHourly_(solar, hourlyList, fromStr, toStr);
}

// --------------------------------------------------
// Open-Meteo через контролер: з Google Open-Meteo часто відповідає 429
// (спільний добовий ліміт на IP Google), а з домашньої IP ліміт наш власний.
// Хмара шле команду fetch_forecast зі списком http-URL, контролер бере
// відповіді й повертає їх у наступному знімку (doPost → forecast_raw_<id>)
// --------------------------------------------------

const CONTROLLER_FORECAST_PREFIX = "forecast_raw_";
const CONTROLLER_FORECAST_MAX = 8500;          // байт — ліміт значення Script Properties ~9 КБ
const CONTROLLER_FORECAST_REFRESH_MS = 50 * 60000;   // просити свіжий раз на ~годину

// Підпис конфігурації: відповіді контролера чинні, лише якщо масиви й координати ті самі
function forecastSig_(cfg, lat, lon) {
  const arrays = getSolarArrays_(cfg).arrays
    .map(a => [a.powerW, a.tilt, a.azimuth].join("/"))
    .join(";");
  return Utilities.base64Encode(
    Utilities.computeDigest(Utilities.DigestAlgorithm.MD5, arrays + "@" + lat + "," + lon)
  ).slice(0, 12);
}

// Викликає doPost (network.js), коли контролер прислав поле forecast
function saveControllerForecast_(controllerId, forecast) {
  // лише погодинна частина — метадані відповіді місця не варті
  const results = (forecast.results || []).map(r => (r && r.hourly ? { hourly: r.hourly } : null));
  const json = JSON.stringify({ ts: Date.now(), sig: forecast.sig || "", results: results });

  if (json.length > CONTROLLER_FORECAST_MAX) {
    console.error("Прогноз від контролера завеликий: " + json.length + " байт");
    return;
  }

  PropertiesService.getScriptProperties().setProperty(CONTROLLER_FORECAST_PREFIX + controllerId, json);
}

function loadControllerForecast_(controllerId) {
  try {
    return JSON.parse(
      PropertiesService.getScriptProperties().getProperty(CONTROLLER_FORECAST_PREFIX + controllerId) || "null"
    );
  } catch (e) {
    return null;
  }
}

// Дні з відповідей контролера, якщо вони свіжі й для поточних масивів
function controllerSolarDays_(controllerId, cfg, lat, lon, fromStr, toStr, maxAgeMs) {
  const f = loadControllerForecast_(controllerId);

  if (!f || Date.now() - f.ts > maxAgeMs || f.sig !== forecastSig_(cfg, lat, lon))
    return null;

  const solar = getSolarArrays_(cfg);
  const hourlyList = (f.results || []).map(r => (r && r.hourly) || null);

  const days = solarDaysFromHourly_(solar, hourlyList, fromStr, toStr);
  if (days) Object.keys(days).forEach(d => { days[d].viaController = true; });

  return days;
}

// Попросити контролер оновити прогноз, якщо його дані старші за годину
function requestControllerForecast_(controllerId, cfg, lat, lon, fromStr, toStr) {
  const solar = getSolarArrays_(cfg);
  if (!solar.arrays.length || !lat || !lon) return;

  const f = loadControllerForecast_(controllerId);
  const sig = forecastSig_(cfg, lat, lon);

  if (f && f.sig === sig && Date.now() - f.ts < CONTROLLER_FORECAST_REFRESH_MS)
    return;

  queueFetchForecast(
    controllerId,
    solar.arrays.map(a => arrayOpenMeteoUrl_("http", a, lat, lon, fromStr, toStr)),
    sig
  );
}

// Скільки сонця ще буде сьогодні від currentHour, з погодинною поправкою calib.
// GTI Open-Meteo — середнє за попередню годину: hourly[h] — інтервал (h−1, h],
// тобто година факту h−1.
function solarRemaining_(dayForecast, currentHour, calib) {
  if (!dayForecast || !dayForecast.hourly)
    return 0;

  return dayForecast.hourly.reduce(
    (sum, kWh, h) =>
      sum + kWh * calibK_(calib, (h + 23) % 24) * Math.min(Math.max(h - currentHour, 0), 1),
    0
  );
}

// Погодинна симуляція батареї з години fromH до toH (години від півночі
// baseDate; toH може бути > 24 — наступна доба). Кожну годину — сонце цієї
// години (× погодинна поправка calib) мінус споживання (нічне/денне за тарифом); вище ємності не
// заряджається. Повертає енергію в кінці й мінімум на шляху.
// sunDays — { "YYYY-MM-DD": прогноз із hourly }.
function simulateBattery_(e0, cap, baseDate, fromH, toH, sunDays, calib, rates, nightStart, nightEnd) {
  let e = e0;
  let min = e0;
  let t = fromH;

  while (t < toH - 1e-9) {
    const next = Math.min(Math.floor(t) + 1, toH);
    const dt = next - t;

    const absHour = Math.floor(t);
    const date = ymd_(new Date(baseDate.getTime() + Math.floor(absHour / 24) * 24 * 3600000));
    const hourOfDay = absHour % 24;

    // hourly[h] — інтервал (h−1, h], тож година [h, h+1) — це hourly[h+1]
    const day = sunDays[date];
    const sun = day && day.hourly ? (day.hourly[hourOfDay + 1] || 0) * calibK_(calib, hourOfDay) * dt : 0;

    const consKW =
      isInsideWindow(hourOfDay + 0.5, nightStart, nightEnd) ? rates.nightKW : rates.dayKW;

    e = Math.min(e + sun - consKW * dt, cap);
    min = Math.min(min, e);
    t = next;
  }

  return { end: e, min: min };
}

// --------------------------------------------------
// Запасне джерело — WeatherAPI (ключ контролера, ліміт на ключ, а не на IP).
// Радіації WeatherAPI не дає, лише хмарність, тож генерацію виводимо:
// ясне небо з положення сонця (Haurwitz) → послаблення хмарністю
// (Kasten–Czeplak) → пряме/розсіяне (Erbs) → площина кожного масиву.
// Грубіше за Open-Meteo: хмарність не розрізняє тонкі й щільні хмари
// --------------------------------------------------

const DEG = Math.PI / 180;

// Енергія години [h, h+1) на площині масиву, Вт·год/м²
function poaHourWh_(dateStr, h, lat, lon, cloudPercent, tilt, compassAz) {
  const mid = new Date(dateStr + "T" + pad2(h) + ":30:00");   // місцевий час скрипта
  const start = new Date(mid.getFullYear(), 0, 1);
  const n = Math.floor((mid - start) / 86400000) + 1;

  // сонячний час: годинник + поправка довготи й рівняння часу
  const B = 360 / 365 * (n - 81) * DEG;
  const eot = 9.87 * Math.sin(2 * B) - 7.53 * Math.cos(B) - 1.5 * Math.sin(B);   // хв
  const tzH = -mid.getTimezoneOffset() / 60;
  const solarMin = h * 60 + 30 + 4 * (lon - 15 * tzH) + eot;

  const decl = 23.45 * Math.sin(360 / 365 * (284 + n) * DEG) * DEG;
  const omega = (solarMin / 60 - 12) * 15 * DEG;
  const phi = lat * DEG;

  const cosZ = Math.sin(phi) * Math.sin(decl) + Math.cos(phi) * Math.cos(decl) * Math.cos(omega);
  if (cosZ <= 0.01) return 0;

  const sinZ = Math.sqrt(1 - cosZ * cosZ);

  // ясне небо (Haurwitz) і хмарність (Kasten–Czeplak)
  const ghiClear = 1098 * cosZ * Math.exp(-0.057 / cosZ);
  const ghi = ghiClear * (1 - 0.75 * Math.pow((cloudPercent || 0) / 100, 3.4));

  // пряме / розсіяне (Erbs) за індексом ясності
  const i0 = 1367 * (1 + 0.033 * Math.cos(360 * n / 365 * DEG)) * cosZ;
  const kt = Math.min(Math.max(ghi / i0, 0), 1);
  const kd =
    kt <= 0.22 ? 1 - 0.09 * kt :
    kt <= 0.8  ? 0.9511 - 0.1604 * kt + 4.388 * kt * kt - 16.638 * Math.pow(kt, 3) + 12.336 * Math.pow(kt, 4) :
                 0.165;
  const dhi = kd * ghi;
  const dni = (ghi - dhi) / cosZ;

  // азимут сонця від півдня (+ захід) і кут падіння на площину
  const cosAzS = (cosZ * Math.sin(phi) - Math.sin(decl)) / (sinZ * Math.cos(phi));
  const azS = Math.sign(omega) * Math.acos(Math.min(Math.max(cosAzS, -1), 1));
  const beta = tilt * DEG;
  const azP = compassToOpenMeteoAzimuth_(compassAz) * DEG;
  const cosAoi = cosZ * Math.cos(beta) + sinZ * Math.sin(beta) * Math.cos(azS - azP);

  return dni * Math.max(cosAoi, 0) +
    dhi * (1 + Math.cos(beta)) / 2 +
    ghi * 0.2 * (1 - Math.cos(beta)) / 2;   // альбедо 0,2
}

// Той самий формат, що forecastSolarDays(): { date: { kWh, hourly, cloudPercent, approximate } }
function weatherApiSolarDays_(cfg, lat, lon, token, fromStr, toStr) {
  const solar = getSolarArrays_(cfg);

  if (!solar.arrays.length || !lat || !lon || !token)
    return null;

  const url =
    "https://api.weatherapi.com/v1/forecast.json" +
    "?key=" + encodeURIComponent(token) +
    "&q=" + lat + "," + lon +
    "&days=3&aqi=no&alerts=no";

  let data;
  try {
    const res = UrlFetchApp.fetch(url, { muteHttpExceptions: true });
    if (res.getResponseCode() !== 200) {
      console.error("WeatherAPI HTTP " + res.getResponseCode());
      return null;
    }
    data = JSON.parse(res.getContentText());
  } catch (e) {
    console.error("WeatherAPI: " + e);
    return null;
  }

  const result = {};

  ((data.forecast && data.forecast.forecastday) || []).forEach(fd => {
    if (fd.date < fromStr || fd.date > toStr) return;

    const hourly = new Array(24).fill(0);
    let kWh = 0;
    let cloudSum = 0;
    let cloudHours = 0;

    (fd.hour || []).forEach(hr => {
      const h = Number(String(hr.time).slice(11, 13));

      solar.arrays.forEach(a => {
        const wh = poaHourWh_(fd.date, h, Number(lat), Number(lon), hr.cloud,
          Number(a.tilt) || 0, a.azimuth ?? ENERGY_DEFAULTS.defaultAzimuth);
        const e = wh / 1000 * Number(a.powerW) / 1000 * ENERGY_DEFAULTS.performanceRatio;

        kWh += e;
        if (h < 23) hourly[h + 1] += e;   // як у Open-Meteo: hourly[h] — інтервал (h−1, h]
      });

      if (hr.is_day) {
        cloudSum += hr.cloud || 0;
        cloudHours++;
      }
    });

    result[fd.date] = {
      kWh: kWh,
      hourly: hourly.map(v => Math.round(v * 1000) / 1000),
      cloudPercent: cloudHours ? cloudSum / cloudHours : null,
      approximate: solar.approximate,
      source: "weatherapi"
    };
  });

  return Object.keys(result).length ? result : null;
}

function forecastSolarDay(cfg, lat, lon, dateStr) {
  const days = forecastSolarDays(cfg, lat, lon, dateStr, dateStr);
  return days ? days[dateStr] || null : null;
}

// Прогноз на сьогодні/завтра: Open-Meteo, а коли він відмовив (з Google —
// HTTP 429, спільний ліміт на IP) — WeatherAPI. Минулих днів WeatherAPI не дає
function solarForecastDays_(cfg, lat, lon, token, fromStr, toStr) {
  return forecastSolarDays(cfg, lat, lon, fromStr, toStr) ||
    weatherApiSolarDays_(cfg, lat, lon, token, fromStr, toStr);
}

// Підпис джерела прогнозу для звітів
function forecastSourceLabel_(f) {
  if (!f) return "";
  if (f.fromCache) return " (з кешу: джерело не відповіло)";
  if (f.source === "weatherapi") return " (WeatherAPI — Open-Meteo недоступний, наближено)";
  return "";
}

// --------------------------------------------------
// Допоміжні функції часу
// --------------------------------------------------

function pad2(n) {
  return (n < 10 ? "0" : "") + n;
}

// годин від currentHour до найближчого наступного targetHour (0..24)
function hoursUntil(currentHour, targetHour) {
  let diff = targetHour - currentHour;
  if (diff <= 0) diff += 24;
  return diff;
}

// чи currentHour зараз усередині [start, end) з урахуванням переходу через північ
function isInsideWindow(currentHour, start, end) {
  if (start === end) return false;
  if (start < end) return currentHour >= start && currentHour < end;
  return currentHour >= start || currentHour < end;
}

// --------------------------------------------------
// Розклад: нічна подія зарядки (23:00–07:00 і т.п.)
// --------------------------------------------------

function buildNightChargeEvent(cfg, controlLabel, nightStart, nightEnd, enabled) {
  return {
    id: ENERGY_NIGHT_EVENT_ID,
    enabled: !!enabled,
    name: ENERGY_NIGHT_EVENT_NAME,
    controlKey: cfg.controlKey,
    controlLabel: controlLabel || "",
    startTime: pad2(nightStart) + ":00",
    endTime: pad2(nightEnd) + ":00",
    startAction: 1,
    endAction: 0,
    repeat: "daily",
    days: [],
    timeMode: "end",
    durationMinutes: 0
  };
}

function sameEvent(a, b) {
  return a && b &&
    a.id === b.id &&
    a.controlKey === b.controlKey &&
    a.startTime === b.startTime &&
    a.endTime === b.endTime &&
    a.startAction === b.startAction &&
    a.endAction === b.endAction &&
    a.repeat === b.repeat &&
    !!a.enabled === !!b.enabled;
}

// «Своя» подія: новий id, старі id (до виправлення) або назва
function isEnergyNightEvent_(e) {
  return e.id === ENERGY_NIGHT_EVENT_ID ||
    ENERGY_NIGHT_EVENT_LEGACY_IDS.indexOf(e.id) >= 0 ||
    e.name === ENERGY_NIGHT_EVENT_NAME;
}

// Рівно одна подія нічного заряду в розкладі контролера: створюється раз,
// далі енергоменеджер лише вмикає/вимикає її (enabled). Дублікати й події зі
// старим id прибираються. Команду save_scheduler шлемо, лише якщо щось змінилось
function ensureNightChargeEvent(controllerId, cfg, controlLabel, nightStart, nightEnd, enabled) {
  const data = getSchedulerData(controllerId);
  const events = data.events || [];

  const own = events.filter(isEnergyNightEvent_);
  const wanted = buildNightChargeEvent(cfg, controlLabel, nightStart, nightEnd, enabled);

  if (own.length === 1 && sameEvent(own[0], wanted))
    return; // уже актуальна — нічого не шлемо в чергу команд

  const others = events.filter(e => !isEnergyNightEvent_(e));
  others.push(wanted);

  queueSaveScheduler(controllerId, others);
}

// --------------------------------------------------
// Повідомлення
// --------------------------------------------------

function ymd_(d) {
  return d.getFullYear() + "-" + pad2(d.getMonth() + 1) + "-" + pad2(d.getDate());
}

function dm_(dateStr) {
  return dateStr.slice(8, 10) + "." + dateStr.slice(5, 7);
}

function pct_(kWh, cap) {
  return Math.max(0, Math.round(kWh / cap * 100));
}

// Щоденний звіт: рішення про нічний заряд і чому саме так.
// Без Markdown-символів (_ * [ `) — sendTelegram шле з parse_mode Markdown.
const TG_LINE = "━━━━━━━━━━━━━━";

// «28 % ⚠️» — нижче резерву позначаємо
function socMark_(kWh, cap, reserveKWh) {
  return pct_(kWh, cap) + " %" + (kWh < reserveKWh ? " ⚠️" : "");
}

function buildDailyReport_(r) {
  const window = pad2(r.nightStart) + ":00–" + pad2(r.nightEnd) + ":00";
  const lines = [];

  lines.push(r.nightCharge
    ? "🌙 *Нічний заряд: увімкнено* · " + window + " · до " + r.chargeTo + " %"
    : "☀️ *Нічний заряд не потрібен*");
  lines.push(TG_LINE);
  lines.push("🔋 Батарея: *" + r.socPercent.toFixed(0) + " %* (" + r.energyNow.toFixed(1) +
    " кВт·год) · резерв " + r.reservePercent + " %");

  if (r.forecast) {
    lines.push("☀️ Сонце " + dm_(r.forecastFor) + ": *" + r.forecast.kWh.toFixed(1) + " кВт·год*" +
      (r.forecast.cloudPercent !== null && r.forecast.cloudPercent !== undefined
        ? " · хмарність " + r.forecast.cloudPercent.toFixed(0) + " %" : ""));
  } else {
    lines.push("☀️ Сонце " + dm_(r.forecastFor) + ": прогнозу немає — рахую без сонця");
  }

  lines.push("🏠 Витрата: ніч " + r.nightUseKWh.toFixed(1) + " · день " + r.dayUseKWh.toFixed(1) + " кВт·год");
  lines.push("📉 Без заряду: ранок " + socMark_(r.eMorning, r.cap, r.reserveKWh) +
    " · вечір " + socMark_(Math.min(r.eEvening, r.dayMin), r.cap, r.reserveKWh));
  lines.push(TG_LINE);

  if (r.lowMorning && r.lowEvening) lines.push("→ Нижче резерву опустимось і вранці, і ввечері");
  else if (r.lowMorning) lines.push("→ За ніч батарея опуститься нижче резерву");
  else if (r.lowEvening) lines.push("→ Сонця завтра не вистачить до наступної ночі");
  else lines.push("→ Батареї й сонця вистачить до наступної ночі");

  // дрібним — звідки прогноз
  if (r.forecast)
    lines.push("_" + (r.calib && r.calib.active && r.forecast.rawKWh !== undefined
      ? "прогноз з поправкою для вашого даху (без неї " + r.forecast.rawKWh.toFixed(1) + ")"
      : "прогноз без поправки — ще вчимося") + forecastSourceLabel_(r.forecast) + "_");

  return lines.join("\n");
}

// --------------------------------------------------
// Факт (SmartESS), калібрування прогнозу, фактичне споживання
// --------------------------------------------------

// Записи днів — кожен в окремій властивості energy_day_<controllerId>_<YYYY-MM-DD>:
// ліміт значення Script Properties ~9 КБ, а 30 днів з погодинними даними — це десятки КБ
const ENERGY_DAY_PREFIX = "energy_day_";
const ENERGY_DAYS_PROPERTY = "energy_manager_days"; // legacy: усі дні в одній властивості, лише для міграції

// Калібрування прогнозу — погодинне. Факт ділимо на прогноз окремо для кожної
// години доби: так коефіцієнт вивчає й затінення (взимку сонце низько і після
// обіду ховається за перешкодами), й похибку моделі в хмарну погоду.
// Беремо лише години, коли сонце нічого не обмежувало (див. hourMark_).
const ENERGY_CALIBRATION = {
  keepDays: 30,        // скільки днів зберігати
  windowDays: 14,      // калібрування — за стільки останніх днів
  minForecastKWh: 1,   // поки прогноз придатних годин сумарно менший — коефіцієнт 1
  priorKWh: 2,         // загальний k: ніби ще 2 кВт·год прогнозу з k = 1 — згладжує перші дні
  hourPriorKWh: 0.5,   // годинний k: ніби ще 0,5 кВт·год із загальним k — година без даних бере загальний
  minHourSunKWh: 0.02, // прогноз години менший — сутінки, не калібрує
  minCover: 0.75,      // година придатна, якщо даними SmartESS покрито ≥ 45 хв
  socMargin: 3,        // SOC ≥ fullSocPercent − 3 — батарея майже повна, інвертор міг зрізати сонце
  learnMaxSoc: 90,     // вище цього SOC інвертор уже притискає заряд (абсорбція) — година не вчить,
                       // лише дає нижню межу коефіцієнта (факт ≤ можливості)
  minBoundKWh: 0.3,    // нижня межа години — коли «повних» годин набралось хоч стільки прогнозу
  reportHourKWh: 0.3,  // у звіті — години, за які прогнозу набралось хоч стільки
  min: 0.05,
  max: 1.5,
  consumptionDays: 7   // фактичне споживання — середнє за стільки повних днів
};

// Позначки годин у записі дня (рядок із 24 символів, година факту [h, h+1)):
const HOUR_MARK = {
  ok:      "+",   // придатна для калібрування
  dark:    ".",   // сонця за прогнозом немає
  noFcst:  "P",   // немає погодинного прогнозу Open-Meteo
  gap:     "D",   // пропуск даних SmartESS
  gridUnk: "?",   // невідомо, чи йшов заряд від мережі (облік ще не вели)
  grid:    "G",   // заряд від мережі — інвертор міг брати менше сонця
  socUnk:  "S",   // SOC невідомий
  full:    "F"    // батарея майже повна — генерацію могло бути обмежено
};

function energyDayKey_(controllerId, date) {
  return ENERGY_DAY_PREFIX + controllerId + "_" + date;
}

// Один раз: зі старої спільної властивості — у властивості по днях
function migrateEnergyDays_(props) {
  const legacy = props.getProperty(ENERGY_DAYS_PROPERTY);
  if (!legacy) return;

  let all;
  try {
    all = JSON.parse(legacy);
  } catch (e) {
    console.error("Енергоменеджер: старі записи днів не розібрались: " + e);
    return;
  }

  Object.keys(all || {}).forEach(id =>
    (all[id] || []).forEach(r => props.setProperty(energyDayKey_(id, r.date), JSON.stringify(r)))
  );

  props.deleteProperty(ENERGY_DAYS_PROPERTY);
}

function getEnergyDays_(controllerId) {
  const props = PropertiesService.getScriptProperties();
  migrateEnergyDays_(props);

  const prefix = ENERGY_DAY_PREFIX + controllerId + "_";
  const all = props.getProperties();
  const days = [];

  Object.keys(all).forEach(key => {
    if (key.indexOf(prefix) !== 0 || !/^\d{4}-\d{2}-\d{2}$/.test(key.slice(prefix.length)))
      return;

    try {
      days.push(JSON.parse(all[key]));
    } catch (e) {
      // зіпсований запис — пропускаємо
    }
  });

  return days.sort((a, b) => (a.date < b.date ? -1 : 1));
}

function saveEnergyDay_(controllerId, record) {
  const props = PropertiesService.getScriptProperties();

  props.setProperty(energyDayKey_(controllerId, record.date), JSON.stringify(record));

  getEnergyDays_(controllerId)
    .slice(0, -ENERGY_CALIBRATION.keepDays)
    .forEach(r => props.deleteProperty(energyDayKey_(controllerId, r.date)));
}

function clampCalib_(k) {
  return Math.min(ENERGY_CALIBRATION.max, Math.max(ENERGY_CALIBRATION.min, k));
}

function round3_(v) {
  return Math.round(v * 1000) / 1000;
}

// Загальний k = (Σ факт + priorKWh) / (Σ прогноз + priorKWh) за придатні години;
// годинний kh[h] — так само для години h, але «тягнеться» до загального:
// година з малою кількістю даних майже дорівнює загальному k.
function getCalibration_(controllerId) {
  const C = ENERGY_CALIBRATION;

  const days =
    getEnergyDays_(controllerId)
      .filter(r => r.hu && r.hf && r.hp)
      .slice(-C.windowDays);

  const factH = new Array(24).fill(0);
  const fcstH = new Array(24).fill(0);
  // години з (майже) повною батареєю: інвертор міг зрізати сонце — факт не більший за
  // можливість, тож такі години можуть лише підняти коефіцієнт години, а не опустити
  const factF = new Array(24).fill(0);
  const fcstF = new Array(24).fill(0);
  let fact = 0;
  let fcst = 0;
  let hours = 0;
  const used = {};

  days.forEach(r => {
    for (let h = 0; h < 24; h++) {
      if (r.hu[h] === HOUR_MARK.full && r.hf[h] >= C.minHourSunKWh) {
        factF[h] += r.hp[h];
        fcstF[h] += r.hf[h];
        continue;
      }
      if (r.hu[h] !== HOUR_MARK.ok) continue;

      factH[h] += r.hp[h];
      fcstH[h] += r.hf[h];
      fact += r.hp[h];
      fcst += r.hf[h];
      hours++;
      used[r.date] = true;
    }
  });

  const daysUsed = Object.keys(used).length;

  if (fcst < C.minForecastKWh)
    return { k: 1, kh: null, fh: null, hours: hours, days: daysUsed, active: false };

  const k = clampCalib_((fact + C.priorKWh) / (fcst + C.priorKWh));

  return {
    k: k,
    kh: fcstH.map((f, h) => {
      const kh = clampCalib_((factH[h] + k * C.hourPriorKWh) / (f + C.hourPriorKWh));
      const bound = fcstF[h] >= C.minBoundKWh ? clampCalib_(factF[h] / fcstF[h]) : 0;
      return round3_(Math.max(kh, bound));
    }),
    fh: fcstH.map(round3_),
    hours: hours,
    days: daysUsed,
    active: true
  };
}

// Поправка для години факту [h, h+1)
function calibK_(calib, h) {
  if (!calib) return 1;

  if (calib.kh && calib.kh[h] !== undefined && calib.kh[h] !== null)
    return calib.kh[h];

  return calib.k || 1;
}

// Енергія дня з погодинною поправкою. hourly[h] — інтервал (h−1, h], тобто
// година факту h−1. Без погодинних даних — загальний коефіцієнт.
function calibratedKWh_(day, calib) {
  if (!day) return null;

  if (!day.hourly)
    return day.kWh * ((calib && calib.k) || 1);

  return day.hourly.reduce((sum, kWh, h) => sum + (kWh || 0) * calibK_(calib, (h + 23) % 24), 0);
}

// Споживання, кВт: ніч і день окремо — середнє з повних днів SmartESS,
// інакше ручне avgConsumptionKW
function getConsumptionRates_(controllerId, cfg) {
  const days =
    getEnergyDays_(controllerId)
      .filter(r => r.complete && r.nightHours > 0 && r.dayHours > 0)
      .slice(-ENERGY_CALIBRATION.consumptionDays);

  if (!days.length) {
    const manual = Number(cfg.avgConsumptionKW);
    return { nightKW: manual, dayKW: manual, source: "ручне" };
  }

  const sum = f => days.reduce((s, r) => s + r[f], 0);

  return {
    nightKW: sum("nightKWh") / sum("nightHours"),
    dayKW: sum("dayKWh") / sum("dayHours"),
    source: "факт за " + days.length + " дн."
  };
}

// Найбільший SOC у кожній годині дня — з історії контролера (аркуш History;
// SOC у SmartESS хибний). Година без точок бере останнє відоме значення,
// до першої точки — null. null замість масиву — історію не прочитали.
function socHourlyMax_(cfg, dateStr) {
  let points;
  try {
    points = getHistory(cfg.socKey, dateStr);
  } catch (e) {
    return null;
  }

  const byHour = Array.from({ length: 24 }, () => []);

  points
    .slice()
    .sort((a, b) => a.ts - b.ts)
    .forEach(p => {
      const v = Number(p.value);
      if (isFinite(v)) byHour[new Date(p.ts * 1000).getHours()].push(v);
    });

  const max = new Array(24).fill(null);
  let last = null;

  for (let h = 0; h < 24; h++) {
    const vals = byHour[h].concat(last === null ? [] : [last]);

    if (vals.length) max[h] = Math.max(...vals);
    if (byHour[h].length) last = byHour[h][byHour[h].length - 1];
  }

  return max;
}

// Позначка години факту [h, h+1) — чи можна нею калібрувати (HOUR_MARK)
function hourMark_(h, fcst, cover, socMax, fullSoc, grid) {
  const C = ENERGY_CALIBRATION;

  if (fcst === null) return HOUR_MARK.noFcst;
  if (fcst < C.minHourSunKWh) return HOUR_MARK.dark;
  if (cover < C.minCover) return HOUR_MARK.gap;
  if (!grid || h < grid.from) return HOUR_MARK.gridUnk;
  if (grid.hours.indexOf(h) >= 0) return HOUR_MARK.grid;
  if (socMax === null) return HOUR_MARK.socUnk;
  if (socMax >= Math.min(fullSoc - C.socMargin, C.learnMaxSoc)) return HOUR_MARK.full;

  return HOUR_MARK.ok;
}

// Години, коли батарея заряджалась від мережі (реле негайного заряду або нічний
// заряд у вікні тарифу), — щотіку. { "YYYY-MM-DD": { from: перша година обліку, hours: [...] } }
function trackGridHours_(gridHours, now, charging) {
  const result = Object.assign({}, gridHours || {});
  const date = ymd_(now);
  const hour = now.getHours();

  const day = result[date]
    ? { from: result[date].from, hours: result[date].hours.slice() }
    : { from: hour, hours: [] };

  if (charging && day.hours.indexOf(hour) < 0)
    day.hours.push(hour);

  result[date] = day;

  const oldest =
    ymd_(new Date(now.getTime() - FORECAST_HISTORY_DAYS * 24 * 3600000));

  Object.keys(result).forEach(d => {
    if (d < oldest) delete result[d];
  });

  return result;
}

// --------------------------------------------------
// Історія прогнозів за датою (3 дні). Ранковому звіту потрібен прогноз
// уже минулого дня, а вечірньому рішенню — на завтра. Свіжий запит до
// Open-Meteo в саму цю мить може не вдатися, тож беремо збережений:
// годинне оновлення картки пише сюди сьогодні й завтра
// --------------------------------------------------

const FORECAST_HISTORY_DAYS = 3;

// days — { "YYYY-MM-DD": прогноз із hourly }; decision — прогноз вечірнього рішення
function rememberForecasts_(history, days, nowDate, decisionFor) {
  history = history || {};

  Object.keys(days || {}).forEach(date => {
    const prevEntry = history[date] || {};

    history[date] = Object.assign({}, days[date], {
      ts: Date.now(),
      decisionKWh: date === decisionFor ? days[date].kWh : prevEntry.decisionKWh
    });
  });

  const oldest =
    ymd_(new Date(nowDate.getTime() - FORECAST_HISTORY_DAYS * 24 * 3600000));

  Object.keys(history).forEach(date => {
    if (date < oldest) delete history[date];
  });

  return history;
}

// Прогноз WeatherAPI — окремим полем, для порівняння з Open-Meteo в ранковому
// звіті; у калібрування не йде (kWh історії — лише Open-Meteo)
function rememberWa_(history, waDays) {
  history = history || {};

  Object.keys(waDays || {}).forEach(date => {
    history[date] = Object.assign(history[date] || {}, { waKWh: waDays[date].kWh });
  });

  return history;
}

function historyForecastKWh_(history, date) {
  const h = history && history[date];
  if (!h) return null;
  return h.decisionKWh ?? h.kWh ?? null;
}

// Запис за вчора: прогноз, факт SmartESS, погодинні дані для калібрування.
// calib — калібрування до цього дня: calibKWh показує, наскільки влучив би
// прогноз із поправкою, яку день ще не бачив.
function buildDayRecord_(cfg, state, dateStr, lat, lon, nightStart, nightEnd, calib) {
  const from = new Date(dateStr + "T00:00:00");
  const to = new Date(from.getTime() + 24 * 3600000);

  const e = smartEssEnergy(from, to, nightStart, nightEnd);

  // Прогноз дня — з історії: той, за яким приймали рішення ввечері, інакше
  // останній годинний. Запит до Open-Meteo — лише якщо історії немає
  const forecastKWh = historyForecastKWh_(state.forecastHistory, dateStr) ??
    ((f) => (f ? f.kWh : null))(forecastSolarDay(cfg, lat, lon, dateStr));

  // погодинний прогноз Open-Meteo — останній збережений (найближчий до факту)
  const hist = state.forecastHistory && state.forecastHistory[dateStr];
  const omHourly = hist && hist.hourly && hist.source !== "weatherapi" ? hist.hourly : null;

  const soc = socHourlyMax_(cfg, dateStr);
  const fullSoc = Number(cfg.fullSocPercent ?? ENERGY_DEFAULTS.fullSocPercent);
  const grid = state.gridHours && state.gridHours[dateStr];

  const hf = [];
  const hp = [];
  let hu = "";
  let maxSoc = null;

  for (let h = 0; h < 24; h++) {
    // hourly[h + 1] — інтервал (h, h + 1], тобто година факту [h, h + 1)
    const fcst = omHourly ? omHourly[h + 1] || 0 : null;
    const socMax = soc ? soc[h] : null;

    hf.push(fcst === null ? null : round3_(fcst));
    hp.push(round3_(e.pvHourly[h]));
    hu += hourMark_(h, fcst, e.pvCover[h], socMax, fullSoc, grid);

    if (socMax !== null && !isInsideWindow(h + 0.5, nightStart, nightEnd))
      maxSoc = Math.max(maxSoc ?? 0, socMax);
  }

  return {
    date: dateStr,
    forecastKWh: forecastKWh,
    calibKWh: omHourly && calib && calib.active ? calibratedKWh_(hist, calib) : null,
    pvKWh: e.pvKWh,
    loadKWh: e.loadKWh,
    nightKWh: e.nightKWh,
    nightHours: e.nightHours,
    dayKWh: e.dayKWh,
    dayHours: e.dayHours,
    complete: e.complete,
    gaps: e.gaps,
    limited: maxSoc !== null && maxSoc >= fullSoc,
    maxSoc: maxSoc,
    hf: hf,
    hp: hp,
    hu: hu,
    // WeatherAPI — для порівняння точності, у калібрування не йде
    waKWh: (hist && hist.waKWh) ?? null
  };
}

// «прогноз 13.7 (+12%)» — відхилення факту від прогнозу
function forecastVsFact_(label, forecast, fact) {
  if (forecast === null || forecast === undefined) return label + " —";

  return label + " " + forecast.toFixed(1) +
    (forecast > 0
      ? " (" + (fact >= forecast ? "+" : "") + ((fact / forecast - 1) * 100).toFixed(0) + "%)"
      : "");
}

// «враховано 5 год сонця з 9; не враховано: батарея майже повна — 3, заряд від мережі — 1»
function hourMarksSummary_(hu) {
  const reasons = [
    [HOUR_MARK.full, "батарея майже повна"],
    [HOUR_MARK.grid, "заряд від мережі"],
    [HOUR_MARK.gap, "пропуски даних"],
    [HOUR_MARK.socUnk, "невідомий SOC"],
    [HOUR_MARK.gridUnk, "ще не вели облік заряду від мережі"]
  ];

  const count = m => hu.split(m).length - 1;
  const sunHours = 24 - count(HOUR_MARK.dark) - count(HOUR_MARK.noFcst);

  const skipped =
    reasons
      .filter(([m]) => count(m) > 0)
      .map(([m, text]) => text + " — " + count(m));

  return "враховано " + count(HOUR_MARK.ok) + " год сонця з " + sunHours +
    (skipped.length ? "; не враховано: " + skipped.join(", ") : "");
}

// «9 год 0.80, 10 год 0.75, …» — години, для яких уже є помітні дані
function calibHoursText_(calib) {
  if (!calib.kh || !calib.fh) return "";

  const parts = [];

  for (let h = 0; h < 24; h++)
    if (calib.fh[h] >= ENERGY_CALIBRATION.reportHourKWh)
      parts.push(h + " год " + calib.kh[h].toFixed(2));

  return parts.join(", ");
}

function buildMorningReport_(r, calib, rates) {
  const lines = [];
  const pctDiff = (f) => f > 0 ? " (" + (r.pvKWh >= f ? "+" : "−") + Math.abs((r.pvKWh / f - 1) * 100).toFixed(0) + " %)" : "";

  lines.push("📊 *Енергія за " + dm_(r.date) + "*");
  lines.push(TG_LINE);
  lines.push("☀️ Генерація: *" + r.pvKWh.toFixed(1) + " кВт·год*");
  lines.push("      прогноз " + (r.forecastKWh ?? 0).toFixed(1) + pctDiff(r.forecastKWh) +
    (r.calibKWh !== null && r.calibKWh !== undefined ? " · з поправкою " + r.calibKWh.toFixed(1) + pctDiff(r.calibKWh) : "") +
    (r.waKWh !== null && r.waKWh !== undefined ? " · WeatherAPI " + r.waKWh.toFixed(1) : ""));
  lines.push("🏠 Споживання: *" + r.loadKWh.toFixed(1) + " кВт·год* (ніч " + r.nightKWh.toFixed(1) +
    " · день " + r.dayKWh.toFixed(1) + ")");

  if (r.limited)
    lines.push("🔋 Батарея доходила до " + r.maxSoc.toFixed(0) + " % — сонце могло бути зрізане");
  if (!r.complete)
    lines.push("⚠️ Неповні дані SmartESS — день у споживанні не враховано");

  lines.push(TG_LINE);

  if (r.hu.indexOf(HOUR_MARK.noFcst) >= 0) {
    lines.push("🎓 Навчання: погодинного прогнозу немає — день пропущено");
  } else {
    const count = m => r.hu.split(m).length - 1;
    const sunHours = 24 - count(HOUR_MARK.dark) - count(HOUR_MARK.noFcst);
    lines.push("🎓 Навчання: " + count(HOUR_MARK.ok) + " з " + sunHours + " сонячних годин" +
      (count(HOUR_MARK.full) ? " · повна батарея — " + count(HOUR_MARK.full) : "") +
      (count(HOUR_MARK.grid) ? " · заряд від мережі — " + count(HOUR_MARK.grid) : ""));
  }

  lines.push(calib.active
    ? "📐 Поправка прогнозу ×" + calib.k.toFixed(2) + " (" + calib.hours + " год за " + calib.days + " дн.)"
    : "📐 Поправка: ще накопичуємо дані (" + calib.hours + " год)");

  return lines.join("\n");
}

// --------------------------------------------------
// Основний цикл рішень (тригер раз на 15 хв)
// --------------------------------------------------

function energyManagerTick() {

  registerEnergyManagerApp();
  migrateLegacyEnergyConfig_();

  const instances =
    getEnabledInstancesForAllControllers(ENERGY_APP_ID);

  instances.forEach(cfg => {

    try {
      evaluateEnergyDecision(cfg.controllerId, cfg);
    } catch (e) {
      console.error("energyManagerTick(" + cfg.controllerId + "): " + e);
    }
  });
}

// Два рішення:
// - нічний заряд — раз на добу, за ENERGY_DEFAULTS.reportLeadHours до нічного тарифу:
//   без заряду вночі будинок живиться від батареї, тож перевіряємо дві
//   найнижчі точки — кінець ночі і початок наступної ночі (після дня з сонцем);
//   якщо хоч одна нижче резерву — заряд на всю ніч (подія в scheduler.json);
// - негайний заряд — кожен тік: якщо до нічного тарифу батарея опуститься нижче
//   резерву, вмикаємо реле зараз і тримаємо до цільового SOC.
// Окремо: ранковий звіт «прогноз vs факт» (SmartESS) і картка на дашборді.
function evaluateEnergyDecision(controllerId, cfg) {
  if (!cfg.socKey || !cfg.controlKey || !cfg.avgConsumptionKW || !cfg.batteryCapacityKWh)
    return; // конфіг ще не заповнений повністю

  const json =
    PropertiesService
      .getScriptProperties()
      .getProperty("last_status");

  if (!json) return;

  const controllers = JSON.parse(json);

  const controller =
    controllers.find(c => c.controllerId === controllerId);

  if (!controller || !controller.values || !controller.values.values)
    return;

  const states = getEnergyStates();
  const prev = states[controllerId] || {};

  const socEntry =
    controller.values.values.find(v => String(v.key) === String(cfg.socKey));

  if (!socEntry || socEntry.valid !== true) {
    // датчик SOC зараз недоступний — не приймаємо рішень наосліп
    publishEnergyDashboardStatus_(controllerId, cfg, prev.decision, null, prev);
    return;
  }

  const socPercent = Number(socEntry.value);

  const localtime =
    (controller.status && controller.status.localtime) || {};

  const weatherToken = controller.weatherToken || "";   // для запасного WeatherAPI

  const nightStart = localtime.night_start ?? 23;
  const nightEnd = localtime.night_end ?? 8;

  const now =
    localtime.iso
      ? new Date(localtime.iso.replace(" ", "T"))
      : new Date();

  const currentHour = now.getHours() + now.getMinutes() / 60;
  const todayStr = ymd_(now);

  const midnight = new Date(now);
  midnight.setHours(0, 0, 0, 0);
  const yesterdayStr = ymd_(new Date(now.getTime() - 24 * 3600000));
  const tomorrowStr = ymd_(new Date(now.getTime() + 24 * 3600000));

  const cap = Number(cfg.batteryCapacityKWh);
  const reservePercent = Number(cfg.reserveSocPercent ?? ENERGY_DEFAULTS.reserveSocPercent);
  const reserveKWh = reservePercent / 100 * cap;
  const energyNow = socPercent / 100 * cap;

  const insideNightWindow =
    isInsideWindow(currentHour, nightStart, nightEnd);

  const ess = smartEssConfigured();

  const state = {
    nightCharge: !!prev.nightCharge,
    chargeTo: prev.chargeTo ?? Number(cfg.targetSocPercent ?? ENERGY_DEFAULTS.targetSocPercent),
    nightDone: !!prev.nightDone,
    reportFor: prev.reportFor || null,
    report: prev.report || null,
    forecastKWh: prev.forecastKWh || 0,
    forecastRawKWh: prev.forecastRawKWh,
    forecastFor: prev.forecastFor || null,
    forecastCache: prev.forecastCache || null,
    forecastHistory: prev.forecastHistory || {},
    morningFor: prev.morningFor || null,
    today: prev.today || null,
    gridHours: prev.gridHours || {}
  };

  // --- ранковий звіт за вчора (SmartESS) ---
  // Від кінця ночі + morningLeadHours (08:30) до вечірнього звіту; якщо SmartESS
  // не відповів — повтор на наступному тіку.

  const morningHour = nightEnd + ENERGY_DEFAULTS.morningLeadHours;

  const reportHour =
    (nightStart - ENERGY_DEFAULTS.reportLeadHours + 24) % 24;

  if (ess && state.morningFor !== yesterdayStr &&
      isInsideWindow(currentHour, morningHour, reportHour)) {
    try {
      const record =
        buildDayRecord_(cfg, state, yesterdayStr, localtime.lat, localtime.lon, nightStart, nightEnd,
          getCalibration_(controllerId));

      saveEnergyDay_(controllerId, record);
      state.morningFor = yesterdayStr;

      sendTelegram(
        buildMorningReport_(record, getCalibration_(controllerId), getConsumptionRates_(controllerId, cfg))
      );
    } catch (e) {
      console.error("Енергоменеджер, звіт за " + yesterdayStr + ": " + e);
    }
  }

  // Запис, що лишився без прогнозу (Open-Meteo не відповів), — дозаповнити з
  // історії, щоб калібрування не втратило день
  // історії немає — один свіжий запит за тік (Open-Meteo віддає і минулі дні)
  const backfillFrom =
    ymd_(new Date(now.getTime() - FORECAST_HISTORY_DAYS * 24 * 3600000));
  let freshTried = false;

  getEnergyDays_(controllerId)
    .filter(r => r.forecastKWh === null && r.date >= backfillFrom)
    .forEach(r => {
      let kWh = historyForecastKWh_(state.forecastHistory, r.date);

      if (kWh === null && !freshTried) {
        freshTried = true;
        const f = forecastSolarDay(cfg, localtime.lat, localtime.lon, r.date);
        kWh = f ? f.kWh : null;
      }

      if (kWh === null) return;
      saveEnergyDay_(controllerId, Object.assign({}, r, { forecastKWh: kWh }));
    });

  const calib = getCalibration_(controllerId);
  const rates = getConsumptionRates_(controllerId, cfg);

  // --- прогноз на сьогодні й завтра (для картки) — раз на годину ---

  // Контролер бере Open-Meteo зі своєї IP раз на ~годину (команда fetch_forecast);
  // відповіді приходять у наступному знімку, тож тут — лише попросити
  requestControllerForecast_(controllerId, cfg, localtime.lat, localtime.lon, todayStr, tomorrowStr);

  // Кеш з Open-Meteo живе годину; з WeatherAPI — до першого тіку, коли
  // з'явиться Open-Meteo (від контролера чи напряму)
  const cacheFresh =
    state.forecastCache &&
    state.forecastCache.days &&
    state.forecastCache.days[todayStr] &&
    state.forecastCache.days[tomorrowStr] &&
    state.forecastCache.src === "om" &&
    Date.now() - state.forecastCache.ts < 3600000;

  if (!cacheFresh) {
    const om =
      controllerSolarDays_(controllerId, cfg, localtime.lat, localtime.lon, todayStr, tomorrowStr, 90 * 60000) ||
      forecastSolarDays(cfg, localtime.lat, localtime.lon, todayStr, tomorrowStr);
    const wa = weatherApiSolarDays_(cfg, localtime.lat, localtime.lon, weatherToken, todayStr, tomorrowStr);

    // для картки й погодинної симуляції — Open-Meteo, без нього WeatherAPI
    const days = om || wa;
    if (days) state.forecastCache = { ts: Date.now(), days: days, src: om ? "om" : "wa" };

    if (om) state.forecastHistory = rememberForecasts_(state.forecastHistory, om, now, null);
    if (wa) state.forecastHistory = rememberWa_(state.forecastHistory, wa);
  }

  // --- щоденне рішення про нічний заряд ---
  // Вікно звіту — від reportHour до кінця ночі: якщо тригер пропустив 21:30
  // (або застосунок щойно ввімкнули), рішення приймається з першим тіком.

  const hoursToMorning = hoursUntil(currentHour, nightEnd);

  // день, що настає після найближчої ночі, — ключ рішення на цю ніч
  const forecastFor =
    ymd_(new Date(now.getTime() + hoursToMorning * 3600 * 1000));

  let reportedNow = false;

  if (isInsideWindow(currentHour, reportHour, nightEnd) && state.reportFor !== forecastFor) {

    // Джерела за точністю: свіжий Open-Meteo → Open-Meteo з історії (годинне
    // оновлення картки, не старіший за 12 год) → WeatherAPI → старий Open-Meteo
    const h = state.forecastHistory[forecastFor];
    const histOm = h && h.kWh !== undefined && h.hourly
      ? Object.assign({}, h, { fromCache: true })
      : null;
    const histOmFresh = histOm && Date.now() - h.ts < 12 * 3600000;

    const freshOm =
      (controllerSolarDays_(controllerId, cfg, localtime.lat, localtime.lon,
         forecastFor, forecastFor, 3 * 3600000) || {})[forecastFor] ||
      forecastSolarDay(cfg, localtime.lat, localtime.lon, forecastFor);

    const wa = freshOm || histOmFresh
      ? null
      : (weatherApiSolarDays_(cfg, localtime.lat, localtime.lon, weatherToken,
           forecastFor, forecastFor) || {})[forecastFor] || null;

    const raw = freshOm || (histOmFresh ? histOm : null) || wa || histOm;

    // прогноз рішення Open-Meteo — для ранкового звіту й калібрування
    if (raw && raw.source !== "weatherapi") {
      const day = {};
      day[forecastFor] = raw;
      state.forecastHistory = rememberForecasts_(state.forecastHistory, day, now, forecastFor);
    }

    const forecast =
      raw ? Object.assign({}, raw, { kWh: calibratedKWh_(raw, calib), rawKWh: raw.kWh }) : null;

    const dayHours = hoursUntil(nightEnd, nightStart);
    const nightUseKWh = rates.nightKW * hoursToMorning;
    const dayUseKWh = rates.dayKW * dayHours;

    // погодинно: ніч до nightEnd, далі день із сонцем до наступної ночі
    // Сонце дня рішення — лише з raw: без прогнозу його немає, як і пише звіт
    // (раніше симуляція тихо брала старий кеш картки, а звіт казав «без сонця»)
    const sunDays = Object.assign({}, state.forecastCache ? state.forecastCache.days : {});
    delete sunDays[forecastFor];
    if (raw) sunDays[forecastFor] = raw;

    const tMorning = currentHour + hoursToMorning;

    const night =
      simulateBattery_(energyNow, cap, midnight, currentHour, tMorning, sunDays, calib, rates, nightStart, nightEnd);

    const day =
      simulateBattery_(night.end, cap, midnight, tMorning, tMorning + dayHours, sunDays, calib, rates, nightStart, nightEnd);

    const eMorning = night.end;
    const eEvening = day.end;

    state.nightCharge = night.min < reserveKWh || day.min < reserveKWh;
    // До якого SOC заряджати: щоб найнижча точка до наступної ночі була над резервом із
    // запасом 5 %, але не вище цілі. Решту місця лишаємо сонцю — повна зранку батарея
    // зрізала генерацію, і прогноз «вчився», що сонця мало
    const target = Number(cfg.targetSocPercent ?? ENERGY_DEFAULTS.targetSocPercent);
    const deficit = reserveKWh - Math.min(night.min, day.min);
    state.chargeTo = Math.round(Math.min(target,
      Math.max(reservePercent + 10, (eMorning + deficit) / cap * 100 + 5)));
    state.nightDone = false;
    state.reportFor = forecastFor;
    state.forecastFor = forecastFor;
    state.forecastKWh = forecast ? forecast.kWh : 0;
    state.forecastRawKWh = raw ? raw.kWh : null;

    state.report =
      buildDailyReport_({
        nightCharge: state.nightCharge,
        chargeTo: state.chargeTo,
        nightStart, nightEnd,
        socPercent, energyNow, cap,
        reservePercent, reserveKWh,
        forecast, forecastFor, calib, rates,
        nightUseKWh, nightHours: hoursToMorning,
        dayUseKWh, dayHours,
        eMorning, eEvening,
        lowMorning: night.min < reserveKWh,
        lowEvening: day.min < reserveKWh,
        dayMin: day.min
      });

    sendTelegram(state.report);
    reportedNow = true;
  }

  // --- негайний заряд ---
  // Погодинно до нічного тарифу: сонце, що ще буде сьогодні, мінус споживання.
  // Без прогнозу сонце не враховуємо. Рішення — за найнижчою точкою на шляху.

  const hoursToNight = hoursUntil(currentHour, nightStart);

  const todayForecast =
    state.forecastCache && state.forecastCache.days && state.forecastCache.days[todayStr];

  const sunRemainingKWh =
    solarRemaining_(todayForecast, currentHour, calib);

  const energyAtNight =
    simulateBattery_(
      energyNow, cap, midnight, currentHour, currentHour + hoursToNight,
      (state.forecastCache && state.forecastCache.days) || {}, calib, rates, nightStart, nightEnd
    ).min;

  let immediate = false;

  // Вмикаємо, лише коли прогноз нижче резерву з запасом (нестача в 1–2 % — похибка прогнозу),
  // і заряджаємо не до цілі, а доки прогноз до ночі не стане на immediateMarginPercent вище
  // резерву — решту місця лишаємо сонцю й нічному тарифу. Ціль — верхня межа: вище неї
  // старт дав би «увімкнув → наступного тіку завершено → знову увімкнув»
  const target = Number(cfg.targetSocPercent ?? ENERGY_DEFAULTS.targetSocPercent);
  const triggerKWh = reserveKWh - ENERGY_DEFAULTS.immediateTriggerPercent / 100 * cap;
  const enoughKWh = reserveKWh + ENERGY_DEFAULTS.immediateMarginPercent / 100 * cap;

  if (!insideNightWindow) {
    if (prev.immediate)
      immediate = socPercent < target && energyAtNight < enoughKWh;
    else
      immediate = socPercent < target && energyAtNight < triggerKWh;
  }

  // Орієнтовно, на якому SOC заряд вимкнеться (сьогоднішній прогноз не зміниться)
  const stopAt =
    Math.min(target, Math.round(socPercent + (enoughKWh - energyAtNight) / cap * 100));

  if (immediate && !prev.immediate) {
    sendTelegram(
      "🔌 *Заряд від мережі: негайно*\n" + TG_LINE + "\n" +
      "🔋 Батарея: *" + socPercent.toFixed(0) + " %* · резерв " + reservePercent + " %\n" +
      "📉 До " + pad2(nightStart) + ":00 без заряду ≈ " + pct_(energyAtNight, cap) + " % ⚠️\n" +
      (sunRemainingKWh > 0 ? "☀️ Сонця ще сьогодні: " + sunRemainingKWh.toFixed(1) + " кВт·год\n" : "") +
      TG_LINE + "\n" +
      "→ Вимкну на ≈" + stopAt + " %. Немає мережі — увімкнеться, щойно з'явиться."
    );
  } else if (!immediate && prev.immediate) {
    sendTelegram("✅ *Негайний заряд завершено* · батарея " + socPercent.toFixed(0) + " %");
  }

  // --- реле ---
  // Усередині нічного вікна реле веде локальний scheduler.json на контролері;
  // втручаємось лише коли негайний заряд закінчився вночі без нічного заряду
  // або рішення про нічний заряд прийнято вже після початку ночі.

  let controlValue = prev.controlValue || 0;

  // Нічний заряд дійшов до потрібного рівня — вимикаємо реле. Розклад контролера вмикає
  // реле лише на старті вікна (і вимикає в кінці), тож до ранку воно лишиться вимкненим
  let stopNight = false;
  if (!insideNightWindow) state.nightDone = false;
  else if (state.nightCharge && !state.nightDone && !immediate && socPercent >= state.chargeTo) {
    state.nightDone = true;
    stopNight = true;
  }

  if (immediate)
    controlValue = 1;
  else if (!insideNightWindow)
    controlValue = 0;
  else if (stopNight || state.nightDone)
    controlValue = 0;
  else if (reportedNow)
    controlValue = state.nightCharge ? 1 : 0;
  else if (prev.immediate && !state.nightCharge)
    controlValue = 0;

  if (stopNight)
    sendTelegram("🔋 *Нічний заряд завершено* · батарея " + socPercent.toFixed(0) + " % (потрібно було " +
      state.chargeTo + " %)\nРешту місця лишаю сонцю.");

  // Контролер читає payload.value.state (cloudsync.cpp), як і сторінка керування; голе
  // число давало state = 0 — реле не вмикалось, а ack приходив «ok». Стан, збережений
  // до виправлення (без controlPayload), вважаємо не відправленим: увімкнене — шлемо ще раз
  const resendOld =
    prev.controlPayload !== ENERGY_CONTROL_PAYLOAD && controlValue === 1;

  if (controlValue !== prev.controlValue || resendOld || stopNight) {
    queueControl(controllerId, cfg.controlKey, { state: controlValue });
  }

  // Години заряду від мережі — для калібрування: поки батарея бере енергію з
  // мережі, інвертор бере менше сонця, і такі години прогнозу не вчать
  const gridHours =
    trackGridHours_(prev.gridHours, now,
      controlValue === 1 || (insideNightWindow && state.nightCharge && !state.nightDone));

  // Подія в розкладі одна; вмикаємо/вимикаємо її за рішенням. Звіряємо щотіку з
  // тим, що реально в розкладі контролера (last_status): так прибираються й
  // дублікати, і ручні зміни подію не ламають. Команда — лише коли щось не так
  ensureNightChargeEvent(
    controllerId, cfg, cfg.controlLabel, nightStart, nightEnd, state.nightCharge
  );

  // --- сьогоднішні генерація й споживання (картка) ---

  if (ess) {
    try {
      const from = new Date(now);
      from.setHours(0, 0, 0, 0);

      const e = smartEssEnergy(from, new Date(), nightStart, nightEnd);

      state.today = { date: todayStr, pvKWh: e.pvKWh, loadKWh: e.loadKWh, ts: Date.now() };
    } catch (e) {
      console.error("Енергоменеджер, SmartESS сьогодні: " + e);
    }
  }

  const decision =
    immediate ? "immediate" : state.nightCharge ? "night" : "solar";

  const next = {
    decision: decision,
    immediate: immediate,
    nightCharge: state.nightCharge,
    chargeTo: state.chargeTo,
    nightDone: state.nightDone,
    controlValue: controlValue,
    controlPayload: ENERGY_CONTROL_PAYLOAD,
    nightEventPresent: state.nightCharge,
    reportFor: state.reportFor,
    report: state.report,
    morningFor: state.morningFor,
    updatedAt: new Date().toISOString(),
    socPercent: socPercent,
    runwayHours: energyNow / rates.dayKW,
    forecastKWh: state.forecastKWh,
    forecastRawKWh: state.forecastRawKWh,
    forecastFor: state.forecastFor,
    forecastCache: state.forecastCache,
    forecastHistory: state.forecastHistory,
    today: state.today,
    gridHours: gridHours,
    calibration: calib,
    rates: rates
  };

  states[controllerId] = next;

  saveEnergyStates(states);

  publishEnergyDashboardStatus_(controllerId, cfg, decision, {
    socPercent,
    lowSoc: socPercent < reservePercent,
    todayStr,
    tomorrowStr
  }, next);
}

const ENERGY_DECISION_ICONS = {
  immediate: "fa-bolt",
  night:     "fa-moon",
  solar:     "fa-sun"
};

// Картка на дашборді: SOC (графік за натисканням), генерація й споживання
// за сьогодні (SmartESS), прогноз сонця на сьогодні/завтра (з калібруванням).
// calc === null — немає свіжого SOC (OFFLINE).
function publishEnergyDashboardStatus_(controllerId, cfg, decision, calc, state) {
  state = state || {};

  const calib = state.calibration || null;
  const days = (state.forecastCache && state.forecastCache.days) || {};

  const kWh = v => (v === null || v === undefined ? "--" : v.toFixed(1));

  const today = calc && state.today && state.today.date === calc.todayStr ? state.today : null;

  // з годинного кешу, інакше з історії прогнозів (Open-Meteo не відповів)
  const history = state.forecastHistory || {};
  const forecastFor = date =>
    days[date] ? calibratedKWh_(days[date], calib) :
    history[date] && history[date].hourly ? calibratedKWh_(history[date], calib) :
    history[date] && history[date].waKWh !== undefined
      ? history[date].waKWh * ((calib && calib.k) || 1)
      : null;

  const meta = [
    {
      name: "SOC",
      val: calc ? calc.socPercent.toFixed(0) : "--",
      units: "%",
      key: cfg.socKey
    },
    { name: "Генерація сьогодні", val: kWh(today && today.pvKWh), units: "кВт·год" },
    { name: "Спожито сьогодні", val: kWh(today && today.loadKWh), units: "кВт·год" },
    { name: "Прогноз генерації на сьогодні", val: kWh(calc && forecastFor(calc.todayStr)), units: "кВт·год" },
    { name: "Прогноз генерації на завтра", val: kWh(calc && forecastFor(calc.tomorrowStr)), units: "кВт·год" }
  ];

  let status = "OK";

  if (!calc)
    status = "OFFLINE";
  else if (decision === "immediate" || calc.lowSoc)
    status = "WARN";

  publishInstanceStatus(
    ENERGY_APP_ID,
    controllerId,
    { id: "default", name: "Енергоменеджер", view: "card", unit: "%" },
    {
      online: !!calc,
      value: calc ? calc.socPercent.toFixed(0) : "--",
      status: status,
      defaultIcon: ENERGY_DECISION_ICONS[decision] || "fa-bolt",
      meta: meta
    }
  );
}

// --------------------------------------------------
// Одноразове встановлення тригера (запустити вручну з редактора)
// --------------------------------------------------

function installEnergyManagerTrigger() {
  removeEnergyManagerTrigger();

  ScriptApp.newTrigger("energyManagerTick")
    .timeBased()
    .everyMinutes(15)
    .create();
}

function removeEnergyManagerTrigger() {
  ScriptApp.getProjectTriggers().forEach(t => {
    if (t.getHandlerFunction() === "energyManagerTick") {
      ScriptApp.deleteTrigger(t);
    }
  });
}
