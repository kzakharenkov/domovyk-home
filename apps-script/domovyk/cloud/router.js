// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// ============================================================
// Допоміжне для входів, які тримає оболонка (shell/shell.js):
// адреси двох розгортань і ключ контролера.
//
// Розгортань два (користувач створює вручну за підказками майстра):
//   для контролера — «Усі» (без входу): doPost і сторінка чату за ?k=;
//   для сторінок   — «Лише я» (вхід Google): сторінки доступу здалеку.
// Адреси вставляє майстер у властивості — ScriptApp.getService().getUrl()
// при двох розгортаннях неоднозначний.
// ============================================================

const DEPLOY_PROPS = {
  controllerId: "deploy_controller_id",   // id розгортання для контролера
  pagesId:      "deploy_pages_id"         // id розгортання для сторінок
};

function deploymentUrl_(propKey) {
  const id = PropertiesService.getScriptProperties().getProperty(propKey);
  return id ? "https://script.google.com/macros/s/" + id + "/exec" : "";
}

function controllerUrl_() { return deploymentUrl_(DEPLOY_PROPS.controllerId); }
function pagesUrl_()      { return deploymentUrl_(DEPLOY_PROPS.pagesId); }

// Ключ контролера: майстер генерує, у властивостях — лише SHA-256; контролер додає ?ck=<ключ>.
// Поки ключ не задано — приймаємо без нього (старі контролери).
const CONTROLLER_KEY_HASH_PROP = "controller_key_sha256";

function sha256Hex_(s) {
  return Utilities.computeDigest(Utilities.DigestAlgorithm.SHA_256, s, Utilities.Charset.UTF_8)
    .map(b => ((b + 256) % 256).toString(16).padStart(2, "0")).join("");
}

function controllerKeyOk_(e) {
  const want = PropertiesService.getScriptProperties().getProperty(CONTROLLER_KEY_HASH_PROP);
  if (!want) return true;
  const got = (e && e.parameter && e.parameter.ck) || "";
  return got.length > 0 && sha256Hex_(got) === want;
}
