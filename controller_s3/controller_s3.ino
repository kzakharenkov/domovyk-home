// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <WiFi.h>
#include <NimBLEDevice.h>

#include "version.h"
#include "measurement.h"
#include "espnow_manager.h"
#include "appsolar.h"
#include "mainsmonitor.h"
#include "securityApi.h"
#include "cloudsync.h"

// Drivers
#include "drivers.h"
// Core
#include "core.h"
// Web
#include "web.h"
// Applications
#include "app.h"
#include "battmon.h"
#include "voice_out.h"

#define ERRORS_LIMIT 5

#if !defined(CONFIG_BT_ENABLED) || !defined(CONFIG_BLUEDROID_ENABLED)
#error Bluetooth is not enabled! Please run `make menuconfig` to and enable it
#endif

extern bool timeIsValid;
extern uint8_t wifi_channel;
extern bool otaAuthorized;

int error_count;

unsigned long wifiStartTime = 0;
static bool bleStarted = false;   // BLE запускається після режиму наповнення файлів (sdFillSetupMode)
const unsigned long WIFI_TIMEOUT = 15000;
OperationMode operation_mode = BOOT;

// Стек loop(): типові 8 КБ замало — LittleFS на виклик бере помітно більше стека, ніж FAT на SD-карті в main/
// (12.12 перший старт S3: corsReload → deserializeJson(File) → lfs_dir_find — спрацював «stack canary»)
SET_LOOP_TASK_STACK_SIZE(16 * 1024);

void setup() {
  initDebugLogBuffer();   // до першого debugLog(): зберегти рядки попереднього запуску
  Serial.begin(115200);

  timeIsValid = false;
  setupStatusLed();
  setupmainsdetector();

  if (!initSD()) {
    Serial.println("LittleFS не готова, стоп");
    wifiCredsFromNvs();   // мережа з NVS — щоб сторінка наповнення показала помилку сховища, а Wi-Fi не губився
    return;
  }
  recoverSdFiles();
  organizeSdFiles();

  loadDebugSettings();
  debugLog(LOG_CORE, "\n=== ESP32-S3 START ===");

  rtcInit(2, 42);   // SDA, SCL (DevKit-30: 21 / 19)

  loadSettings();
  loadSecuritySettings();
  wifiCredsFromNvs();     // чистий контролер: Wi-Fi, заданий через Improv, лежить у NVS
  heapGuardInit();        // до initNotifications(): чи це тихий рестарт
  notifyInit();           // сповіщення (з 2.2.0): кеш, тривоги з RTC, перенесення старих налаштувань
  initNotifications();
  initAudioNotify();
  initKwsBus();

  boardioSetup();         // виводи J5/J6 — до ensureSystemDevices(): він дописує їхні параметри
  ensureSystemDevices();
  clearAllCache();

  operation_mode = CONNECT_TO_WIFI;
  loopWatchStart();   // сторож головного циклу — з цього моменту
}

void loop() {
  loopWatchBeat();   // сторож циклу (debug_log.cpp): 120 с без проходу — перезапуск
  if (improvLoop()) return;   // сторінка прошивки передала нову мережу — чекаємо з'єднання
  restartTick();   // перезапуск, запитаний з веб-сервера (OTA, /api/restart)
  heapProbeMark();   // повільний крок — лише власний час кроку
  if (!wifiClientBusy) HEAP_STEP("telegramProcess", telegramProcess());
  debugLogTick();

  if (operation_mode != NORMAL_MODE) loopWatchFull();   // підключення / час / помилка Wi-Fi — свої тайм-аути

  switch (operation_mode) {

    // ---------- WIFI CONNECT ----------
    case CONNECT_TO_WIFI:
      blinkLed(500, STATUS_LED);

      if (!wifiConfigured()) {
        // Мережу ще не задано — чекаємо Improv зі сторінки «Прошити» (без перезапусків)
        blinkLed(250, ERROR_LED);
        static unsigned long hintAt = 0;
        if (millis() - hintAt > 30000) {
          hintAt = millis();
          debugLog(LOG_CORE, "[WiFi] мережу не задано — задайте на сторінці «Прошити» (Improv)");
        }
        break;
      }

      if (wifiStartTime == 0) {
        debugLog(LOG_CORE, "Connection to %s...", securityCfg.wifiSSID.c_str());
        WiFi.mode(WIFI_STA);
        WiFi.begin(securityCfg.wifiSSID.c_str(), securityCfg.wifiPassword.c_str());
        wifiStartTime = millis();
      }

      if (WiFi.status() == WL_CONNECTED) {
        debugLog(LOG_CORE, "[WiFi] Connected IP: %s", WiFi.localIP().toString().c_str());

        wifi_channel = WiFi.channel();
        debugLog(LOG_CORE, "channel: %u", wifi_channel);
        espnowInit();

        wifiStartTime = 0;
        operation_mode = SYNC_TIME;
        break;
      }

      if (millis() - wifiStartTime > WIFI_TIMEOUT) {
        debugLog(LOG_CORE, "[WiFi] Timeout");
        WiFi.disconnect(true);
        wifiStartTime = 0;
        operation_mode = WIFI_ERROR;
      }
      break;

    // ---------- SYNC TIME ----------
    case SYNC_TIME: {
      blinkLed(1000, STATUS_LED);

      if (!timeIsValid || !isTimeValid()) {
        if (isInternetAvailable()) {
          debugLog(LOG_CORE, "Internet OK, trying NTP");
          if (SyncInternetTime() < 0) {
            debugLog(LOG_CORE, "NTP server not responding");
            // можемо спробувати інший сервер або використовувати RTC
            timeIsValid = rtcLoadToSystem();
          } else {
            timeIsValid = true;
            debugLog(LOG_CORE, "NTP sync OK");
            rtcSaveFromSystem();
          }
        } else {
          debugLog(LOG_CORE, "No internet, using external RTC");
          timeIsValid = rtcLoadToSystem();
        }
      }

      HEAP_STEP("syncTime", PrintResetReason());   // NTP / RTC вище — теж сюди
      HEAP_STEP("restoreLogState", restoreLogState());
      HEAP_STEP("startMDNS", startMDNS(mdnsHostname));   // за замовчуванням domovyk.local; змінюється в налаштуваннях (id 5)
      HEAP_STEP("setupWebServer", setupWebServer());
      initVoiceOut();   // голос Клавдії через динамік контролера (порт 8125)
      HEAP_STEP("sdFillInit", sdFillInit());   // чистий контролер / нова версія — файли з релізу (O8)
      operation_mode = NORMAL_MODE;
      // Файлів немає: TLS до GitHub потребує майже всієї пам'яті — BLE лише після наповнення й перезапуску
      if (!sdFillSetupMode()) { HEAP_STEP("initBmsBle", initBmsBle()); bleStarted = true; }  // Initialization of BLE only after wifi
    } break;

    // ---------- NORMAL ----------
    case NORMAL_MODE:
      otaWatchdog();
      if (otaAuthorized) { loopWatchFull(); break; }   // OTA має свій сторож (otaWatchdog)
      heapProbe("між циклами");   // веб-сервер, Wi-Fi, BLE — поза кроками циклу

      if (sdFillSetupMode()) {             // лише наповнення файлів; після нього — перезапуск
        HEAP_STEP("sdFillTick", sdFillTick());
        HEAP_STEP("mdnsTick", mdnsTick());
        blinkLed(500, STATUS_LED);
        loopWatchFull();
        break;
      }
      if (!bleStarted) { initBmsBle(); bleStarted = true; }   // вийшли з режиму наповнення без перезапуску

      HEAP_STEP("remoteAudioLoop", remoteAudioLoop());   // звук сповіщень на інших контролерах
      HEAP_STEP("audioNotifyLoop", audioNotifyLoop());
      if (isAudioRunning()) { loopWatchHold("аудіо грає"); break; }
      HEAP_STEP("processCloudSync", processCloudSync());
      // Поки Apps Script думає над знімком, цикл іде далі; HTTPS-обміни, BMS і OTA чекають на wifiClientBusy
      if (wifiClientBusy && !cloudWaitingReply()) { loopWatchHold("wifiClientBusy (обмін з хмарою)"); break; }

      HEAP_STEP("sdFillTick", sdFillTick());   // наповнення файлів з релізу: файл за прохід
      HEAP_STEP("mdnsTick", mdnsTick());       // ім'я в мережі, пошук інших контролерів
      HEAP_STEP("notifyProcess", notifyProcess());   // сповіщення: події, ранок, повтори, черга доставки

      blinkLed(2000, STATUS_LED);
      HEAP_STEP("rtcPeriodicSync", rtcPeriodicSync());
      HEAP_STEP("cleanupOldLogs", cleanupOldLogs());
      heapReportTick();
      heapGuardTick();
      HEAP_STEP("netCheckTick", netCheckTick());   // мережа справді жива (ping роутера)

      HEAP_STEP("processCandidateQueue", processCandidateQueue());

      // Devices
      HEAP_STEP("processDsBus", processDsBus());  // Reading DS18B20
      HEAP_STEP("processAllBms", processAllBms());
      HEAP_STEP("loggerTick", loggerTick());
      HEAP_STEP("readBlePresence", readBlePresence());
      HEAP_STEP("readKws", readKws());
      HEAP_STEP("HandleControlsCache", HandleControlsCache());
      HEAP_STEP("readGPIO", readGPIO());
      HEAP_STEP("boardioLoop", boardioLoop());   // виводи J5/J6 плати
      HEAP_STEP("processRestData", processRestData());  // пакети зовнішніх REST-пристроїв

      HEAP_STEP("handlePolling", handlePolling());  // ESP polling
      HEAP_STEP("processEspNowPackets", processEspNowPackets());
      HEAP_STEP("nodeOtaLoop", nodeOtaLoop());      // OTA ESP-NOW-вузлів
      HEAP_STEP("exploreLoop", exploreLoop());      // explore: хто кого чує
      HEAP_STEP("processGoogleCommands", processGoogleCommands());
      HEAP_STEP("sendGoogleCommandAck", sendGoogleCommandAck());
      HEAP_STEP("processForecastFetch", processForecastFetch());   // прогноз Open-Meteo для енергоменеджера (хмара)
      error_count = 0;

      // Apps
      HEAP_STEP("processChargerLogic", processChargerLogic());
      HEAP_STEP("handleScheduler", handleScheduler());
      HEAP_STEP("processValueStateLogic", processValueStateLogic());
      HEAP_STEP("processTimeValuesLogic", processTimeValuesLogic());
      HEAP_STEP("processthermoStateLogic", processthermoStateLogic());
      HEAP_STEP("processsolarStateLogic", processsolarStateLogic());
      HEAP_STEP("processDetectorLogic", processDetectorLogic());
      HEAP_STEP("battMonTick", battMonTick());   // батареї датчиків: поріг, Telegram, червона батарейка
      loopWatchFull();   // сторож циклу: повний прохід

      if (WiFi.status() != WL_CONNECTED) {
        debugLog(LOG_CORE, "Connection lost");
        cloudAbort();   // обмін з хмарою, що чекав відповідь, — закрити

        if (Get_networks() == 1) {
          operation_mode = CONNECT_TO_WIFI;
        } else {
          operation_mode = WIFI_ERROR;
          debugLog(LOG_CORE, "AP is not avaliable");
        }
      }
      break;

    // ---------- ERROR ----------
    case WIFI_ERROR: {
      static unsigned long enterTime = 0;
      static bool entered = false;

      if (!entered) {
        enterTime = millis();
        entered = true;
      }

      blinkLed(250, ERROR_LED);  // ❗ незалежний таймер

      if (delayElapsed(enterTime, 5000)) {
        entered = false;
        operation_mode = CONNECT_TO_WIFI;
        error_count++;
        if (error_count > ERRORS_LIMIT) {
          error_count = 0;
          debugLog(LOG_CORE, "Due to error count");
          ESP.restart();
        }
      }
    } break;
  }
}
