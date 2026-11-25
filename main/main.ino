// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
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

#define ERRORS_LIMIT 5

#if !defined(CONFIG_BT_ENABLED) || !defined(CONFIG_BLUEDROID_ENABLED)
#error Bluetooth is not enabled! Please run `make menuconfig` to and enable it
#endif

extern bool timeIsValid;
extern uint8_t wifi_channel;
extern bool otaAuthorized;

int error_count;

unsigned long wifiStartTime = 0;
const unsigned long WIFI_TIMEOUT = 15000;
OperationMode operation_mode = BOOT;

void setup() {
  initDebugLogBuffer();   // до першого debugLog(): зберегти рядки попереднього запуску
  Serial.begin(115200);

  timeIsValid = false;
  setupStatusLed();
  setupmainsdetector();

  if (!initSD()) {
    Serial.println("SD не готова, стоп");
    return;
  }
  recoverSdFiles();
  organizeSdFiles();

  loadDebugSettings();
  debugLog(LOG_CORE, "\n=== ESP32 START ===");

  rtcInit(21, 19);

  loadSettings();
  loadSecuritySettings();
  heapGuardInit();        // до initNotifications(): чи це тихий рестарт
  initNotifications();
  initAudioNotify();
  initKwsBus();

  ensureSystemDevices();
  clearAllCache();

  operation_mode = CONNECT_TO_WIFI;
}

void loop() {
  restartTick();   // перезапуск, запитаний з веб-сервера (OTA, /api/restart)
  if (!wifiClientBusy) telegramProcess();
  debugLogTick();

  switch (operation_mode) {

    // ---------- WIFI CONNECT ----------
    case CONNECT_TO_WIFI:
      blinkLed(500, STATUS_LED);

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

      PrintResetReason();
      restoreLogState();
      startMDNS(mdnsHostname);   // за замовчуванням domovyk.local; змінюється в налаштуваннях (id 5)
      setupWebServer();
      operation_mode = NORMAL_MODE;
      initBmsBle();  // Initialization of BLE only after wifi
    } break;

    // ---------- NORMAL ----------
    case NORMAL_MODE:
      otaWatchdog();
      if (otaAuthorized) break;
      heapProbe("між циклами");   // веб-сервер, Wi-Fi, BLE — поза кроками циклу

      HEAP_STEP("audioNotifyLoop", audioNotifyLoop());
      if (isAudioRunning()) break;
      HEAP_STEP("processCloudSync", processCloudSync());
      if (wifiClientBusy) break;

      HEAP_STEP("processNotifications", processNotifications());

      blinkLed(2000, STATUS_LED);
      HEAP_STEP("rtcPeriodicSync", rtcPeriodicSync());
      HEAP_STEP("cleanupOldLogs", cleanupOldLogs());
      heapReportTick();
      heapGuardTick();

      HEAP_STEP("processCandidateQueue", processCandidateQueue());

      // Devices
      HEAP_STEP("processDsBus", processDsBus());  // Reading DS18B20
      HEAP_STEP("processAllBms", processAllBms());
      HEAP_STEP("loggerTick", loggerTick());
      HEAP_STEP("readBlePresence", readBlePresence());
      HEAP_STEP("readKws", readKws());
      HEAP_STEP("HandleControlsCache", HandleControlsCache());
      HEAP_STEP("readGPIO", readGPIO());
      HEAP_STEP("processRestData", processRestData());  // пакети зовнішніх REST-пристроїв

      HEAP_STEP("handlePolling", handlePolling());  // ESP polling
      HEAP_STEP("processEspNowPackets", processEspNowPackets());
      HEAP_STEP("nodeOtaLoop", nodeOtaLoop());      // OTA ESP-NOW-вузлів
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

      if (WiFi.status() != WL_CONNECTED) {
        debugLog(LOG_CORE, "Connection lost");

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
