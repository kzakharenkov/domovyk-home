// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// ============================================================
// Мова сторінок хмари (UA / EN) — та сама схема, що на контролері (WebPages/i18n.js):
// ключ перекладу — сам український текст. Словники вбудовує збирач пакета
// (tools/publish/build_cloud_bundle.py → I18N_DICTS_, I18N_CHAT_): словник контролера
// WebPages/i18n/en.json + рядки хмари cloud/i18n-en.json. Клієнт — cloud/i18n.html.
//
// Мова: вибір у цьому браузері (localStorage сторінки) → мова контролера зі знімка стану
// (поле lang, прошивка з 1.1.96) → uk. Українською словник не передається взагалі.
// ============================================================

const I18N_LANGS_ = ["uk", "en"];

// Сторінки власника: мова й словник одним викликом (через api оболонки)
function i18nInit(stored) {
  const lang = I18N_LANGS_.indexOf(stored) >= 0 ? stored : i18nDefaultLang_();
  return { lang: lang, dict: lang === "uk" ? null : i18nDict_(lang) };
}

function i18nDefaultLang_() {
  try {
    const list = JSON.parse(PropertiesService.getScriptProperties().getProperty("last_status") || "[]");
    const c = list.find(x => x && I18N_LANGS_.indexOf(x.lang) >= 0);
    return c ? c.lang : "uk";
  } catch (e) {
    return "uk";
  }
}

function i18nDict_(lang) {
  return (typeof I18N_DICTS_ !== "undefined" && I18N_DICTS_[lang]) || null;
}

// Чат відкривають люди без прав власника — api оболонки їм словника не віддасть.
// Тому чату словник (лише його рядки) і мова за замовчуванням вкладаються в саму сторінку.
// Скісні риски екрановано: HtmlService вирізає з виводу все після подвійної (WORK-RULES §6)
function i18nInlineForChat_() {
  const data = {
    lang: i18nDefaultLang_(),
    dicts: { en: (typeof I18N_CHAT_ !== "undefined" && I18N_CHAT_.en) || null }
  };
  return JSON.stringify(data).split("/").join("\\/").split("<").join("\\u003c");
}
