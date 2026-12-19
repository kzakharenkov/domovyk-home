// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef WEB_SERV
#define WEB_SERV
#include <Arduino.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>

bool startMDNS(const char* name);
void mdnsTick();                  // звірка імені в мережі й пошук інших контролерів (крок циклу)
// CORS для сторінок інших контролерів зі /controllers.json
void corsMarkDirty();
void corsAddHeaders(AsyncWebServerRequest* request, AsyncWebServerResponse* response);
void sendCors(AsyncWebServerRequest* request, int code, const String& type = String(), const String& body = String());

#define OTA_IDLE_TIMEOUT_MS  120000   // дозвіл на OTA без жодного шматка даних — скасувати
#define OTA_MIN_BLOCK        30000    // найбільший вільний блок, без якого OTA не починаємо
void otaWatchdog();                   // з loop(): скидає зависле оновлення
// Перезапуск просять з обробників веб-сервера, а виконує loop(): ESP.restart() із задачі AsyncTCP
// (поки працюють BLE і Wi-Fi) після OTA 1.1.71 зависав (BUG-36).
void requestRestart(uint32_t delayMs = 500);
void restartTick();
void setupWebServer();

void apiInfoAsync(AsyncWebServerRequest *req);
void setupOTAAsync();

void handleSaveControllers(AsyncWebServerRequest *request,
    uint8_t *data,
    size_t len,
    size_t index,
    size_t total);

void setupftp();
void setupUIauth();
bool checkUiAuth(AsyncWebServerRequest *request);
bool isForbiddenFile(const String& path);
bool isBadPath(const String& path);
bool staticGuard(AsyncWebServerRequest *request);
void setupControlApi();
void handleGetSettings(AsyncWebServerRequest *request);
void handleSaveSettings(
    AsyncWebServerRequest *request,
    uint8_t *data,
    size_t len,
    size_t index,
    size_t total);
bool isInternetAvailable();
void setupDeviceTypesApi();
void applicationSetup();
void saveApplication();
void setupRemoteControllersAPI();
void setupIconsAPI();      // набір іконок «Мої»: /api/icons ↔ /icons.json
#endif
