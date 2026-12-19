// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// Сторінка чату-помічника: GET /exec?k=<особистий ключ>.
// Розгортання анонімне (його ж використовує контролер), тож без дійсного ключа
// сторінка не віддається. Ключі видає власник на сторінці «Доступ» приватного інтерфейсу.

function chatPage_(e) {
  // адреса для посилань — з властивостей (deploy.js), див. controllerUrl_()
  const key = (e && e.parameter && e.parameter.k) || '';
  const who = asstWho_(key);

  if (!who) {
    return HtmlService.createHtmlOutput(
      '<meta name="viewport" content="width=device-width, initial-scale=1">' +
      '<div style="font:16px/1.5 system-ui,sans-serif;padding:24px;max-width:420px;margin:auto">' +
      '<h2>🏠 Будинок</h2><p>Посилання недійсне або доступ відкликано.</p>' +
      '<p>Попросіть у власника будинку нове посилання.</p></div>')
      .setTitle('Будинок');
  }

  const t = HtmlService.createTemplateFromFile('chat');
  t.key = key;
  t.who = who;
  t.I18N = i18nInlineForChat_();   // мова й словник чату (cloud/i18n.js)

  return t.evaluate()
    .setTitle('Будинок — помічник')
    .setFaviconUrl(DOMOVYK_ICON_URL)
    .addMetaTag('viewport', 'width=device-width, initial-scale=1, maximum-scale=1')
    .addMetaTag('mobile-web-app-capable', 'yes')
    .addMetaTag('apple-mobile-web-app-capable', 'yes');
}
