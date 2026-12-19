// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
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
    if (!LittleFS.exists("/scheduler.json"))
    {
        out.print("{\"events\":[]}");
        return;
    }

    File file = LittleFS.open(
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

    corsAddHeaders(request, response);   // розклад показує й сторінка іншого контролера зі списку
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
                    LittleFS.remove("/scheduler.tmp");
                    f = LittleFS.open("/scheduler.tmp", FILE_WRITE);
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
                LittleFS.remove("/scheduler.tmp");
                sendCors(request, 500, "text/plain", "SAVE FAILED");
                return;
            }

            if (!sdReplaceFile("/scheduler.tmp", "/scheduler.json"))
            {
                LittleFS.remove("/scheduler.tmp");
                sendCors(request, 500, "text/plain", "RENAME FAILED");
                return;
            }

            sendCors(request, 200, "application/json", "{\"ok\":true}");
        });
}

bool saveSchedulerJson(JsonVariant json)
{
    // окремий tmp: /scheduler.tmp зайнятий веб-обробником збереження
    File f = LittleFS.open("/scheduler_c.tmp", "w");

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

// "ГГ:ХХ" → хвилина доби, -1 — немає
static int schedMinute(const char* hhmm)
{
    int h = -1, m = -1;
    if (!hhmm || sscanf(hhmm, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59)
        return -1;
    return h * 60 + m;
}

// Подія діє в цей день тижня (repeat "daily" чи day у days[])
static bool schedDayMatch(JsonObject ev, int wday)
{
    if (strcmp(ev["repeat"] | "daily", "daily") == 0)
        return true;
    for (JsonVariant v : ev["days"].as<JsonArray>())
        if (v.as<int>() == wday)
            return true;
    return false;
}

// Кінець події, хвилина доби: endTime або початок + тривалість (за модулем доби — через північ теж)
static int schedEndMinute(JsonObject ev, int startMin)
{
    if (strcmp(ev["timeMode"] | "end", "end") == 0)
        return schedMinute(ev["endTime"] | "");
    int duration = ev["durationMinutes"] | 0;
    if (duration <= 0 || startMin < 0)
        return -1;
    return (startMin + duration) % 1440;
}

// Раз на хвилину:
//  — перемикач (controlKey): по фронту — у хвилину початку startAction, у хвилину кінця endAction;
//    кінець через північ — за днем початку (учора);
//  — «Термостат: задана температура» (kind "thermo"): станом — чи зараз усередині інтервалу; діючі
//    передаються термостату цілком (переживає перезапуск і правку посеред інтервалу). Дві події однієї
//    кімнати — діє та, що почалась пізніше
void handleScheduler()
{
    static int lastMinute = -1;

    time_t now = time(nullptr);

    struct tm timeinfo;

    if (now < 1700000000 || !localtime_r(&now, &timeinfo))
        return;   // час ще не встановлено

    int currentMinute = timeinfo.tm_min;

    // already processed
    if (currentMinute == lastMinute)
        return;

    lastMinute = currentMinute;

    int nowMin = timeinfo.tm_hour * 60 + timeinfo.tm_min;
    int today = timeinfo.tm_wday;
    int yesterday = (today + 6) % 7;

    ThermoSched sched[THERMO_SCHED_SLOTS];
    int schedSince[THERMO_SCHED_SLOTS];   // момент початку відносно сьогоднішньої півночі (учора — від'ємний)
    uint8_t schedNum = 0;

    bool readOk = parseJsonArrayFromFile(
        "/scheduler.json",
        "events",
        [&](const String& objJson)
        {
            StaticJsonDocument<1024> doc;

            if (deserializeJson(doc, objJson) || doc.overflowed())
                return;

            JsonObject ev = doc.as<JsonObject>();

            if (!(ev["enabled"] | true))
                return;

            int startMin = schedMinute(ev["startTime"] | "");
            int endMin = schedEndMinute(ev, startMin);
            if (startMin < 0)
                return;

            // ===== термостат: задана температура (станом) =====
            if (strcmp(ev["kind"] | "", "thermo") == 0)
            {
                const char* appId = ev["app"] | "";
                float temp = ev["temp"] | NAN;
                if (!appId[0] || isnan(temp) || endMin < 0 || endMin == startMin)
                    return;
                temp = min(max(temp, 5.0f), 30.0f);

                int since;
                if (startMin < endMin) {
                    if (!(schedDayMatch(ev, today) && nowMin >= startMin && nowMin < endMin)) return;
                    since = startMin;
                } else if (nowMin >= startMin && schedDayMatch(ev, today)) {
                    since = startMin;
                } else if (nowMin < endMin && schedDayMatch(ev, yesterday)) {
                    since = startMin - 1440;
                } else {
                    return;
                }

                uint32_t hash = appIdHash(appId);
                for (uint8_t i = 0; i < schedNum; i++) {
                    if (sched[i].appHash != hash) continue;
                    if (since > schedSince[i]) {   // новіша подія накриває старішу
                        sched[i].set = temp;
                        sched[i].endMin = endMin;
                        schedSince[i] = since;
                    }
                    return;
                }
                if (schedNum < THERMO_SCHED_SLOTS) {
                    sched[schedNum] = { hash, temp, (int16_t)endMin };
                    schedSince[schedNum] = since;
                    schedNum++;
                }
                return;
            }

            // ===== перемикач (по фронту) =====
            uint32_t key = ev["controlKey"].as<uint32_t>() | 0;
            if (!key)
                return;

            if (nowMin == startMin && schedDayMatch(ev, today))
            {
                int action = ev["startAction"] | 0;
                setControlValue(key, action);
                debugLog(LOG_SCH, "START key=%u val=%d", key, action);
            }

            if (endMin >= 0 && nowMin == endMin &&
                schedDayMatch(ev, endMin < startMin ? yesterday : today))
            {
                int action = ev["endAction"] | 0;
                setControlValue(key, action);
                debugLog(LOG_SCH, "END key=%u val=%d", key, action);
            }
        });

    // файл не прочитався (зайнятий, немає) — лишаємо, що діяло: інакше задана з розкладу смикнеться на хвилину
    if (readOk || !LittleFS.exists("/scheduler.json"))
        thermoScheduleSet(sched, schedNum);
}
