// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <LittleFS.h>
#include <ArduinoJson.h>
#include <HardwareSerial.h>
#include "kwsRs485.h"
#include "measurement.h"
#include "provision.h"
#include "core.h"
#include "audio_notify.h"
#include <vector>

#define MAX485_DE 41   // ESP32-S3 через перехідник (DevKit-30: 5 / 16 / 17)
#define RXD2      39
#define TXD2      40

#define KWS_READ_INTERVAL 60000

HardwareSerial SerialRS485(1);
static uint32_t pollInterval = KWS_READ_INTERVAL;

// ---------------- RS485 direction ----------------

// Пауза між транзакціями на шині. Лічильник, що щойно відповів, ще якийсь час
// тримає свій драйвер, і запит наступному впритул губиться (таймаут 0xE2).
// До 1.1.58 паузу мимоволі давало читання devices.json між лічильниками
#define KWS_BUS_GAP_MS 100

static uint32_t kwsBusIdleTs = 0;

void kwsPreTx()
{
  uint32_t idle = millis() - kwsBusIdleTs;
  if (idle < KWS_BUS_GAP_MS) delay(KWS_BUS_GAP_MS - idle);
  digitalWrite(MAX485_DE, HIGH);
}

void kwsPostTx() { digitalWrite(MAX485_DE, LOW); }

static void kwsBusDone() { kwsBusIdleTs = millis(); }
static void kwsScanStep();   // перебір адрес — нижче, біля пошуку для провізії

// ---------------- Bus init ----------------

void initKwsBus()
{
  pinMode(MAX485_DE, OUTPUT);
  digitalWrite(MAX485_DE, LOW);
  SerialRS485.begin(9600, SERIAL_8N1, RXD2, TXD2);
  SerialRS485.setTimeout(100);
}

bool switchKws(int addr, uint8_t state)
{
  ModbusMaster node;

  node.begin(addr, SerialRS485);
  node.preTransmission(kwsPreTx);
  node.postTransmission(kwsPostTx);

  uint8_t res = node.writeSingleRegister(63, state);
  kwsBusDone();
  return (res == 0);
}

// Лічильники з devices.json. Кількість не обмежена (стелю задають слоти кешу значень,
// MAX_VALUES): лічильники зручні і як реле, напр. для термоголовок на батареях.
// Опитуємо ПО ОДНОМУ за виклик readKws(): Modbus-запит блокує цикл (~150 мс, недоступний
// лічильник — до 2 с), і з десятком лічильників підряд цикл стояв би секундами — заїкався звук,
// запізнювались реле. Список читаємо з файлу раз на період, а не на кожен лічильник:
// parseJsonArrayFromFile дорога (читання файлу + String).
#define KWS_RETRY_FAILED   60000   // мс: лічильник, що вже offline, — не частіше
#define KWS_FAILS_OFFLINE  3       // як у markFail(): стільки невдач поспіль — offline

struct KwsDevice {
  int addr;
  uint32_t keyt;
  uint32_t keyv;
  uint32_t keyp;
  uint32_t keyc;   // controls.pswitch — реле лічильника
};

struct KwsFail {
  int addr;
  uint8_t count;    // невдач поспіль
  uint32_t ts;      // millis() останньої невдачі
};

static std::vector<KwsDevice> kwsDevs;   // список поточного проходу
static size_t kwsNext = 0;              // наступний для опитування
static std::vector<KwsFail> kwsFails;    // стан зв'язку — живе між проходами

static KwsFail* kwsFailSlot(int addr)
{
  for (auto& f : kwsFails)
    if (f.addr == addr) return &f;

  kwsFails.push_back({ addr, 0, 0 });
  return &kwsFails.back();
}

// Лічильник offline за опитуванням (KWS_FAILS_OFFLINE невдач поспіль) — команди
// реле на нього не шлемо (HandleControlsCache), поки readKws() його не побачить
bool kwsOffline(int addr)
{
  for (auto& f : kwsFails)
    if (f.addr == addr) return f.count >= KWS_FAILS_OFFLINE;

  return false;
}

static void kwsLoadList()
{
  kwsDevs.clear();
  kwsNext = 0;

  parseJsonArrayFromFile("/devices.json", "devices",
    [&](const String& objJson) {

      StaticJsonDocument<1024> doc;
      if (deserializeJson(doc, objJson)) return;

      if (strcmp(doc["interface"] | "", "RS485") != 0) return;

      pollInterval = doc["pollInterval"] | KWS_READ_INTERVAL;
      int addr = atoi(doc["addr"] | "0");

      JsonObject params = doc["params"];
      if (!params) {
        debugLog(LOG_RS485, "addr=%d: no params", addr);
        return;
      }

      KwsDevice d;
      d.addr = addr;
      d.keyt = params["temp"].as<uint32_t>() | 0;
      d.keyv = params["voltage"].as<uint32_t>() | 0;
      d.keyp = params["power"].as<uint32_t>() | 0;
      d.keyc = doc["controls"]["pswitch"].as<uint32_t>() | 0;
      kwsDevs.push_back(d);
    });
}

static void kwsPollOne(const KwsDevice& d)
{
  KwsFail* fail = kwsFailSlot(d.addr);

  if (fail->count >= KWS_FAILS_OFFLINE &&
      millis() - fail->ts < KWS_RETRY_FAILED) return;

  debugLog(LOG_RS485, "addr=%d", d.addr);

  ModbusMaster node;

  node.begin(d.addr, SerialRS485);
  node.preTransmission(kwsPreTx);
  node.postTransmission(kwsPostTx);

  uint8_t res = node.readHoldingRegisters(0x00, 61);
  kwsBusDone();

  if (res == node.ku8MBSuccess) {
    float voltage = node.getResponseBuffer(14) / 100.0;
    float power   = node.getResponseBuffer(26) / 10.0;
    float temp    = node.getResponseBuffer(60);

    setValue(d.keyv, voltage);
    setValue(d.keyp, power);
    setValue(d.keyt, temp);

    // Був offline (зазвичай — немає мережі 220 В, лічильник без живлення):
    // реле могло піднятись не в заданому стані — повторити команду
    if (fail->count >= KWS_FAILS_OFFLINE)
    {
      debugLog(LOG_RS485, "addr=%d знову на зв'язку", d.addr);
      controlResend(d.keyc);
    }

    fail->count = 0;
  }
  else {
    markFail(d.keyt);
    markFail(d.keyp);
    markFail(d.keyv);

    if (fail->count < 255) fail->count++;
    fail->ts = millis();

    debugLog(LOG_RS485, "addr=%d fail res=%d", d.addr, res);
  }
}

void readKws()
{
  static uint32_t lastRun = 0;

  // Поки грає звук — шину не чіпаємо: блокування на 150 мс довше за буфер I2S (64 мс), буде клацання.
  // Звуки — секунди, опитування просто зсувається.
  if (isAudioRunning()) return;

  // Перебір адрес у майстрі — замість опитування, одна адреса за виклик
  if (kwsScanActive()) { kwsScanStep(); return; }

  // Новий прохід — раз на pollInterval: перечитуємо список (лічильники могли додати чи прибрати)
  if (kwsNext >= kwsDevs.size()) {
    if (lastRun != 0 && millis() - lastRun < pollInterval) return;
    lastRun = millis();
    debugLog(LOG_RS485, "Read KWS");
    kwsLoadList();
    return;   // файл уже коштував часу — сам лічильник наступним викликом
  }

  // Один лічильник за виклик; між ними цикл робить свою роботу (і шина має паузу)
  kwsPollOne(kwsDevs[kwsNext++]);
  if (kwsNext >= kwsDevs.size()) {
    kwsDevs.clear();
    kwsDevs.shrink_to_fit();   // між проходами пам'ять не тримаємо
  }
}

// ---------------- Пошук лічильників по всіх адресах (майстер «Додати пристрій», 1.1.98) ----------------
// Своя коротка перевірка адреси замість ModbusMaster: у бібліотеки тайм-аут 2 с — 247 адрес тривали б 8 хв.
// Тут запит 0x03 (2 регістри з 0, як scanKwsCandidates) і до KWS_SCAN_WAIT мс на відповідь — одна адреса
// за виклик readKws(), тож цикл між адресами робить свою роботу. Весь перебір — близько 45 с

#define KWS_SCAN_LAST 247   // найбільша адреса Modbus
#define KWS_SCAN_WAIT 80    // мс: відповідь 9 байтів на 9600 бод — ~10 мс, решта — запас на лічильник

static uint8_t kwsScanNext = 0;       // наступна адреса; 0 — перебір не йде
static uint8_t kwsScanChecked = 0;    // скільки адрес перевірено в останньому переборі
static uint8_t kwsScanFound = 0;

static uint16_t mbCrc16(const uint8_t* p, size_t n)
{
  uint16_t crc = 0xFFFF;
  while (n--) {
    crc ^= *p++;
    for (uint8_t i = 0; i < 8; i++) crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1;
  }
  return crc;
}

void kwsScanAllStart()
{
  kwsScanNext = 1;
  kwsScanChecked = 0;
  kwsScanFound = 0;
  debugLog(LOG_RS485, "Scan 1-%u", KWS_SCAN_LAST);
}

bool kwsScanActive() { return kwsScanNext != 0; }
uint8_t kwsScanCheckedCount() { return kwsScanChecked; }
uint8_t kwsScanFoundCount() { return kwsScanFound; }

static void kwsScanStep()
{
  if (!isProvisioningActive()) { kwsScanNext = 0; return; }   // вікно провізії скінчилось чи «Стоп»

  const uint8_t addr = kwsScanNext;
  uint8_t req[8] = { addr, 0x03, 0x00, 0x00, 0x00, 0x02, 0, 0 };
  uint16_t c = mbCrc16(req, 6);
  req[6] = c & 0xFF;
  req[7] = c >> 8;

  while (SerialRS485.available()) SerialRS485.read();   // хвости попередніх відповідей
  kwsPreTx();
  SerialRS485.write(req, sizeof(req));
  SerialRS485.flush();
  kwsPostTx();

  uint8_t resp[9];
  size_t n = 0;
  uint32_t t0 = millis();
  while (n < sizeof(resp) && millis() - t0 < KWS_SCAN_WAIT) {
    if (SerialRS485.available()) resp[n++] = SerialRS485.read();
    else delay(1);
  }
  kwsBusDone();

  bool ok = n == sizeof(resp) && resp[0] == addr && resp[1] == 0x03 && resp[2] == 4 &&
            mbCrc16(resp, 7) == (uint16_t)(resp[7] | (resp[8] << 8));
  if (ok) {
    kwsScanFound++;
    debugLog(LOG_RS485, "FOUND: %u", addr);
    enqueueKwsCandidate(addr);
  }

  kwsScanChecked = addr;
  kwsScanNext = (addr >= KWS_SCAN_LAST) ? 0 : addr + 1;
  if (!kwsScanNext) debugLog(LOG_RS485, "Scan done: %u found", kwsScanFound);
}

// ---------------- Provision scan ----------------

bool scanKwsCandidates(uint8_t addr)
{
  if (!isProvisioningActive()) return false;
  debugLog(LOG_RS485, "Scan node: %u", addr);

  ModbusMaster node;
  node.begin(addr, SerialRS485);
  node.preTransmission(kwsPreTx);
  node.postTransmission(kwsPostTx);

  uint8_t res = node.readHoldingRegisters(0x00, 2);
  kwsBusDone();

  if (res == node.ku8MBSuccess) {
    debugLog(LOG_RS485, "FOUND: %u", addr);
    enqueueKwsCandidate(addr);
    return true;
  }

  debugLog(LOG_RS485, "NOT FOUND: %u res=%d", addr, res);
  return false;
}
