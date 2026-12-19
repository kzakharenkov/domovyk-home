// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// Файли з флешу у відповідь на HTTP — по одному за раз (черга), див. web_static.cpp
#pragma once
#include <Arduino.h>
#include <ESPAsyncWebServer.h>

// Віддати файл через чергу. sdPath — шлях у файловій системі ("/web/index.html", "/devices.json").
// cacheable: ETag (розмір + час зміни) і "Cache-Control: no-cache" — браузер щоразу коротко питає,
// а незмінений файл отримує 304 без відкриття. false — без заголовків кешу (відповіді API).
// false у відповідь — файлу немає, відповідь не надіслано (викликач шле свою заглушку)
bool sendSdFile(AsyncWebServerRequest* request, const String& sdPath, const char* contentType,
                bool cacheable = false);

// Обробник статики сайту: тека /web як корінь (замість serveStatic)
AsyncWebHandler* newWebStaticHandler();

// Захист від виснаження heap: реєструвати ПЕРШИМ — тоді при нестачі пам'яті будь-який запит одразу 503
AsyncWebHandler* newLowMemGuardHandler();

// Стан черги для /api/system/memory: скільки чекають, скільки не дочекалися (503)
void webStaticJson(Print& out, bool& first);
