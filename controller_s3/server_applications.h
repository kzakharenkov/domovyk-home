// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef SERVER_APPLICATIONS
#define SERVER_APPLICATIONS
#include <type_traits>
#include <esp_heap_caps.h>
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
bool writeStatusJson(Print& out);   // false — apps.json не прочитано (файли зайняті)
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
        need += len;                 // повний розмір відповіді — і тоді, коли запис уже обірвався
        return w;
    }

    size_t count = 0;
    size_t need = 0;
    bool failed = false;

private:
    Print& _out;
};

// Віддає JSON, який пише writer(Print&), потоком із буфером, виділеним одразу.
// У ядрі ESP32 3.x буфер AsyncResponseStream (cbuf на FreeRTOS ring buffer) росте на кожному
// print: новий буфер + копія старих даних — до трьох блоків розміру відповіді одночасно.
// При фрагментованому heap розширення не вдається, і запис мовчки обривається (битий JSON).
// Тому розмір беремо з попередньої відповіді (sizeHint, точний) + 512 Б, а обрізану не віддаємо — 503.
// Запас понад буфер відповіді: TCP-буфери з'єднання й решта системи (Wi-Fi, BLE) теж беруть пам'ять
#define JSON_STREAM_HEAP_MARGIN 6144
// Більше потокових відповідей одночасно не будуємо: кожна тримає буфер на весь JSON (values/list ~8 КБ),
// а перевірка пам'яті вище бачить лише свій запит — три паралельні доводили heap до сотень байтів
// і падіння в AsyncTCP (05.12, навала з'єднань на тестовому)
#define JSON_STREAM_MAX_ACTIVE  2
inline volatile uint8_t jsonStreamsActive = 0;   // лише з задачі AsyncTCP

template <typename Writer>
void sendJsonStream(AsyncWebServerRequest* request, size_t& sizeHint, Writer writer)
{
    // Немає суцільного блоку під відповідь — одразу «зайнято», нічого не виділяючи: невдалі спроби
    // виділити й наростити буфер самі дробили heap (2026-11-29, сторінки кількох пристроїв кожні 5 с)
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < sizeHint + 512 + JSON_STREAM_HEAP_MARGIN)
    {
        sendCors(request, 503, "text/plain", "LOW_MEMORY");
        return;
    }
    if (jsonStreamsActive >= JSON_STREAM_MAX_ACTIVE)
    {
        sendCors(request, 503, "text/plain", "BUSY");
        return;
    }

    AsyncResponseStream* response =
        request->beginResponseStream("application/json", sizeHint + 512);   // запас на ріст
    if (!response)   // new без винятків (nothrow_new.cpp)
    {
        sendCors(request, 503, "text/plain", "LOW_MEMORY");
        return;
    }
    jsonStreamsActive++;
    request->onDisconnect([]() { if (jsonStreamsActive) jsonStreamsActive--; });   // буфер живе до кінця з'єднання

    CheckedPrint out(*response);

    // writer, що повертає bool: false — даних немає (файли зайняті), не віддаємо неповну відповідь
    bool ok = true;
    if constexpr (std::is_same<decltype(writer(out)), bool>::value) ok = writer(out);
    else writer(out);

    if (!ok)
    {
        delete response;
        sendCors(request, 503, "text/plain", "SD_BUSY");
        return;
    }

    if (out.failed)
    {
        delete response;
        // Наступного разу — рівно повний розмір. Раніше брали ×1,5 до 16 КБ: при фрагментованому heap
        // (2026-11-29, найбільший блок ~15 КБ) кожна невдача просила ще більший суцільний блок (~21 КБ),
        // успіху вже не було, sizeHint не зменшувався, а сторінки кожні 5 с пробували знову — контролер
        // отримував лише 503 і зрештою «глух». Розмір відповіді не залежить від невдачі — він відомий точно
        sizeHint = min<size_t>(out.need, 16384);
        sendCors(request, 503, "text/plain", "LOW_MEMORY");
        return;
    }

    sizeHint = out.count;
    corsAddHeaders(request, response);   // сторінка іншого контролера зі списку може прочитати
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
