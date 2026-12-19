// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef SCHEDULARAPI
#define SCHEDULARAPI
#include <Arduino.h>
#include <ArduinoJson.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
bool saveSchedulerJson(JsonVariant json);
void setupScheduarAPI();
void handleScheduler();
void writeSchedulerJson(Print& out);
void handleSchedulerList( AsyncWebServerRequest* request);
#endif
