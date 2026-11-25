// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#ifndef SERVER_APPLICATIONS
#define SERVER_APPLICATIONS
#include <type_traits>
#include <ArduinoJson.h>
#include "web.h"
#include "debug_log.h"

typedef bool (*AppHandlerFn)(JsonObject app,Print& out,bool& first);
    
struct AppHandler {
    const char* typeId;
    AppHandlerFn fn;
};



typedef bool (*AppSettingsHandler)(
    JsonObject app,
    JsonObject settings
);

struct AppSettingHandlerEntry
{
    const char* typeId;
    AppSettingsHandler fn;
};

bool handleAppByType(
    JsonObject app,
    Print& out,
    bool& firstField);

void handleAppDisplay(AsyncWebServerRequest *request);
void setupApplicationApi();
void handleValuesList(AsyncWebServerRequest* request);
void handleCtrlList(AsyncWebServerRequest* request);
const char* paramToName(const char* param);
void handleAppStatus(AsyncWebServerRequest *request);
void handleCacheDump(AsyncWebServerRequest *request);
void handleCtrlCacheDump(AsyncWebServerRequest *request);
void handleAppsHistory(AsyncWebServerRequest *request);
bool writeStatusJson(Print& out);   // false — apps.json не прочитано (SD зайнята)
void writeValuesJson(Print& out);
void writeControlsJson(Print& out);

 void writeCommonFields(
    JsonObject app,
    Print& out,
    bool& first);

// Журнал довгих обробників API. Задача async_tcp має віддавати керування швидше
// за 5 с (сторожовий таймер, інакше рестарт), тож усе довше за 1 с пишемо в debug-лог.
class ApiTimer
{
public:
    explicit ApiTimer(const char* name) : _name(name), _t0(millis()) {}

    ~ApiTimer()
    {
        uint32_t dt = millis() - _t0;
        if (dt > 1000)
            debugLog(LOG_CORE, "[WEB] %s: %u мс", _name, (unsigned)dt);
    }

private:
    const char* _name;
    uint32_t _t0;
};

// Print-обгортка: рахує байти й помічає обрізаний запис
class CheckedPrint : public Print
{
public:
    explicit CheckedPrint(Print& out) : _out(out) {}

    size_t write(uint8_t c) override { return write(&c, 1); }

    size_t write(const uint8_t* buf, size_t len) override
    {
        size_t w = _out.write(buf, len);
        if (w < len) failed = true;
        count += w;
        return w;
    }

    size_t count = 0;
    bool failed = false;

private:
    Print& _out;
};

// Віддає JSON, який пише writer(Print&), потоком із буфером, виділеним одразу.
// У ядрі ESP32 3.x буфер AsyncResponseStream (cbuf на FreeRTOS ring buffer) росте на кожному
// print: новий буфер + копія старих даних — до трьох блоків розміру відповіді одночасно.
// При фрагментованому heap розширення не вдається, і запис мовчки обривається (битий JSON).
// Тому розмір беремо з попередньої відповіді (sizeHint) із запасом, а обрізану не віддаємо — 503.
template <typename Writer>
void sendJsonStream(AsyncWebServerRequest* request, size_t& sizeHint, Writer writer)
{
    AsyncResponseStream* response =
        request->beginResponseStream("application/json", sizeHint + sizeHint / 4 + 512);   // запас на ріст

    CheckedPrint out(*response);

    // writer, що повертає bool: false — даних немає (SD зайнята), не віддаємо неповну відповідь
    bool ok = true;
    if constexpr (std::is_same<decltype(writer(out)), bool>::value) ok = writer(out);
    else writer(out);

    if (!ok)
    {
        delete response;
        request->send(503, "text/plain", "SD_BUSY");
        return;
    }

    if (out.failed)
    {
        delete response;
        // наступного разу — з запасом, бо повного розміру ми не знаємо
        sizeHint = min<size_t>(max(sizeHint, out.count) * 3 / 2, 16384);
        request->send(503, "text/plain", "LOW_MEMORY");
        return;
    }

    sizeHint = out.count;
    request->send(response);
}

inline void jsonField(Print& out, bool& first, const char* name)
{
    if (!first)
        out.print(",");

    first = false;

    out.print("\"");
    out.print(name);
    out.print("\":");
}

inline void jsonString(Print& out, bool& first, const char* name, const char* value)
{
    jsonField(out, first, name);

    out.print("\"");
    out.print(value ? value : "");
    out.print("\"");
}

inline void jsonUInt(Print& out, bool& first, const char* name, uint32_t value)
{
    jsonField(out, first, name);
    out.print(value);
}

inline void jsonFloat(Print& out, bool& first, const char* name, float value, uint8_t digits = 2)
{
    jsonField(out, first, name);
    out.print(value, digits);
}

inline void jsonBool(Print& out, bool& first, const char* name, bool value)
{
    jsonField(out, first, name);
    out.print(value ? "true" : "false");
}
                            
#endif
