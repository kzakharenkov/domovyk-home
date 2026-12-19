// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// Застарілі елементи cloud_status — прибираються при першому ж записі статусів:
// cloud_test — від налагодження; thunderstorm — найперший id «Грози» (без
// контролера), що лишався другою хмаринкою в шапці дешборда.
const OBSOLETE_CLOUD_STATUS_IDS = ["cloud_test", "thunderstorm"];

function getCloudStatus() {
  const props = PropertiesService.getScriptProperties();

  const json = props.getProperty("cloud_status");

  if (!json)
    return [];

  try {
    const status = JSON.parse(json);

    return Array.isArray(status) ? status : [];

  } catch (e) {
    console.error("getCloudStatus JSON error: " + e);
    return [];
  }
}

function addCloudStatusItem(item) {
  const props = PropertiesService.getScriptProperties();

  const json = props.getProperty("cloud_status");

  let status = [];

  if (json) {
    try {
      const parsed = JSON.parse(json);

      if (Array.isArray(parsed))
        status = parsed;

    } catch (e) {
      console.error("addCloudStatusItem JSON error: " + e);
    }
  }

  if (!item || !item.id) {
    throw new Error("Cloud status item must have id");
  }

  status = status.filter(x => !OBSOLETE_CLOUD_STATUS_IDS.includes(x.id));

  const index = status.findIndex(
    x => x.id === item.id
  );

  if (index >= 0) {
    // Оновлюємо існуючий
    status[index] = {
      ...status[index],
      ...item
    };
  } else {
    // Додаємо новий
    status.push(item);
  }

  props.setProperty(
    "cloud_status",
    JSON.stringify(status)
  );

  return status;
}

function removeCloudStatusItem(id) {
  const props = PropertiesService.getScriptProperties();

  const json = props.getProperty("cloud_status");

  if (!json)
    return [];

  let status;

  try {
    status = JSON.parse(json);
  } catch (e) {
    console.error("removeCloudStatusItem JSON error: " + e);
    return [];
  }

  if (!Array.isArray(status))
    return [];

  status = status.filter(
    item => item.id !== id
  );

  props.setProperty(
    "cloud_status",
    JSON.stringify(status)
  );

  return status;
}