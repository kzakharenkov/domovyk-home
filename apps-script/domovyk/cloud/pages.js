// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
 function include(filename) {
      return HtmlService.createTemplateFromFile('common').getRawContent();;
    }

// Apps Script віддає сторінку у вкладеному iframe, і <meta name="viewport"> з самого HTML
// браузер не бачить — без addMetaTag телефон малює сторінку як на ПК (980 px) і все дрібне.
// Тому viewport — тут, для кожної сторінки
const VIEWPORT = 'width=device-width, initial-scale=1';

function page_(t, title, framed) {
  const out = t.evaluate()
    .setTitle(title)
    .addMetaTag('viewport', VIEWPORT);
  return framed
    ? out.setXFrameOptionsMode(HtmlService.XFrameOptionsMode.ALLOWALL)
    : out;
}

function pagesPage_(e) {

  const page = e.parameter.page || "main";
  const controllerId = e.parameter.controllerId || "";

  let t;

  switch (page) {

    case "scheduler":
      t = HtmlService.createTemplateFromFile('schedulerGoogle');
      t.controllerId = controllerId;
      return page_(t, 'Налаштування', true);

    case "settings":
      t = HtmlService.createTemplateFromFile('settingsGoogle');
      t.controllerId = controllerId;
      return page_(t, 'Налаштування', true);

    case "energy":
      t = HtmlService.createTemplateFromFile('energyGoogle');
      t.controllerId = controllerId;
      return page_(t, 'Енергоменеджер', true);

    case "store":
      t = HtmlService.createTemplateFromFile('appStoreGoogle');
      t.controllerId = controllerId;
      t.APP_URL = pagesUrl_() || ScriptApp.getService().getUrl();
      return page_(t, 'Магазин застосунків', true);

    case "assistant":
      t = HtmlService.createTemplateFromFile('assistantGoogle');
      return page_(t, 'Доступ до помічника', true);

    case "chart":
      t = HtmlService.createTemplateFromFile('chart');
      t.key = e.parameter.key || "";
      t.label = e.parameter.label || "";
      t.date = e.parameter.date || "today";
      return page_(t, 'Графік', true);

    default:
      t = HtmlService.createTemplateFromFile('indexGoogle');
  }

  t.APP_URL = pagesUrl_() || ScriptApp.getService().getUrl();

  // головна — і так тримає масштаб скриптом fixMobileScale (indexGoogle.html)
  return t.evaluate()
    .setTitle('Статус системи')
    .addMetaTag('viewport', 'width=device-width, initial-scale=1, maximum-scale=1, user-scalable=no');
}
