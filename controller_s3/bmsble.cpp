// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <NimBLEDevice.h>
#include <ArduinoJson.h>
#include "measurement.h"
#include "core.h"
#include "drivers.h"
#include "web.h"
#include "app.h"
#include "cloudsync.h"   // wifiClientBusy

extern bool otaAuthorized;

// forward declarations (file-local)
static bool getBmsByIndex(int targetIndex, String& addr, uint32_t& key, uint32_t& tempKey);

// ===== CONFIG =====
#define BMS_SERVICE_UUID "FFE0"
#define BMS_CHAR_UUID    "FFE1"

#define BMS_READY_DELAY 300
#define BMS_TIMEOUT     5000
#define BMS_RETRY_LIMIT 3

// Після скількох поспіль-провалів повної сесії робимо повний ресет BLE-стеку
// (deinit/init) — програмна заміна ребуту ESP, який зараз єдиний рятує від
// «навічно connect fail». Див. BUG-8 у docs/KNOWN-BUGS.md.
#define BMS_NUKE_AFTER  4
// Скільки чекаємо на реальне закриття ACL після disconnect() (він асинхронний)
#define BMS_DISCONNECT_WAIT_MS 2000

#define BMS_TARGET_PERIOD 300000  // 5 хв
static uint32_t lastGlobalRead = 0;
static int BMSamount = 0;
static uint32_t pollInterval = BMS_TARGET_PERIOD;
// ===== BLE =====
static NimBLEClient* pClient = nullptr;
static NimBLERemoteCharacteristic* pChr = nullptr;

// ===== DEVICE =====
static String currentAddr;
static uint32_t currentKey = 0;
static uint32_t currentTempKey = 0;   // параметр temp (0 — у devices.json його немає)
static int bmsIndex = 0;


static BmsState state = BMS_IDLE;
static uint32_t stateTs = 0;
static uint8_t retryCount = 0;
static uint8_t consecutiveFail = 0;   // поспіль-провали повної сесії (для BMS_NUKE_AFTER)
static bool    sessionOk = false;     // поточна сесія дійшла до валідного SOC

// ===== FLAGS =====
static bool isNotified = false;
volatile bool needDisconnect = false;

// ===== DATA =====
static int battery_SOC = 0;

// ===== BUFFER =====
static uint8_t receivedBytes[320];
static int framePos = 0;
static bool hasFrame = false;
static uint8_t frameType = 0;

// ===== REQUESTS =====
static uint8_t getInfo[] = {
  0xaa, 0x55, 0x90, 0xeb, 0x96, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10
};

static uint8_t getDeviceInfo[] = {
  0xaa, 0x55, 0x90, 0xeb, 0x97, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x11
};

// ===== CRC =====
static uint8_t calcCrc(const uint8_t* data, int len)
{
  uint8_t crc = 0;
  for (int i = 0; i < len; i++) crc += data[i];
  return crc;
}

// ===== ТЕМПЕРАТУРА БАТАРЕЇ =====
// Кадр JK02 32S (SOC — байт 173): датчики батареї T1 / T2 — int16 LE у 0,1 °C,
// байти 162 / 164 (у 24S-кадрі — 130 / 132, зсув +32 як і в SOC 141 → 173).
// Непідключений датчик дає значення поза діапазоном — його не враховуємо.
// Параметр — максимум із робочих датчиків (найгарячіша точка батареї).
static bool bmsTempValid(int16_t raw)
{
  return raw > -400 && raw < 1000;
}

static void publishBatteryTemp()
{
  int16_t t1 = (int16_t)(receivedBytes[162] | (receivedBytes[163] << 8));
  int16_t t2 = (int16_t)(receivedBytes[164] | (receivedBytes[165] << 8));

  debugLog(LOG_BMS, "TEMP raw t1=%d t2=%d", t1, t2);

  if (!currentTempKey) return;

  bool v1 = bmsTempValid(t1);
  bool v2 = bmsTempValid(t2);
  if (!v1 && !v2) return;

  int16_t t = (v1 && v2) ? max(t1, t2) : (v1 ? t1 : t2);
  setValue(currentTempKey, t * 0.1f);
}

// ===== CALLBACK =====
void notifyCallback(
  NimBLERemoteCharacteristic*,
  uint8_t* data,
  size_t len,
  bool)
{
  // ===== ACK =====
  if (len >= 3 &&
      data[0] == 0xAA &&
      data[1] == 0x55 &&
      data[2] == 0x90)
  {
    isNotified = true;
    debugLog(LOG_BMS, "ACK received");
    return;
  }

  for (size_t i = 0; i < len; i++)
  {
    // start frame
    if (!hasFrame)
    {
      if (i + 4 < len &&
          data[i] == 0x55 &&
          data[i + 1] == 0xAA &&
          data[i + 2] == 0xEB &&
          data[i + 3] == 0x90)
      {
        hasFrame = true;
        framePos = 0;
        frameType = data[i + 4];

        debugLog(LOG_BMS, "FRAME START type=%02X", frameType);
      }
      else continue;
    }

    if (framePos < 300)
      receivedBytes[framePos++] = data[i];

    if (framePos == 300)
    {
      bool crcOk =
        receivedBytes[299] ==
        calcCrc(receivedBytes, 299);

      if (!crcOk)
      {
        debugLog(LOG_BMS, "CRC FAIL");
      }
      else
      {
        if (frameType == 0x02)
        {
          uint8_t soc = receivedBytes[173];

          debugLog(LOG_BMS, "SOC raw=%u", soc);

          if (soc <= 100)
          {
            battery_SOC = soc;
            setValue(currentKey, (float)battery_SOC);

            debugLog(LOG_BMS, "SOC OK=%u", battery_SOC);

            publishBatteryTemp();

            needDisconnect = true;
          }
        }
        else
        {
          debugLog(LOG_BMS, "Skip frame type=%02X", frameType);
        }
      }

      hasFrame = false;
      framePos = 0;
    }
  }
}

// ===== CONNECT =====
static bool connectBmsDevice(const String& addrStr)
{
  NimBLEAddress addr(addrStr.c_str(), BLE_ADDR_PUBLIC);

  // 🔴 звільняємо радіо: presence-скан не дає ініціювати з'єднання
  NimBLEScan* scan = NimBLEDevice::getScan();
  if (scan && scan->isScanning())
    scan->stop();

  // 🔵 один персистентний клієнт на весь час роботи — не пересоздаємо щоцикл.
  // Пересоздання race-иться з асинхронним disconnect (фантомний лінк) і
  // фрагментує heap. Див. BUG-8.
  if (!pClient)
  {
    pClient = NimBLEDevice::createClient();
    if (!pClient) {
      debugLog(LOG_BMS, "client alloc fail");
      return false;
    }
  }

  pChr = nullptr;

  // 🔵 connect
  if (!pClient->connect(addr)) {
    debugLog(LOG_BMS, "connect fail");
    return false;   // клієнт лишаємо для повторного використання
  }

  // 🔴 BMS часто тупий — треба пауза
  delay(200);

  // 🔵 service
  NimBLERemoteService* svc = pClient->getService(BMS_SERVICE_UUID);
  if (!svc) {
    debugLog(LOG_BMS, "service not found");
    pClient->disconnect();
    return false;
  }

  // 🔵 characteristic
  pChr = svc->getCharacteristic(BMS_CHAR_UUID);
  if (!pChr) {
    debugLog(LOG_BMS, "char not found");
    pClient->disconnect();
    return false;
  }

  // 🔴 перевірка notify
  if (!pChr->canNotify()) {
    debugLog(LOG_BMS, "notify not supported");
    pClient->disconnect();
    pChr = nullptr;
    return false;
  }

  // 🔵 subscribe
  if (!pChr->subscribe(true, notifyCallback)) {
    debugLog(LOG_BMS, "subscribe fail");
    pClient->disconnect();
    pChr = nullptr;
    return false;
  }

  debugLog(LOG_BMS, "Subscribed OK");

  // 🔴 даємо BMS час почати слати notify
  delay(150);

  debugLog(LOG_BMS, "Connected");

  return true;
}

// ===== MAIN LOOP =====
void processAllBms()
{
  if (otaAuthorized) return;

  switch (state)
  {
    case BMS_IDLE:
      {
        // Нову BLE-сесію не починаємо посеред обміну з хмарою: TLS на спільному радіо морить GATT-лінк (BUG-8).
        // З 2.1.10 цикл під час чекання відповіді Apps Script іде далі, тож сюди можна потрапити
        if (wifiClientBusy) return;

        if (!getBmsByIndex(bmsIndex, currentAddr, currentKey, currentTempKey)) {
          bmsIndex = 0;
          return;
        }

        bmsIndex++;

        if (!currentKey || currentAddr.isEmpty())
          return;

        uint32_t BMS_GLOBAL_INTERVAL = pollInterval;
        if (BMSamount > 0) {
          BMS_GLOBAL_INTERVAL = pollInterval / BMSamount;
        }


        if (millis() - lastGlobalRead < BMS_GLOBAL_INTERVAL)
          return;

        lastGlobalRead = millis();


        debugLog(LOG_BMS, "[BMS] reading %s", currentAddr.c_str());

        retryCount = 0;
        state = BMS_CONNECT;
        break;
      }
    case BMS_CONNECT:
      {
        // 🔴 Ядерне відновлення: якщо BMS N разів поспіль недосяжний — повний
        // ресет BLE-стеку (програмна заміна ребуту ESP). На цьому кроці стан
        // != BMS_IDLE, тож readBlePresence уже зупинив presence-скан і скине
        // свій вказівник на getScan() при наступному старті — тому deinit
        // безпечний. Див. BUG-8 у docs/KNOWN-BUGS.md.
        if (consecutiveFail >= BMS_NUKE_AFTER && !isProvisioningActive())
        {
          debugLog(LOG_BMS, "BLE stack reset (%u fails)", consecutiveFail);

          if (pClient)
          {
            NimBLEDevice::deleteClient(pClient);
            pClient = nullptr;
          }
          pChr = nullptr;

          NimBLEDevice::deinit(true);
          delay(200);
          NimBLEDevice::init("");

          consecutiveFail = 0;
        }

        // Скидаємо стан попередньої BLE-сесії
        isNotified = false;
        needDisconnect = false;
        hasFrame = false;
        framePos = 0;
        frameType = 0;
        sessionOk = false;

        if (!connectBmsDevice(currentAddr))
        {
          debugLog(LOG_BMS, "Connect FAIL");

          retryCount++;

          if (retryCount >= BMS_RETRY_LIMIT)
          {
            markFail(currentKey);
            state = BMS_DISCONNECT;
          }

          return;
        }

        debugLog(LOG_BMS, "Connected");

        stateTs = millis();
        state = BMS_WAIT_READY;
        break;
      }
    case BMS_WAIT_READY:
      {
        if (millis() - stateTs < BMS_READY_DELAY)
          return;

        state = BMS_REQ1;
        break;
      }
    case BMS_REQ1:
      {
        debugLog(LOG_BMS, "REQ1");

        isNotified = false;

        if (!pChr || !pChr->writeValue(getInfo, sizeof(getInfo), false))
        {
          debugLog(LOG_BMS, "REQ1 write FAIL");

          retryCount++;

          if (retryCount >= BMS_RETRY_LIMIT)
          {
            markFail(currentKey);
            state = BMS_DISCONNECT;
          }
          else
          {
            state = BMS_REQ1;
          }

          return;
        }

        stateTs = millis();
        state = BMS_WAIT_ACK;
        break;
      }

    case BMS_WAIT_ACK:
      {
        if (isNotified)
        {
          debugLog(LOG_BMS, "ACK OK");

          retryCount = 0;
          state = BMS_REQ2;
          return;
        }

        if (millis() - stateTs > BMS_TIMEOUT)
        {
          debugLog(LOG_BMS, "ACK TIMEOUT");

          retryCount++;

          if (retryCount >= BMS_RETRY_LIMIT)
          {
            debugLog(LOG_BMS, "ACK retry limit reached");

            markFail(currentKey);
            state = BMS_DISCONNECT;
          }
          else
          {
            state = BMS_REQ1;
          }
        }

        break;
      }

    case BMS_REQ2:
      {
        debugLog(LOG_BMS, "REQ2");

        if (!pChr || !pChr->writeValue(getDeviceInfo, sizeof(getDeviceInfo), false))
        {
          debugLog(LOG_BMS, "REQ2 write FAIL");

          retryCount++;

          if (retryCount >= BMS_RETRY_LIMIT)
          {
            markFail(currentKey);
            state = BMS_DISCONNECT;
          }
          else
          {
            state = BMS_REQ1;
          }

          return;
        }

        stateTs = millis();
        state = BMS_WAIT_DATA;
        break;
      }

    case BMS_WAIT_DATA:
      {
        if (needDisconnect)
        {
          debugLog(LOG_BMS, "DATA OK");

          // рівень сигналу BMS — поки з'єднання ще відкрите
          uint8_t mac[6];
          if (pClient && pClient->isConnected() && parseMac(currentAddr.c_str(), mac))
            linkRssi(mac, pClient->getRssi());

          retryCount = 0;
          sessionOk = true;
          state = BMS_DISCONNECT;
          return;
        }

        if (millis() - stateTs > BMS_TIMEOUT)
        {
          debugLog(LOG_BMS, "DATA TIMEOUT");

          retryCount++;

          if (retryCount >= BMS_RETRY_LIMIT)
          {
            markFail(currentKey);
            state = BMS_DISCONNECT;
          }
          else
          {
            state = BMS_REQ1;
          }
        }

        break;
      }

    case BMS_DISCONNECT:
      {
        // disconnect() асинхронний — ініціюємо і чекаємо реального закриття
        // ACL у BMS_DISCONNECT_WAIT, інакше наступний connect / deleteClient
        // ловить фантомний лінк, а BMS вважає нас підключеними ще секунди.
        if (pClient && pClient->isConnected())
          pClient->disconnect();

        pChr = nullptr;
        stateTs = millis();
        state = BMS_DISCONNECT_WAIT;
        break;
      }

    case BMS_DISCONNECT_WAIT:
      {
        if (pClient && pClient->isConnected() &&
            millis() - stateTs < BMS_DISCONNECT_WAIT_MS)
          return;

        // облік поспіль-провалів для ядерного відновлення
        if (sessionOk)
          consecutiveFail = 0;
        else if (consecutiveFail < 250)
          consecutiveFail++;

        isNotified = false;
        needDisconnect = false;
        hasFrame = false;
        framePos = 0;
        frameType = 0;

        debugLog(LOG_BMS, "Disconnected");

        state = BMS_IDLE;
        break;
      }
  }
}

// ===== INIT =====
// BMS, провізовані до появи параметра temp, мають у devices.json лише SOC.
// Дописуємо temp тим самим ключем, що дала б провізія: makeKey(devkey, "temp").
// Ключ SOC звіряємо з devkey — запис іншого походження не чіпаємо.
static void bmsAddTempParam()
{
  uint16_t reserved = cacheSlotsReserved();
  uint16_t freeSlots = reserved < MAX_VALUES ? MAX_VALUES - reserved : 0;

  SdLock sdGuard;
  if (!sdGuard) return;

  File out = LittleFS.open("/devices_tmp.json", FILE_WRITE);
  if (!out) return;

  out.print("{\"devices\":[");
  bool first = true;
  uint16_t added = 0;

  bool readOk = parseJsonArrayFromFile("/devices.json", "devices",
  [&](const String & objJson) {

    if (objJson.indexOf("\"SOC\"") < 0)
    {
      sdCopyRawObject(out, objJson, first);
      return;
    }

    StaticJsonDocument<1024> doc;
    if (deserializeJson(doc, objJson) ||
        strcmp(doc["interface"] | "", "BLE") != 0 ||
        (doc["devicetype"] | 0) != 102 ||
        doc["params"].containsKey("temp"))
    {
      sdCopyRawObject(out, objJson, first);
      return;
    }

    uint32_t devkey = doc["devkey"] | 0u;
    if (!devkey) devkey = makeDataKey("BLE", doc["addr"] | "");

    if (doc["params"]["SOC"].as<uint32_t>() != makeKey(devkey, "SOC") || added >= freeSlots)
    {
      debugLog(LOG_BMS, "BMS %s: temp не додано (%s)", doc["addr"] | "",
               added >= freeSlots ? "немає вільних слотів кешу" : "ключ SOC не збігається");
      sdCopyRawObject(out, objJson, first);
      return;
    }

    doc["params"]["temp"] = makeKey(devkey, "temp");
    added++;

    if (!first) out.print(",");
    first = false;
    serializeJson(doc, out);
  });

  out.print("]}");
  out.close();

  if (!added)
  {
    LittleFS.remove("/devices_tmp.json");
    return;
  }

  if (sdReplaceFile("/devices_tmp.json", "/devices.json", readOk))
  {
    memoryStatusInvalidate();
    debugLog(LOG_BMS, "BMS: додано параметр temp (%u)", added);
  }
}

void initBmsBle()
{
  bmsAddTempParam();
  NimBLEDevice::init("");
  debugLog(LOG_BMS, "BLE init");
}

// ===== HELPERS =====

BmsState GetBMSstate()
{
  return state;
}

static bool getBmsByIndex(int targetIndex, String& addr, uint32_t& key, uint32_t& tempKey)
{
  int currentIndex = 0;
  bool found = false;

  parseJsonArrayFromFile("/devices.json", "devices",
  [&](const String & objJson) {

    StaticJsonDocument<512> doc;
    if (deserializeJson(doc, objJson)) return;

    if (strcmp(doc["interface"] | "", "BLE") != 0) return;
    if ((doc["devicetype"] | 0) != 102) return;
    if (!doc["params"].containsKey("SOC")) return;
    pollInterval = doc["pollInterval"] | BMS_TARGET_PERIOD;

    // 🔴 РАХУЄМО ЗАВЖДИ
    if (currentIndex >= BMSamount)
      BMSamount = currentIndex + 1;

    // 🔵 ШУКАЄМО ПО ІНДЕКСУ
    if (currentIndex == targetIndex)
    {
      addr = doc["addr"].as<String>();
      key = doc["params"]["SOC"].as<uint32_t>();
      tempKey = doc["params"]["temp"] | 0u;
      found = true;
      // ❗ НЕ return тут
    }

    currentIndex++;
  });

  return found;
}
void scanBleDevices()
{
  static bool active = false;
  static NimBLEScan* pScan = nullptr;

  if (!isProvisioningActive()) {
    if (active && pScan) {
      pScan->stop();
      pScan->clearResults();
      blePresenceRestart();
    }
    active = false;
    return;
  }

  if (!active) {
    NimBLEDevice::init("");

    pScan = NimBLEDevice::getScan();
    pScan->setActiveScan(true);
    pScan->setInterval(100);
    pScan->setWindow(50);
    pScan->setMaxResults(30);   // кожен результат — об'єкт із payload у heap

    pScan->start(0, false);  // безкінечний скан

    active = true;
    debugLog(LOG_BMS, "[BLE] scan started");
  }

  // 🔍 читаємо результати
  NimBLEScanResults results = pScan->getResults();

  for (int i = 0; i < results.getCount(); i++) {

    const NimBLEAdvertisedDevice* dev = results.getDevice(i);
    if (!dev) continue;

    std::string addr = dev->getAddress().toString();
    int rssi = dev->getRSSI();

    std::string name = extractCompleteName(dev);

    if (name.empty() && dev->haveName()) {
      name = dev->getName();
    }

    if (name.empty()) {
      name = dev->getAddress().toString();
    }

    // ===== ВИЗНАЧЕННЯ ТИПУ =====
    uint8_t device_type = 0;

    // 1. по service UUID (найнадійніше) — JKBMS визначаємо за назвою нижче
    if (dev->isAdvertisingService(NimBLEUUID("FFE0"))) {
    }

    // 2. fallback по назві
    else if (!name.empty()) {
      // TODO(BUG-2, docs/KNOWN-BUGS.md): LOG_BMS — це enum (64), тут шукається
      // символ '@'. Мало бути name.find("BMS").
      if (name.find("JK") != std::string::npos ||
          name.find(LOG_BMS) != std::string::npos) {
        device_type = 102;
      }
      else if (name.find("LYWSD") != std::string::npos)  {
        device_type = 104;
      }
    }





    // ❗ якщо не впізнали — пропускаємо
    if (device_type == 0) device_type = 103;

    // ===== ДОДАЄМО =====
    uint8_t mac[6];

    debugLog(LOG_BMS, "Name %s", name.c_str());

    sscanf(addr.c_str(),
           "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
           &mac[0], &mac[1], &mac[2],
           &mac[3], &mac[4], &mac[5]);

    enqueueBleCandidate(
      mac,   // "aa:bb:cc:dd:ee:ff"
      name.c_str(),
      device_type,
      rssi
    );

  }

  pScan->clearResults(); // важливо щоб не дублювати
}

std::string extractCompleteName(const NimBLEAdvertisedDevice* dev)
{
  const std::vector<uint8_t>& payload = dev->getPayload();

  size_t len = payload.size();
  size_t i = 0;

  while (i < len) {
    uint8_t fieldLen = payload[i];
    if (fieldLen == 0) break;

    if (i + fieldLen >= len) break; // захист від виходу за межі

    uint8_t type = payload[i + 1];

    // 0x09 = Complete Local Name
    if (type == 0x09) {
      return std::string(
               (const char*)&payload[i + 2],
               fieldLen - 1
             );
    }

    i += fieldLen + 1;
  }

  return "";
}
