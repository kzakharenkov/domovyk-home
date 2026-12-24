// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later

#include <Arduino.h>
#include <ArduinoJson.h>
#include "sd_manager.h"
#include "debug_log.h"
#include "drivers.h"
#include "data.h"
#include "mainsmonitor.h"   // RELAY_PIN
// ===== STORAGE =====
ValueEntry cache[MAX_VALUES];
extern int night_start;
extern int night_end;

float lat, lng;
char mdnsHostname[33] = "domovyk";
bool mdnsNameSaved = false;
uint8_t soundVolDay = 80;     // гучність сповіщень, %: 80 — як було зашито (SetGain 0.8)
uint8_t soundVolNight = 30;
char tzPosix[48] = "EET-2EEST,M3.5.0/3,M10.5.0/4";
char uiLang[3] = "uk";   // мова сповіщень, звуків і сторінок за замовчуванням (налаштування id 6: uk / en)

uint32_t hash32(const char* str)
{
  uint32_t h = 5381;

  while (*str) {
    h = ((h << 5) + h) + (uint8_t)(*str); // h * 33 + c
    str++;
  }

  return h;
}

// ===== KEY =====
uint32_t makeKey(uint32_t deviceKey, const char* paramName)
{
  uint32_t h = hash32(paramName);

  // комбінуємо deviceKey + hash(paramName)
  return deviceKey ^ (h + 0x9e3779b9 + (deviceKey << 6) + (deviceKey >> 2));
}
uint32_t getDeviceKey(uint32_t key)
{
  return key >> 8;
}

uint8_t getParam(uint32_t key)
{
  return key & 0xFF;
}



float getThresholdByKey(uint32_t key)
{
  uint8_t param = getParam(key);

  switch (param) {
    case PARAM_TEMP:    return 0.5f;
    case PARAM_VOLTAGE: return 1.0f;
    case PARAM_CURRENT: return 1.0f;
    case PARAM_POWER:   return 5.0f;
    default: return 0.1f;
  }
}

// ===== FIND / CREATE =====
ValueEntry* getOrCreateEntry(uint32_t key)
{
  // існуючий
  for (int i = 0; i < MAX_VALUES; i++) {
    if (cache[i].key == key) {
      return &cache[i];
    }
  }

  // новий
  for (int i = 0; i < MAX_VALUES; i++) {
    if (cache[i].key == 0) {
      cache[i].key = key;
      return &cache[i];
    }
  }

  // переповнення: раз на 10 хв у лог, інакше параметр мовчки пропадає
  static uint32_t lastWarn = 0;
  if (!lastWarn || millis() - lastWarn >= 600000UL) {
    lastWarn = millis() | 1;
    debugLog(LOG_CORE, "Кеш значень переповнено (%d записів): ключ %u не збережено",
             MAX_VALUES, key);
  }
  return nullptr;
}
ValueEntry* getEntry(uint32_t key)
{
  // існуючий
  for (int i = 0; i < MAX_VALUES; i++) {
    if (cache[i].key == key) {
      return &cache[i];
    }
  }


  return nullptr; //
}
// ===== SET =====


void setValue(uint32_t key, float value)
{
  ValueEntry* e = getOrCreateEntry(key);
  if (!e) return;

  float threshold = getThresholdByKey(key);

  if (!e->valid || fabs(e->value - value) >= threshold) {
    e->changes = true;
  }

  e->value = value;
  e->valid = true;
  e->online = true;
  e->failCount = 0;
  e->lastSuccessTs = millis();
}

// ===== GET =====
bool getValue(uint32_t key, float& value)
{
  for (int i = 0; i < MAX_VALUES; i++) {
    if (cache[i].key == key && cache[i].valid) {
      value = cache[i].value;
      return true;
    }
  }
  return false;
}

// ===== FAIL =====

void markFail(uint32_t key)
{
  ValueEntry* e = getOrCreateEntry(key);
  if (!e) return;

  e->failCount++;

  if (e->failCount >= 3) {

    if (e->online) {
      // 🔥 статус змінився → логувати!
      e->changes = true;
    }

    e->online = false;
    e->valid = false;
  }
}

// ===== TIMEOUT =====

void processValueTimeout(uint32_t key, uint32_t timeout)
{
  ValueEntry* ve = getEntry(key);

  if (!ve)
    return;

  if (!ve->valid)
    return;

  bool newOnline =
    (millis() - ve->lastSuccessTs) < timeout;

  if (newOnline != ve->online)
  {
    ve->online = newOnline;
    ve->changes = true;

    debugLog(
      LOG_CACHE,
      "Key=%u online=%d timeout=%u",
      key,
      newOnline,
      timeout
    );
  }
}
// ===== CLEAR =====
void clearAllCache()
{
  memset(cache, 0, sizeof(cache));
}

void clearValue(uint32_t key)
{
  ValueEntry* e = getEntry(key);
  if (e) memset(e, 0, sizeof(*e));
}

uint32_t makeDataKey(const char* interface, const char* addr)
{
  char norm[32];

  if (strcmp(interface, "ESP") == 0) {
    normalizeMac(addr, norm);
  } else {
    strcpy(norm, addr);
  }

  uint32_t h = 5381;

  while (*interface) h = ((h << 5) + h) ^ *interface++;
  h = ((h << 5) + h) ^ '#';
  char* p = norm;
  while (*p) h = ((h << 5) + h) ^ *p++;

  return h;
}

void normalizeMac(const char* in, char* out)
{
  int j = 0;
  for (int i = 0; in[i]; i++) {
    if (in[i] != ':') {
      out[j++] = toupper(in[i]);
    }
  }
  out[j] = '\0';
}

bool hasChanges()
{
  for (int i = 0; i < MAX_VALUES; i++) {
    if (cache[i].key != 0 && cache[i].changes) {
      return true;
    }
  }
  return false;
}

void clearChanges()
{
  for (int i = 0; i < MAX_VALUES; i++) {
    if (cache[i].key != 0) {
      cache[i].changes = false;
    }
  }
}

// =====================================================
// CONTROL CACHE
// =====================================================

bool setControlValue(uint32_t key, int value, bool force)
{
  ControlEntry entry;

  if (!loadControl(key, entry))
  {
    // Новий запис
    entry.key = key;
    entry.value = value;
    entry.failCount = -1;        // ще не відправлено
    entry.lastSuccessTs = 0;
  }
  else
  {
    // Якщо значення не змінилося — нічого не робимо (окрім ручної команди)
    if (entry.value == value && !force)
      return true;

    entry.value = value;
    entry.failCount = -1;        // потрібно повторно відправити
    entry.lastSuccessTs = 0;
  }

  return saveControl(entry);
}

void writeControl(Print &out, const ControlEntry &e)
{
  StaticJsonDocument<256> doc;

  doc["key"] = e.key;
  doc["value"] = e.value;
  doc["failCount"] = e.failCount;
  doc["lastSuccessTs"] = e.lastSuccessTs;

  serializeJson(doc, out);
}

bool parseControl(const String &json, ControlEntry &entry)
{
  StaticJsonDocument<256> doc;

  if (deserializeJson(doc, json))
    return false;

  entry.key = doc["key"].as<uint32_t>() | 0;
  entry.value = doc["value"] | 0;
  entry.failCount = doc["failCount"] | 0;
  entry.lastSuccessTs = doc["lastSuccessTs"].as<uint32_t>() | 0;

  return true;
}
bool saveControl(const ControlEntry &entry)
{
  if (!LittleFS.exists(CONTROL_FILE))
  {
    File f = LittleFS.open(CONTROL_FILE, FILE_WRITE);
    if (!f)
      return false;

    f.print("{\"controls\":[]}");
    f.close();
  }

  SdLock sdGuard;
  if (!sdGuard)
    return false;

  File file = LittleFS.open(CONTROL_TMP_FILE, FILE_WRITE);
  if (!file)
    return false;

  file.print("{\"controls\":[");

  bool first = true;
  bool found = false;

  bool readOk = parseJsonArrayFromFile(
    CONTROL_FILE,
    "controls",
    [&](const String & objJson)
  {
    ControlEntry e;

    if (!parseControl(objJson, e))
      return;

    // Оновлюємо існуючий запис
    if (e.key == entry.key)
    {
      e = entry;
      found = true;
    }

    if (!first)
      file.print(',');

    writeControl(file, e);

    first = false;
  });

  // Додаємо новий запис
  if (!found)
  {
    if (!first)
      file.print(',');

    writeControl(file, entry);
  }

  file.print("]}");
  file.close();

  if (!sdReplaceFile(CONTROL_TMP_FILE, CONTROL_FILE, readOk))
  {
    LittleFS.remove(CONTROL_TMP_FILE);
    return false;
  }

  return true;
}
bool loadControl(uint32_t key, ControlEntry &entry)
{
  // Якщо файл відсутній - записів немає
  if (!LittleFS.exists(CONTROL_FILE))
    return false;

  bool found = false;

  parseJsonArrayFromFile(
    CONTROL_FILE,
    "controls",
    [&](const String & objJson)
  {
    // Якщо вже знайшли - нічого більше не робимо
    if (found)
      return;

    ControlEntry e;

    if (!parseControl(objJson, e))
      return;

    if (e.key != key)
      return;

    entry = e;
    found = true;
  });

  return found;
}


// =====================================================
// GET CONTROL STATE
// =====================================================

bool getControlValue(uint32_t key, int& value)
{
  ControlEntry entry;

  if (!loadControl(key, entry))
    return false;

  value = entry.value;

  return true;
}

bool incrementControlFail(uint32_t key)
{
  ControlEntry entry;

  if (!loadControl(key, entry))
    return false;

  if (entry.failCount >= 0 && entry.failCount < 255)
    entry.failCount++;

  return saveControl(entry);
}
bool deleteControl(uint32_t key)
{
  if (!LittleFS.exists(CONTROL_FILE))
    return true;

  SdLock sdGuard;
  if (!sdGuard)
    return false;

  File file = LittleFS.open(CONTROL_TMP_FILE, FILE_WRITE);
  if (!file)
    return false;

  file.print("{\"controls\":[");

  bool first = true;

  bool readOk = parseJsonArrayFromFile(
    CONTROL_FILE,
    "controls",
    [&](const String & objJson)
  {
    ControlEntry entry;

    if (!parseControl(objJson, entry))
      return;

    // Пропускаємо запис, який потрібно видалити
    if (entry.key == key)
      return;

    if (!first)
      file.print(',');

    writeControl(file, entry);

    first = false;
  });

  file.print("]}");
  file.close();

  if (!sdReplaceFile(CONTROL_TMP_FILE, CONTROL_FILE, readOk))
  {
    LittleFS.remove(CONTROL_TMP_FILE);
    return false;
  }

  return true;
}
bool clearControlEntry(uint32_t key)
{
  return deleteControl(key);
}

//=====================================================
// Повтори недоставлених команд
//=====================================================
// Після CONTROL_FAST_RETRIES невдач команда не кидається, а переходить у
// повільний режим (failCount = CONTROL_SLOW): спроба раз на CONTROL_SLOW_INTERVAL,
// доки не буде ACK. controls.json пишемо лише при спробі, не щосекунди.
// Раніше після 5 спроб відправка зупинялась назавжди, а failCount ріс до 255
// з записом у флеш щосекунди.

constexpr int      CONTROL_FAST_RETRIES  = 5;
constexpr int      CONTROL_SLOW          = CONTROL_FAST_RETRIES + 1;
constexpr uint32_t CONTROL_SLOW_INTERVAL = 60000;

// Ключі ESP-команд у повільному режимі: вузол, що озвався (MSG_STATE), будить
// свою команду — її досилаємо одразу, а не через хвилину. Лише RAM, без запису у флеш.
constexpr uint8_t CONTROL_SLOW_SLOTS = 8;
static uint32_t slowKeys[CONTROL_SLOW_SLOTS];
static bool     slowWake[CONTROL_SLOW_SLOTS];

static int findSlowKey(uint32_t key)
{
  for (uint8_t i = 0; i < CONTROL_SLOW_SLOTS; i++)
    if (slowKeys[i] == key) return i;
  return -1;
}

static void addSlowKey(uint32_t key)
{
  if (findSlowKey(key) >= 0) return;
  int i = findSlowKey(0);
  if (i < 0) return;
  slowKeys[i] = key;
  slowWake[i] = false;
}

static void removeSlowKey(uint32_t key)
{
  int i = findSlowKey(key);
  if (i >= 0) slowKeys[i] = 0;
}

void controlNodeAlive(uint32_t key)
{
  int i = key ? findSlowKey(key) : -1;
  if (i >= 0) slowWake[i] = true;
}

// Чи пора робити наступну спробу (для REST/RS485: швидкі — щосекунди)
static bool controlRetryDue(const ControlEntry& ce, uint32_t now)
{
  if (ce.failCount <= CONTROL_FAST_RETRIES) return true;
  return (uint32_t)(now - ce.lastSuccessTs) >= CONTROL_SLOW_INTERVAL;
}

// Невдала спроба: лічильник до CONTROL_SLOW і час спроби в lastSuccessTs.
// Повертає true, якщо команда щойно перейшла в повільний режим.
static bool controlRetryFailed(ControlEntry& ce, uint32_t now)
{
  bool wasSlow = ce.failCount > CONTROL_FAST_RETRIES;

  if (ce.failCount < 0) ce.failCount = 1;
  else if (!wasSlow)    ce.failCount++;
  else                  ce.failCount = CONTROL_SLOW;   // і старі 255 з файлу

  ce.lastSuccessTs = now;
  return !wasSlow && ce.failCount > CONTROL_FAST_RETRIES;
}

// Пристрій повернувся після відключення живлення (напр. KWS без мережі 220 В):
// його реле могло піднятись у стані за замовчуванням, тож задане значення шлемо
// знову — навіть якщо до відключення його вже підтвердили
void controlResend(uint32_t key)
{
  ControlEntry entry;

  if (key == 0 || !loadControl(key, entry))
    return;

  entry.failCount = -1;        // як нова команда: HandleControlsCache відправить одразу
  entry.lastSuccessTs = 0;

  saveControl(entry);

  debugLog(LOG_CTRL, "Resend: key=%u val=%d — пристрій знову на зв'язку", key, entry.value);
}

bool acknowledgeControl(uint32_t key)
{
  ControlEntry entry;

  removeSlowKey(key);

  if (!loadControl(key, entry))
    return false;

  entry.failCount = 0;
  entry.lastSuccessTs = millis();

  return saveControl(entry);
}

// Повторна команда REST / RS485, зібрана під час обходу devices.json.
// Виконується ПІСЛЯ обходу: сам запит — до кількох секунд (Modbus-таймаут
// ~2 с, HTTP до хаба), а parseJsonArrayFromFile() тримає файловий замок. Інакше
// невдалі повтори двох реле KWS тримали замок 4,4 с щохвилини (BUG-33)
struct PendingControl {
  uint8_t  kind;          // PENDING_REST / PENDING_RS485
  uint32_t key;
  int      addr;          // RS485
  char     device[24];    // REST: ім'я пристрою хаба
};

#define PENDING_REST  1
#define PENDING_RS485 2
#define PENDING_MAX   8

#define REST_KEEPALIVE_MS (10UL * 60UL * 1000UL)   // повтор «увімкнено» для REST-керувань

static void runPendingControl(const PendingControl& p)
{
  ControlEntry ce;

  if (!loadControl(p.key, ce))
    return;

  bool ok;

  if (p.kind == PENDING_REST)
    ok = sendRemoteCommand(p.device, ce.value ? "on" : "off");
  else
    ok = switchKws(p.addr, ce.value);

  if (!ok)
  {
    bool toSlow = controlRetryFailed(ce, millis());

    saveControl(ce);

    if (p.kind == PENDING_REST)
      debugLog(LOG_CTRL, "Fail: REST dev=%s key=%u val=%d%s",
               p.device, p.key, ce.value, toSlow ? " — далі раз на хвилину" : "");
    else
      debugLog(LOG_CTRL, "Fail: RS485 addr=%d key=%u val=%d%s",
               p.addr, p.key, ce.value, toSlow ? " — далі раз на хвилину" : "");
    return;
  }

  ce.failCount = 0;
  ce.lastSuccessTs = millis();

  saveControl(ce);

  if (p.kind == PENDING_REST)
    debugLog(LOG_CTRL, "Done: REST dev=%s key=%u val=%d", p.device, p.key, ce.value);
  else
    debugLog(LOG_CTRL, "Done: RS485 addr=%d key=%u val=%d", p.addr, p.key, ce.value);
}

void HandleControlsCache()
{
  static uint32_t lastRun = 0;

  if (millis() - lastRun < 1000)
    return;

  lastRun = millis();

  PendingControl pending[PENDING_MAX];
  uint8_t pendingCount = 0;

  parseJsonArrayFromFile(
    "/devices.json",
    "devices",
    [&](const String & objJson)
  {
    StaticJsonDocument<1024> doc;

    DeserializationError err = deserializeJson(doc, objJson);
    if (err)
    {
      debugLog(LOG_CTRL, "JSON ERR: %s", err.c_str());
      return;
    }

    //-------------------------------------------------
    // Обробка timeout датчиків
    //-------------------------------------------------

    uint32_t pollInterval = doc["pollInterval"] | 0;

    if (pollInterval > 0)
    {
      uint32_t timeout = pollInterval * 3;

      JsonObject params = doc["params"];

      if (!params.isNull())
      {
        for (JsonPair kv : params)
        {
          uint32_t key = kv.value().as<uint32_t>();

          if (key != 0)
            processValueTimeout(key, timeout);
        }
      }
    }

    //-------------------------------------------------

    const char *iface = doc["interface"];

    if (!iface)
      return;

    JsonObject controls = doc["controls"];

    if (controls.isNull())
      return;

    //=================================================
    // GPIO — реле сухих контактів плати (RELAY_PIN), одразу
    //=================================================

    if (strcmp(iface, "GPIO") == 0)
    {
      // Реле плати й виходи J5/J6 (boardio.cpp, 2.3.0). Після старту — збережений стан один раз, навіть
      // синхронізований; вихід «після старту — вимкнено» — у 0 і запис теж у 0
      static bool restored = false;

      for (JsonPair kv : controls)
      {
        const char* name = kv.key().c_str();
        uint32_t key = kv.value().as<uint32_t>();
        bool relay = !strcmp(name, "relay");

        if (key == 0 || (!relay && strncmp(name, "gpio", 4) != 0))
          continue;

        ControlEntry ce;

        if (!loadControl(key, ce))
          continue;                        // запису ще немає — лишається вимкненим

        if (!restored && !relay && boardioBootOff(name) && ce.value)
        {
          ce.value = 0;
          ce.failCount = -1;
        }

        if (ce.failCount == 0 && restored)
          continue;

        if (relay) digitalWrite(RELAY_PIN, ce.value ? HIGH : LOW);
        else if (!boardioWrite(name, ce.value)) continue;   // вивід уже не вихід

        if (ce.failCount != 0)
        {
          ce.failCount = 0;
          ce.lastSuccessTs = millis();
          saveControl(ce);
          debugLog(LOG_CTRL, "Done: GPIO %s key=%u val=%d", name, key, ce.value);
        }
      }

      restored = true;
      return;
    }

    //=================================================
    // REST — лише зібрати, запит після обходу
    //=================================================

    if (strcmp(iface, "REST") == 0)
    {
      for (JsonPair kv : controls)
      {
        uint32_t key = kv.value().as<uint32_t>();

        if (key == 0 || pendingCount >= PENDING_MAX)
          continue;

        ControlEntry ce;

        if (!loadControl(key, ce))
          continue;

        // Уже синхронізовано. «Увімкнено» підтверджуємо повторно раз на REST_KEEPALIVE_MS: хаб знімає
        // ввімкнення котла сам через 10 год (BOILER_ON_TIMEOUT), а контролер вважав його ввімкненим і
        // більше не слав — котел простояв ніч вимкненим (2026-12-15). «Вимкнено» не повторюємо: інакше
        // контролер перебивав би ввімкнення з запасного Telegram-бота хаба
        if (ce.failCount == 0)
        {
          if (!ce.value || (uint32_t)(millis() - ce.lastSuccessTs) < REST_KEEPALIVE_MS)
            continue;
        }
        else if (!controlRetryDue(ce, millis()))
          continue;

        PendingControl& p = pending[pendingCount++];
        p.kind = PENDING_REST;
        p.key = key;
        p.addr = 0;
        strlcpy(p.device, kv.key().c_str(), sizeof(p.device));
      }

      return;
    }

    //=================================================
    // RS485 — лише зібрати, Modbus після обходу
    //=================================================

    if (strcmp(iface, "RS485") == 0)
    {
      uint32_t key = controls["pswitch"].as<uint32_t>() | 0;

      if (key == 0 || pendingCount >= PENDING_MAX)
        return;

      int addr = atoi(doc["addr"] | "0");

      // Лічильник без живлення (немає мережі) — не смикати Modbus щохвилини:
      // команда піде, щойно опитування readKws() знову його побачить
      if (kwsOffline(addr))
        return;

      ControlEntry ce;

      if (!loadControl(key, ce))
        return;

      // Уже синхронізовано
      if (ce.failCount == 0)
        return;

      if (!controlRetryDue(ce, millis()))
        return;

      PendingControl& p = pending[pendingCount++];
      p.kind = PENDING_RS485;
      p.key = key;
      p.addr = addr;
      p.device[0] = 0;
      return;
    }

    //=================================================
    // ESP
    //=================================================
    if (strcmp(iface, "ESP") == 0)
    {
      constexpr uint32_t ESP_ACK_TIMEOUT = 5000;

      uint8_t viaId  = doc["viaId"] | 0;
      uint8_t nodeId = doc["nodeid"] | 0;

      uint32_t keyesp =
        doc["controls"]["pswitch"].as<uint32_t>() | 0;

      if (keyesp == 0)
        return;

      ControlEntry ce;

      if (!loadControl(keyesp, ce))
        return;

      // Уже підтверджено
      if (ce.failCount == 0)
        return;

      uint32_t now = millis();

      bool shouldSend = false;

      //--------------------------------------------------
      // Перша відправка
      //--------------------------------------------------

      if (ce.failCount == -1 && ce.lastSuccessTs == 0)
      {
        shouldSend = true;
      }

      //--------------------------------------------------
      // Повільний режим: раз на CONTROL_SLOW_INTERVAL
      // або одразу, щойно вузол озвався
      //--------------------------------------------------

      else if (ce.failCount > CONTROL_FAST_RETRIES)
      {
        addSlowKey(keyesp);   // після перезавантаження контролера — знову в список

        int slot = findSlowKey(keyesp);
        bool wake = slot >= 0 && slowWake[slot];

        if (!wake &&
            (uint32_t)(now - ce.lastSuccessTs) < CONTROL_SLOW_INTERVAL)
          return;

        if (slot >= 0) slowWake[slot] = false;
        ce.failCount = CONTROL_SLOW;   // старі 255 з файлу

        debugLog(
          LOG_CTRL,
          "ESP RETRY node=%u key=%u (%s)",
          nodeId,
          keyesp,
          wake ? "вузол озвався" : "раз на хвилину");

        shouldSend = true;
      }

      //--------------------------------------------------
      // Таймаут ACK (швидкі повтори)
      //--------------------------------------------------

      else if ((uint32_t)(now - ce.lastSuccessTs) >= ESP_ACK_TIMEOUT)
      {
        if (ce.failCount == -1)
          ce.failCount = 1;
        else
          ce.failCount++;

        if (ce.failCount > CONTROL_FAST_RETRIES)
        {
          ce.failCount = CONTROL_SLOW;
          addSlowKey(keyesp);

          debugLog(
            LOG_CTRL,
            "ESP FAILED node=%u key=%u — далі раз на хвилину",
            nodeId,
            keyesp);
        }

        shouldSend = true;
      }

      if (!shouldSend)
        return;

      uint8_t mac[6];
      uint8_t lmk[16];

      if (!parseMac(doc["addr"] | "", mac))
      {
        debugLog(LOG_ESPNOW,
                 "Invalid MAC node=%u",
                 nodeId);
        return;
      }

      if (!hexToBytes(doc["lmk"] | "", lmk, 16))
      {
        debugLog(LOG_ESPNOW,
                 "Invalid LMK node=%u",
                 nodeId);
        return;
      }

      // Реле ESP-NOW-вузлів — інверсна логіка (active-low): 0 = ВКЛ, 1 = ВИКЛ.
      // Контролер скрізь оперує 1 = ВКЛ (як REST/RS485), інверсія лише тут,
      // на межі ESP-NOW. Див. BUG-9 у docs/KNOWN-BUGS.md.
      uint8_t wireValue = ce.value ? 0 : 1;

      sendENCPacket(
        mac,
        lmk,
        MSG_CMD,
        CMD_RELAY_SET,
        wireValue,
        viaId,
        nodeId);

      ce.lastSuccessTs = now;

      saveControl(ce);

      debugLog(
        LOG_CTRL,
        "ESP SEND node=%u key=%u val=%d wire=%u failCount=%d",
        nodeId,
        keyesp,
        ce.value,
        wireValue,
        ce.failCount);
    }
  });

  // файловий замок уже відпущено — тепер повільні REST / Modbus
  for (uint8_t i = 0; i < pendingCount; i++)
    runPendingControl(pending[i]);
}

uint32_t appIdHash(const char* s)
{
  uint32_t hash = 5381;

  while (*s)
  {
    hash = ((hash << 5) + hash) + (uint8_t) * s;
    s++;
  }

  return hash;
}



// Запис у settings.json кількох налаштувань за id (немає — додається з назвою й типом).
// Файл маленький (кілька записів) — читаємо цілим у 2 КБ; запис — через tmp + sdReplaceFile під SdLock.
template <typename F>
static bool updateSettingsFile(F apply)
{
  SdLock lock;
  if (!lock) return false;

  StaticJsonDocument<2048> doc;
  File f = LittleFS.open("/settings.json", FILE_READ);
  if (!f) return false;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err || doc.overflowed()) return false;

  JsonArray arr = doc["settings"];
  if (arr.isNull()) return false;
  apply(arr);
  if (doc.overflowed()) return false;

  File out = LittleFS.open("/settings_m.tmp", FILE_WRITE);
  if (!out) return false;
  serializeJsonPretty(doc, out);
  out.close();
  return sdReplaceFile("/settings_m.tmp", "/settings.json");
}

static JsonObject settingItem(JsonArray arr, int id, const char* name, const char* type)
{
  for (JsonObject o : arr)
    if ((o["id"] | 0) == id) return o;
  JsonObject item = arr.createNestedObject();
  item["id"] = id;
  item["name"] = name;
  item["type"] = type;
  return item;
}

// Ім'я mDNS (id 5) — коли startMDNS() обрав name-2… через конфлікт у мережі
bool saveMdnsName(const char* name)
{
  return updateSettingsFile([&](JsonArray arr) {
    settingItem(arr, 5, "Ім'я в мережі (адреса ім'я.local)", "text")["value"] = name;
  });
}

// Майстер першого входу: часовий пояс (id 7) і координати (id 3, 4)
bool saveLocationSettings(const char* tz, float latitude, float longitude)
{
  return updateSettingsFile([&](JsonArray arr) {
    settingItem(arr, 3, "Широта", "number")["value"] = latitude;
    settingItem(arr, 4, "Довгота", "number")["value"] = longitude;
    settingItem(arr, 7, "Часовий пояс (POSIX TZ)", "text")["value"] = tz;
  });
}

// POSIX TZ: друковані ASCII без лапок і пробілів, 3–47 символів (напр. «EET-2EEST,M3.5.0/3,M10.5.0/4»)
bool tzValid(const char* v)
{
  size_t n = strlen(v);
  if (n < 3 || n >= sizeof(tzPosix)) return false;
  for (const char* p = v; *p; p++)
    if (*p <= ' ' || *p > '~' || *p == '"' || *p == '\\') return false;
  return true;
}

void loadSettings()
{
  bool volDaySeen = false, volNightSeen = false;
  parseJsonArrayFromFile(
    "/settings.json",
    "settings",
    [&](const String & objJson)
  {
    StaticJsonDocument<1024> doc;

    if (deserializeJson(doc, objJson))
      return;

    int id =
      doc["id"] | 0;

    int value =
      doc["value"] | 0;

    switch (id)
    {
      case 1:
        night_start = value;
        break;

      case 2:
        night_end = value;
        break;

      case 3:
        lat = doc["value"] | 0.0;
        break;

      case 4:
        lng = doc["value"] | 0.0;
        break;

      case 5:   // ім'я mDNS: лише a–z, 0–9 і дефіс; порожнє чи хибне — «domovyk»
      {
        const char* v = doc["value"] | "";
        size_t n = 0;
        for (; *v && n < sizeof(mdnsHostname) - 1; v++) {
          char c = tolower((unsigned char)*v);
          if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') mdnsHostname[n++] = c;
        }
        mdnsHostname[n] = 0;
        if (!n) strcpy(mdnsHostname, "domovyk");
        mdnsNameSaved = n > 0;
      }
        break;

      case 6:   // мова: лише відомі коди, інакше — українська
      {
        const char* v = doc["value"] | "uk";
        strlcpy(uiLang, (!strcmp(v, "en")) ? "en" : "uk", sizeof(uiLang));
      }
        break;

      case 7:   // часовий пояс POSIX TZ; хибний — лишається попередній
      {
        const char* v = doc["value"] | "";
        if (tzValid(v)) strlcpy(tzPosix, v, sizeof(tzPosix));
      }
        break;

      case 8:   // гучність сповіщень, % (0 — без звуку)
        soundVolDay = constrain(value, 0, 100);
        volDaySeen = true;
        break;

      case 9:   // гучність у нічні години, %
        soundVolNight = constrain(value, 0, 100);
        volNightSeen = true;
        break;
    }
  }
  );


  debugLog(
    LOG_CORE,
    "night_start=%d night_end=%d LAT=%.6f LON=%.6f mDNS=%s",
    night_start,
    night_end, lat, lng, mdnsHostname
  );

  // Гучності з'явились у 1.1.109: у старому settings.json їх немає — дописуємо типові, щоб рядки
  // з'явились на сторінці «Налаштування»
  if (!volDaySeen || !volNightSeen)
    updateSettingsFile([&](JsonArray arr) {
      if (!volDaySeen)   settingItem(arr, 8, "Гучність сповіщень, %", "number")["value"] = soundVolDay;
      if (!volNightSeen) settingItem(arr, 9, "Гучність уночі, %", "number")["value"] = soundVolNight;
    });

  // Часовий пояс — одразу (і для часу з RTC, коли NTP недоступний)
  setenv("TZ", tzPosix, 1);
  tzset();

}
