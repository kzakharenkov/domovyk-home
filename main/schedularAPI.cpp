// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#include <Arduino.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>

#include "measurement.h"
#include "core.h"
#include "drivers.h"
#include "web.h"
#include "app.h"

extern AsyncWebServer server;


void writeSchedulerJson(Print& out)
{
    if (!SD.exists("/scheduler.json"))
    {
        out.print("{\"events\":[]}");
        return;
    }

    File file = SD.open(
        "/scheduler.json",
        FILE_READ);

    if (!file)
    {
        out.print("{\"events\":[]}");
        return;
    }

    while (file.available())
{
    out.write(file.read());
}

    file.close();
}

void handleSchedulerList(
    AsyncWebServerRequest* request)
{
    AsyncResponseStream* response =
        request->beginResponseStream(
            "application/json");

    writeSchedulerJson(*response);

    request->send(response);
}

void setupScheduarAPI()
{
  server.on(
    "/api/scheduler/list",
    HTTP_GET,
    handleSchedulerList);

    // Тіло запиту пишемо потоково прямо у файл — без великого JSON-документа
    // на стеку задачі AsyncTCP (був StaticJsonDocument<8192>).
    server.on("/api/scheduler/save", HTTP_POST,
        [](AsyncWebServerRequest* request) {},
        NULL,

        [](AsyncWebServerRequest* request,
            uint8_t* data,
            size_t len,
            size_t index,
            size_t total)
        {
            static File f;
            static bool failed;

            if (index == 0)
            {
                failed = (total < 2);

                if (!failed)
                {
                    SD.remove("/scheduler.tmp");
                    f = SD.open("/scheduler.tmp", FILE_WRITE);
                    if (!f)
                        failed = true;
                }
            }

            if (!failed && f && len)
            {
                if (f.write(data, len) != len)
                    failed = true;
            }

            if (index + len != total)
                return;

            if (f)
                f.close();

            if (failed)
            {
                SD.remove("/scheduler.tmp");
                request->send(500, "text/plain", "SAVE FAILED");
                return;
            }

            if (!sdReplaceFile("/scheduler.tmp", "/scheduler.json"))
            {
                SD.remove("/scheduler.tmp");
                request->send(500, "text/plain", "RENAME FAILED");
                return;
            }

            request->send(200, "application/json", "{\"ok\":true}");
        });
}

bool saveSchedulerJson(JsonVariant json)
{
    // окремий tmp: /scheduler.tmp зайнятий веб-обробником збереження
    File f = SD.open("/scheduler_c.tmp", "w");

    if (!f)
    {
        debugLog(LOG_SCH, "Failed open %s", "/scheduler.json");
        return false;
    }

    serializeJsonPretty(json, f);

    f.close();

    if (!sdReplaceFile("/scheduler_c.tmp", "/scheduler.json"))
        return false;

    return true;
}

void handleScheduler()
{
    static int lastMinute = -1;

    time_t now = time(nullptr);

    struct tm timeinfo;

    if (!localtime_r(&now, &timeinfo))
        return;

    int currentMinute = timeinfo.tm_min;

    // already processed
    if (currentMinute == lastMinute)
        return;

    lastMinute = currentMinute;

    int currentHour = timeinfo.tm_hour;
    int currentWeekDay = timeinfo.tm_wday;

    char currentTime[6];

    snprintf(currentTime,
        sizeof(currentTime),
        "%02d:%02d",
        currentHour,
        currentMinute);

    parseJsonArrayFromFile(
        "/scheduler.json",
        "events",
        [&](const String& objJson)
        {
            StaticJsonDocument<1024> doc;

            if (deserializeJson(doc, objJson))
                return;

            // ===== enabled =====
            bool enabled = doc["enabled"] | true;

            if (!enabled)
                return;


            // ===== repeat =====
            String repeat = doc["repeat"] | "daily";

            bool dayMatch = false;

            if (repeat == "daily")
            {
                dayMatch = true;
            }
            else
            {
                JsonArray days = doc["days"];

                for (JsonVariant v : days)
                {
                    if (v.as<int>() == currentWeekDay)
                    {
                        dayMatch = true;
                        break;
                    }
                }
            }

            if (!dayMatch)
                return;

            // ===== start =====
            const char* startTime =
                doc["startTime"] | "";

            if (strcmp(startTime, currentTime) == 0)
            {
                uint32_t key =
                    doc["controlKey"].as<uint32_t>() | 0;

                int action =
                    doc["startAction"] | 0;

                if (key)
                {
                    setControlValue(key, action);

                    debugLog(LOG_SCH,
                        "START key=%u val=%d",
                        key,
                        action);
                }
            }

            // ===== end =====
            String timeMode =
                doc["timeMode"] | "end";

            bool endMatch = false;

            if (timeMode == "end")
            {
                const char* endTime =
                    doc["endTime"] | "";

                if (strcmp(endTime, currentTime) == 0)
                {
                    endMatch = true;
                }
            }
            else
            {
                // duration mode
                const char* startTime =
                    doc["startTime"] | "";

                int duration =
                    doc["durationMinutes"] | 0;

                int sh = 0;
                int sm = 0;

                sscanf(startTime, "%d:%d", &sh, &sm);

                int total =
                    sh * 60 +
                    sm +
                    duration;

                int eh = total / 60;
                int em = total % 60;

                char endBuf[6];

                snprintf(endBuf,
                    sizeof(endBuf),
                    "%02d:%02d",
                    eh,
                    em);

                if (strcmp(endBuf, currentTime) == 0)
                {
                    endMatch = true;
                }
            }

            if (endMatch)
            {
                uint32_t key =
                    doc["controlKey"].as<uint32_t>() | 0;

                int action =
                    doc["endAction"] | 0;

                if (key)
                {
                    setControlValue(key, action);

                    debugLog(LOG_SCH,
                        "END key=%u val=%d",
                        key,
                        action);
                }
            }
        });
}
