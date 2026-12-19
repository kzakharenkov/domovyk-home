// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// ============================================================
// SmartESS (DESS Monitor) — читання даних інверторів для
// енергоменеджера: генерація PV і споживання будинку.
//
// Перенесено з savekw (Apps Script-версія smartESS-service), лише
// читання: керування інверторами лишається на реле контролера.
//
// Облікові дані — окремі ключі Script Properties, НЕ конфіг
// енергоменеджера: збереження його налаштувань їх не зачіпає.
// Пароль сюди не потрапляє — сторінка хешує його в браузері (SHA-1),
// а підпис входу DESS і так використовує лише sha1(пароль).
// Назовні (на сторінку) віддаємо тільки логін і прапорці «задано».
// ============================================================

const SMARTESS_PROPS = {
  user:       "smartess_user",
  pwdSha1:    "smartess_pwd_sha1",
  companyKey: "smartess_company_key",
  url:        "smartess_url",
  session:    "smartess_session"    // { token, secret, expiresAt } — поновлюється сам
};

const SMARTESS_DEFAULT_URL = "https://web.dessmonitor.com/public/";

// --------------------------------------------------
// Облікові дані
// --------------------------------------------------

function getSmartEssCredsInfo() {
  const props = PropertiesService.getScriptProperties();

  return {
    user:          props.getProperty(SMARTESS_PROPS.user) || null,
    hasPassword:   !!props.getProperty(SMARTESS_PROPS.pwdSha1),
    hasCompanyKey: !!props.getProperty(SMARTESS_PROPS.companyKey),
    url:           props.getProperty(SMARTESS_PROPS.url) || SMARTESS_DEFAULT_URL
  };
}

// Порожнє поле — «не змінювати»: щоб змінити лише пароль, решту не вводять.
function saveSmartEssCreds(update) {
  update = update || {};

  const props = PropertiesService.getScriptProperties();
  const clean = v => (typeof v === "string" ? v.trim() : "");

  const user = clean(update.user);
  const pwdSha1 = clean(update.pwdSha1).toLowerCase();
  const companyKey = clean(update.companyKey);
  const url = clean(update.url);

  if (pwdSha1 && !/^[0-9a-f]{40}$/.test(pwdSha1))
    throw new Error("Некоректний хеш пароля");

  if (url && !/^https:\/\//.test(url))
    throw new Error("Адреса API має починатися з https://");

  if (user) props.setProperty(SMARTESS_PROPS.user, user);
  if (pwdSha1) props.setProperty(SMARTESS_PROPS.pwdSha1, pwdSha1);
  if (companyKey) props.setProperty(SMARTESS_PROPS.companyKey, companyKey);
  if (url) props.setProperty(SMARTESS_PROPS.url, url);

  // нові облікові дані — стара сесія недійсна
  props.deleteProperty(SMARTESS_PROPS.session);

  return getSmartEssCredsInfo();
}

function deleteSmartEssCreds() {
  const props = PropertiesService.getScriptProperties();

  Object.keys(SMARTESS_PROPS).forEach(k => props.deleteProperty(SMARTESS_PROPS[k]));

  return getSmartEssCredsInfo();
}

// --------------------------------------------------
// Підпис і запити
// --------------------------------------------------

function smartEssSha1_(text) {
  const raw =
    Utilities.computeDigest(
      Utilities.DigestAlgorithm.SHA_1,
      text,
      Utilities.Charset.UTF_8
    );

  // computeDigest повертає знакові байти (-128..127)
  return raw
    .map(b => ("0" + (b & 0xff).toString(16)).slice(-2))
    .join("");
}

function smartEssBaseUrl_() {
  return PropertiesService.getScriptProperties().getProperty(SMARTESS_PROPS.url) ||
    SMARTESS_DEFAULT_URL;
}

function smartEssFetch_(url) {
  const res = UrlFetchApp.fetch(url, { method: "get", muteHttpExceptions: true });

  if (res.getResponseCode() !== 200)
    return { err: -res.getResponseCode(), desc: "HTTP " + res.getResponseCode() };

  try {
    return JSON.parse(res.getContentText());
  } catch (e) {
    return { err: -1, desc: "Некоректна відповідь SmartESS" };
  }
}

// Вхід: sign = sha1(salt + sha1(пароль) + action). Повертає сесію або кидає помилку.
function smartEssAuth_() {
  const props = PropertiesService.getScriptProperties();

  const user = props.getProperty(SMARTESS_PROPS.user);
  const pwdSha1 = props.getProperty(SMARTESS_PROPS.pwdSha1);
  const companyKey = props.getProperty(SMARTESS_PROPS.companyKey);

  if (!user || !pwdSha1 || !companyKey)
    throw new Error("Облікові дані SmartESS не задано");

  const action =
    "&action=authSource&usr=" + user + "&source=1&company-key=" + companyKey;

  const salt = String(Date.now());
  const sign = smartEssSha1_(salt + pwdSha1 + action);

  const response =
    smartEssFetch_(smartEssBaseUrl_() + "?sign=" + sign + "&salt=" + salt + action);

  if (response.err !== 0 || !response.dat)
    throw new Error("Вхід у SmartESS: " + (response.desc || ("помилка " + response.err)));

  const session = {
    token: response.dat.token,
    secret: response.dat.secret,
    // expire — секунди життя токена; без нього вважаємо добу
    expiresAt: Date.now() + (Number(response.dat.expire) || 86400) * 1000
  };

  props.setProperty(SMARTESS_PROPS.session, JSON.stringify(session));

  return session;
}

function smartEssSession_() {
  const json =
    PropertiesService.getScriptProperties().getProperty(SMARTESS_PROPS.session);

  if (json) {
    try {
      const s = JSON.parse(json);

      // запас 10 хв, щоб токен не сплив посеред запиту
      if (s.token && s.expiresAt > Date.now() + 600000)
        return s;
    } catch (e) {
      // зіпсована сесія — просто увійдемо знову
    }
  }

  return smartEssAuth_();
}

// Запит з токеном: sign = sha1(salt + secret + token + action).
// Якщо сервер відхилив сесію — один повторний вхід і повтор запиту.
function smartEssCall_(action) {
  let session = smartEssSession_();

  for (let attempt = 0; attempt < 2; attempt++) {
    const salt = String(Date.now());
    const sign = smartEssSha1_(salt + session.secret + session.token + action);

    const response =
      smartEssFetch_(
        smartEssBaseUrl_() +
        "?sign=" + sign + "&salt=" + salt + "&token=" + session.token + action
      );

    if (response.err === 0 || attempt === 1)
      return response;

    session = smartEssAuth_();
  }
}

function smartEssDeviceAction_(device) {
  return "&pn=" + device.pn + "&sn=" + device.sn +
    "&devcode=" + device.devcode + "&devaddr=" + device.devaddr;
}

// --------------------------------------------------
// Дані
// --------------------------------------------------

// Усі інвертори облікового запису
function smartEssListDevices() {
  const response =
    smartEssCall_("&action=webQueryDeviceEs&source=1&devtype=2304&page=0&pagesize=500");

  if (response.err !== 0)
    throw new Error("Список інверторів: " + (response.desc || ("помилка " + response.err)));

  return ((response.dat && response.dat.device) || []).map(d => ({
    pn: d.pn,
    sn: d.sn,
    devcode: d.devcode,
    devaddr: d.devaddr,
    alias: d.devalias || d.alias || d.pn,
    status: d.status
  }));
}

// Погодинний графік одного параметра за день (dateStr — YYYY-MM-DD)
function smartEssDayChart(device, parameter, dateStr) {
  return smartEssCall_(
    "&action=querySPDeviceKeyParameterOneDay&source=1" +
    smartEssDeviceAction_(device) +
    "&i18n=en_US&parameter=" + parameter +
    "&chartStatus=false&date=" + dateStr
  );
}

// Поточні значення всіх параметрів пристрою (назви, одиниці)
function smartEssLastData(device) {
  return smartEssCall_(
    "&action=queryDeviceLastData&source=1" +
    smartEssDeviceAction_(device) +
    "&i18n=en_US"
  );
}

// --------------------------------------------------
// Енергія за день — інтеграл денних графіків усіх інверторів
// --------------------------------------------------

const SMARTESS_PV_PARAM = "PV_OUTPUT_POWER";      // кВт, генерація панелей
const SMARTESS_LOAD_PARAM = "LOAD_ACTIVE_POWER";  // кВт, навантаження на виході інвертора
const SMARTESS_MAX_STEP_MS = 30 * 60 * 1000;      // точки ~раз на 10 хв; довший проміжок — пропуск даних
const SMARTESS_MAX_GAP_H = 1;                     // пропусків більше — день неповний

const SMARTESS_DEVICES_PROPERTY = "smartess_devices"; // { ts, devices } — список і зсуви годинників

function smartEssConfigured() {
  const info = getSmartEssCredsInfo();
  return !!(info.user && info.hasPassword && info.hasCompanyKey);
}

function parseLocalTs_(s) {
  // "2026-11-06 13:51:06" — місцевий час (часовий пояс скрипта — Europe/Kyiv)
  return new Date(String(s).replace(" ", "T"));
}

function findTimestamp_(dat) {
  let found = null;

  const visit = node => {
    if (found || !node || typeof node !== "object") return;

    if (Array.isArray(node)) {
      node.forEach(visit);
      return;
    }

    if ((node.title || node.name || node.par) === "Timestamp" && node.val) {
      found = node.val;
      return;
    }

    Object.keys(node).forEach(k => visit(node[k]));
  };

  visit(dat);

  return found;
}

// Годинник інвертора може бути зсунутий (у другого — на годину вперед),
// а графіки DESS — у часі інвертора. Зсув = час останніх даних − зараз,
// округлений до години (менше 45 хв вважаємо запізненням вивантаження).
function smartEssClockOffsetH_(device) {
  const last = smartEssLastData(device);

  if (last.err !== 0)
    return 0;

  const ts = findTimestamp_(last.dat);

  if (!ts)
    return 0;

  const diffH = (parseLocalTs_(ts).getTime() - Date.now()) / 3600000;

  return Math.abs(diffH) < 0.75 ? 0 : Math.round(diffH);
}

// Список інверторів зі зсувами годинників — раз на добу
function smartEssDevicesCached_() {
  const props = PropertiesService.getScriptProperties();

  try {
    const cached = JSON.parse(props.getProperty(SMARTESS_DEVICES_PROPERTY) || "null");

    if (cached && Date.now() - cached.ts < 24 * 3600000)
      return cached.devices;
  } catch (e) {
    // перечитаємо
  }

  const devices =
    smartEssListDevices().map(d =>
      Object.assign(d, { offsetH: smartEssClockOffsetH_(d) })
    );

  props.setProperty(
    SMARTESS_DEVICES_PROPERTY,
    JSON.stringify({ ts: Date.now(), devices: devices })
  );

  return devices;
}

function ymdLocal_(d) {
  return Utilities.formatDate(d, "Europe/Kyiv", "yyyy-MM-dd");
}

// Точки графіка параметра в реальному часі за [from, to).
// З урахуванням зсуву годинника може знадобитися сусідня дата інвертора.
function smartEssPoints_(device, parameter, from, to) {
  const offsetMs = (device.offsetH || 0) * 3600000;

  const dates = {};
  dates[ymdLocal_(new Date(from.getTime() + offsetMs))] = true;
  dates[ymdLocal_(new Date(to.getTime() - 1 + offsetMs))] = true;

  const points = [];

  Object.keys(dates).forEach(dateStr => {
    const r = smartEssDayChart(device, parameter, dateStr);

    if (r.err !== 0)
      throw new Error(parameter + " " + dateStr + ": " + (r.desc || ("помилка " + r.err)));

    ((r.dat && r.dat.detail) || []).forEach(p => {
      const t = parseLocalTs_(p.ts).getTime() - offsetMs;

      if (t >= from.getTime() && t < to.getTime())
        points.push({ t: t, kw: Number(p.val) || 0 });
    });
  });

  return points.sort((a, b) => a.t - b.t);
}

// Інтеграл кВт → кВт·год; окремо ніч/день за нічним тарифом контролера.
// Кожен відрізок між точками — за значенням на його початку, не довше
// SMARTESS_MAX_STEP_MS; решта — пропуск даних.
// Погодинно (місцева година [h, h+1)): hourKWh — енергія, hourCover — скільки
// годин із цієї години покрито даними (для погодинного калібрування прогнозу).
function integratePoints_(points, from, to, nightStart, nightEnd) {
  const res = {
    kWh: 0, nightKWh: 0, dayKWh: 0, nightHours: 0, dayHours: 0, gapHours: 0,
    hourKWh: new Array(24).fill(0),
    hourCover: new Array(24).fill(0)
  };

  if (!points.length) {
    res.gapHours = (to - from) / 3600000;
    return res;
  }

  const lead = points[0].t - from.getTime();
  if (lead > SMARTESS_MAX_STEP_MS) res.gapHours += lead / 3600000;

  points.forEach((p, i) => {
    const next = i + 1 < points.length ? points[i + 1].t : to.getTime();
    const span = next - p.t;
    const dtMs = Math.min(span, SMARTESS_MAX_STEP_MS);

    if (span > SMARTESS_MAX_STEP_MS)
      res.gapHours += (span - SMARTESS_MAX_STEP_MS) / 3600000;

    const h = dtMs / 3600000;
    const kWh = p.kw * h;
    const start = new Date(p.t);
    const hour = start.getHours() + start.getMinutes() / 60;

    res.kWh += kWh;

    if (isInsideWindow(hour, nightStart, nightEnd)) {
      res.nightKWh += kWh;
      res.nightHours += h;
    } else {
      res.dayKWh += kWh;
      res.dayHours += h;
    }

    // відрізок може перетнути межу години — ділимо пропорційно
    let t = p.t;
    const end = p.t + dtMs;

    while (t < end) {
      const d = new Date(t);
      const hourEnd = new Date(d.getFullYear(), d.getMonth(), d.getDate(), d.getHours() + 1).getTime();
      const partMs = Math.min(end, hourEnd) - t;

      res.hourKWh[d.getHours()] += p.kw * partMs / 3600000;
      res.hourCover[d.getHours()] += partMs / 3600000;
      t += partMs;
    }
  });

  return res;
}

// Підсумки за [from, to) по всіх інверторах: генерація, споживання
// (усього, вночі, вдень), повнота. Кидає помилку, якщо SmartESS не відповів.
// pvHourly — генерація всіх інверторів по годинах; pvCover — покриття години
// даними (найменше серед інверторів: година повна, лише якщо повна в кожного).
function smartEssEnergy(from, to, nightStart, nightEnd) {
  const devices = smartEssDevicesCached_();

  const total = {
    pvKWh: 0,
    loadKWh: 0,
    nightKWh: 0,
    dayKWh: 0,
    nightHours: 0,
    dayHours: 0,
    pvHourly: new Array(24).fill(0),
    loadHourly: new Array(24).fill(0),
    pvCover: new Array(24).fill(devices.length ? 1 : 0),
    complete: devices.length > 0,
    gaps: []
  };

  devices.forEach(d => {
    const pv = integratePoints_(smartEssPoints_(d, SMARTESS_PV_PARAM, from, to), from, to, nightStart, nightEnd);
    const load = integratePoints_(smartEssPoints_(d, SMARTESS_LOAD_PARAM, from, to), from, to, nightStart, nightEnd);

    total.pvKWh += pv.kWh;
    total.loadKWh += load.kWh;
    total.nightKWh += load.nightKWh;
    total.dayKWh += load.dayKWh;

    for (let h = 0; h < 24; h++) {
      total.pvHourly[h] += pv.hourKWh[h];
      total.loadHourly[h] += load.hourKWh[h];
      total.pvCover[h] = Math.min(total.pvCover[h], pv.hourCover[h]);
    }

    // години — однакові для всіх інверторів, беремо найменше покриття
    total.nightHours = total.nightHours ? Math.min(total.nightHours, load.nightHours) : load.nightHours;
    total.dayHours = total.dayHours ? Math.min(total.dayHours, load.dayHours) : load.dayHours;

    const gap = Math.max(pv.gapHours, load.gapHours);

    if (gap > SMARTESS_MAX_GAP_H) {
      total.complete = false;
      total.gaps.push(d.alias + ": бракує " + gap.toFixed(1) + " год даних");
    }
  });

  return total;
}

// --------------------------------------------------
// Перевірка з'єднання (кнопка на сторінці енергоменеджера)
// Повертає лише несекретне: інвертори й назви параметрів.
// --------------------------------------------------

function testSmartEssConnection() {
  try {
    const devices = smartEssListDevices();

    const result = {
      ok: true,
      devices: devices.map(d => ({ alias: d.alias, pn: d.pn, status: d.status }))
    };

    // перевірка — завжди зі свіжим списком і зсувами годинників
    PropertiesService.getScriptProperties().deleteProperty(SMARTESS_DEVICES_PROPERTY);

    const cached = smartEssDevicesCached_();

    result.devices.forEach(d => {
      const c = cached.find(x => x.pn === d.pn);
      d.offsetH = c ? c.offsetH : 0;
    });

    // сьогоднішні підсумки (межі ночі — стандартні 23–8, лише для показу)
    const from = new Date();
    from.setHours(0, 0, 0, 0);

    const e = smartEssEnergy(from, new Date(), 23, 8);

    result.today =
      "генерація " + e.pvKWh.toFixed(2) + " кВт·год, споживання " + e.loadKWh.toFixed(2) +
      " кВт·год (ніч " + e.nightKWh.toFixed(2) + ", день " + e.dayKWh.toFixed(2) + ")" +
      (e.gaps.length ? "; " + e.gaps.join("; ") : "");

    return result;

  } catch (e) {
    return { ok: false, error: String(e.message || e) };
  }
}

// З мережі за [from, to): вдень і вночі (за нічним вікном) і погодинно, кВт·год — для ранкового звіту
// й позначки «сонце зрізане» енергоменеджера. Параметр мережі — Script Property energy_analysis_grid_param
// (як у хмарі будинку), інакше GRID_ACTIVE_POWER; «-» — інвертор мережу не віддає, повертаємо null
function smartEssGridEnergy_(from, to, nightStart, nightEnd) {
  const param = PropertiesService.getScriptProperties().getProperty("energy_analysis_grid_param") || "GRID_ACTIVE_POWER";
  if (param === "-") return null;

  let day = 0, night = 0;
  const hourKWh = new Array(24).fill(0);
  smartEssDevicesCached_().forEach(d => {
    const g = integratePoints_(smartEssPoints_(d, param, from, to).map(x => ({ t: x.t, kw: Math.max(0, x.kw) })),
      from, to, nightStart, nightEnd);
    day += g.dayKWh;
    night += g.nightKWh;
    for (let h = 0; h < 24; h++) hourKWh[h] += g.hourKWh[h];
  });
  return { dayKWh: day, nightKWh: night, hourKWh: hourKWh };
}
