// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// Батареї бездротових датчиків — див. battmon.h
#include <Arduino.h>
#include <ArduinoJson.h>
#include <vector>
#include "battmon.h"
#include "core.h"

#define BATT_CHECK_MS   60000UL                    // як часто дивимось у кеш значень
#define BATT_ALERT_MS   (24UL * 3600UL * 1000UL)   // повтор повідомлення — не частіше
#define BATT_HYST_V     0.10f                      // «замінили»: вище порогу на стільки

struct BattDev {
  uint32_t key;        // ключ кешу параметра val1
  float thr;           // поріг заміни, В
  char name[32];
  uint32_t alertTs;    // коли надіслали повідомлення; 0 — не надсилали (або батарею замінили)
  bool low;
};

static std::vector<BattDev> battDevs;
static bool battDirty = true;
static uint8_t battLow = 0;

void battMonInvalidate() { battDirty = true; }
uint8_t battMonLowCount() { return battLow; }

// Список — поелементно з devices.json (CLAUDE.md §4.2), лише пристрої з порогом.
// Час останнього повідомлення переносимо за ключем, щоб перечитування не будило повтор
static void battLoad()
{
  std::vector<BattDev> old;
  old.swap(battDevs);

  parseJsonArrayFromFile("/devices.json", "devices",
    [&](const String& objJson) {
      StaticJsonDocument<1024> doc;
      if (deserializeJson(doc, objJson)) return;

      float thr = doc["battThr"] | 0.0f;
      uint32_t key = doc["params"]["val1"] | 0u;
      if (thr <= 0 || !key) return;

      BattDev d = {};
      d.key = key;
      d.thr = thr;
      strlcpy(d.name, doc["name"] | (doc["id"] | "?"), sizeof(d.name));
      for (const BattDev& o : old)
        if (o.key == key) { d.alertTs = o.alertTs; d.low = o.low; }
      battDevs.push_back(d);
    });
}

static void battAlert(const BattDev& d, float v)
{
  char volt[8], thr[8];
  snprintf(volt, sizeof(volt), "%.2f", v);
  snprintf(thr, sizeof(thr), "%.2f", d.thr);
  String text;
  if (strcmp(uiLang, "en") == 0) {
    text = String("🔋 ") + d.name + ": battery " + volt + " V (threshold " + thr + " V). Replace the batteries.";
  } else {
    // українською — кома в числах
    for (char* p = volt; *p; p++) if (*p == '.') *p = ',';
    for (char* p = thr; *p; p++) if (*p == '.') *p = ',';
    text = String("🔋 ") + d.name + ": батарея " + volt + " В (поріг " + thr + " В). Замініть батарейки.";
  }
  notifySystem("sys:batt", true, d.name, text);   // канали — сповіщення «Батарея датчика» (з 2.2.0)
  debugLog(LOG_CORE, "Батарея %s: %.2f В < %.2f В", d.name, v, d.thr);
}

void battMonTick()
{
  static uint32_t lastCheck = 0;
  if (!battDirty && lastCheck != 0 && millis() - lastCheck < BATT_CHECK_MS) return;

  if (battDirty) {
    battDirty = false;
    battLoad();
  }
  lastCheck = millis();

  uint8_t low = 0;
  for (BattDev& d : battDevs) {
    ValueEntry* ve = getEntry(d.key);
    if (!ve || !ve->valid || ve->value < 0.5f) continue;   // ще не було пакета з напругою
    float v = ve->value;

    if (v < d.thr) {
      d.low = true;
      low++;
      if (d.alertTs == 0 || millis() - d.alertTs >= BATT_ALERT_MS) {
        battAlert(d, v);
        d.alertTs = millis() | 1;   // 0 зарезервовано під «не надсилали»
      }
    } else if (v >= d.thr + BATT_HYST_V) {
      d.low = false;
      d.alertTs = 0;   // батарею замінили — наступне падіння повідомимо одразу
    } else if (d.low) {
      low++;           // між порогом і порогом + гістерезис — ще «низька»
    }
  }
  battLow = low;
}
