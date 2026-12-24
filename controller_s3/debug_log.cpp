// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <ArduinoJson.h>
#include "debug_log.h"
#include "sd_manager.h"
#include "time_manager.h"
#include <stdarg.h>
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_task_wdt.h"
#include <vector>
#include <algorithm>

#define DEBUG_LOG_FILE "/logs/debug.csv"
#define DEBUG_LOG_MAX_SIZE (512 * 1024)  // S3: флеш ~7,9 МБ, з них ~5,2 — сторінки й звуки (бюджет логів ~2 МБ)

#define DEBUG_LOG_BUF_SIZE 2048     // RTC-буфер рядків логу
#define DEBUG_LOG_FLUSH_MS 30000    // скидання у флеш не рідше
#define DEBUG_LOG_LINE_MAX 240

constexpr uint32_t LOG_BUF_MAGIC = 0x4C4F4731;  // "LOG1"

// Буфер у RTC-пам'яті (поза heap): переживає креш, WDT і ESP.restart(),
// тому рядки перед рестартом не губляться. Губиться лише при знеструмленні.
struct RtcLogBuf
{
    uint32_t magic;
    uint16_t len;
    uint16_t dropped;   // рядків відкинуто через повний буфер
    char     data[DEBUG_LOG_BUF_SIZE];
};

static RTC_NOINIT_ATTR RtcLogBuf rtcLog;

// Хто не скинув Task WDT: пишемо з ISR сторожа в RTC-пам'ять (до паніки),
// після рестарту PrintResetReason() переносить у лог. Інакше видно лише "WDT_Task".
constexpr uint32_t WDT_TRACE_MAGIC = 0x57445431;  // "WDT1"
#define WDT_TRACE_SIZE 448

struct RtcWdtTrace
{
    uint32_t magic;
    uint16_t len;
    char     data[WDT_TRACE_SIZE];
};

static RTC_NOINIT_ATTR RtcWdtTrace rtcWdt;

static void wdtTraceAppend(void* opaque, const char* msg)
{
    (void)opaque;
    // вступ «Task watchdog got triggered. The following tasks…» — 90 знаків без змісту
    if (!strncmp(msg, "Task watchdog got triggered", 27)) return;
    for (const char* p = msg; *p && rtcWdt.len < WDT_TRACE_SIZE - 1; p++)
        rtcWdt.data[rtcWdt.len++] = (*p == '\n' || *p == '\r') ? ' ' : *p;
}

// ===== Останні запити до вебсервера =====
// Пише лише async_tcp (LowMemGuard::canHandle — перший обробник, бачить кожен запит), читає ISR сторожа.
// Без замків: у гіршому разі в трасі буде недописана адреса
#define WEB_TRACE_N   4
#define WEB_TRACE_URL 40

struct WebTraceEntry {
    uint32_t ms;
    char m;                        // G / P / D / інше
    char url[WEB_TRACE_URL];
};
static WebTraceEntry webTrace[WEB_TRACE_N];
static volatile uint8_t webTraceNext = 0;

void webTraceRequest(const String& url, int method)
{
    uint8_t i = webTraceNext;
    WebTraceEntry& e = webTrace[i];
    e.ms = millis();
    e.m = method == 1 ? 'G' : method == 2 ? 'P' : method == 4 ? 'D' : '?';   // HTTP_GET / POST / DELETE
    strlcpy(e.url, url.c_str(), sizeof(e.url));
    webTraceNext = (i + 1) % WEB_TRACE_N;
}

static void wdtTraceUInt(uint32_t v)
{
    char b[11];
    int n = 0;
    do { b[n++] = '0' + v % 10; v /= 10; } while (v && n < 10);
    char r[12];
    for (int i = 0; i < n; i++) r[i] = b[n - 1 - i];
    r[n] = 0;
    wdtTraceAppend(nullptr, r);
}

static const char* volatile loopStepName = "старт";

// Найновіший запит першим: «G /api/apps/status 5200мс тому»
static void wdtTraceWeb()
{
    uint32_t now = millis();
    wdtTraceAppend(nullptr, " | loop:");
    wdtTraceAppend(nullptr, loopStepName);
    wdtTraceAppend(nullptr, " | web:");
    uint8_t next = webTraceNext;
    for (uint8_t k = 1; k <= WEB_TRACE_N; k++)
    {
        const WebTraceEntry& e = webTrace[(next + WEB_TRACE_N - k) % WEB_TRACE_N];
        if (!e.ms) continue;
        char m[4] = { ' ', e.m, ' ', 0 };
        wdtTraceAppend(nullptr, m);
        char u[WEB_TRACE_URL];
        memcpy(u, e.url, sizeof(u));
        u[WEB_TRACE_URL - 1] = 0;
        wdtTraceAppend(nullptr, u);
        wdtTraceAppend(nullptr, " ");
        wdtTraceUInt(now - e.ms);
        wdtTraceAppend(nullptr, "мс;");
    }
}

extern "C" void esp_task_wdt_isr_user_handler(void)
{
    rtcWdt.len = 0;
    wdtTraceAppend(nullptr, "stuck:");
    esp_task_wdt_print_triggered_tasks(wdtTraceAppend, nullptr, nullptr);

    wdtTraceAppend(nullptr, " | running:");
    for (int cpu = 0; cpu < portNUM_PROCESSORS; cpu++)
    {
        TaskHandle_t h = xTaskGetCurrentTaskHandleForCPU(cpu);
        wdtTraceAppend(nullptr, cpu ? " cpu1=" : " cpu0=");
        wdtTraceAppend(nullptr, h ? pcTaskGetName(h) : "?");
    }
    wdtTraceWeb();

    rtcWdt.data[rtcWdt.len] = 0;
    rtcWdt.magic = WDT_TRACE_MAGIC;
}

// ===== Сторож головного циклу =====
// Обмін з хмарою легально тримає loop() 8–12 с, тож Task WDT (5 с) на loop не годиться —
// власна задача-сторож з запасом. файлова система може тримати завислий цикл,
// тож причину кладемо в RTC-пам'ять (як трасу WDT) і переносимо в лог після старту
#define LOOP_WATCH_MS   120000UL   // жодного проходу loop()
#define LOOP_FULL_MS    300000UL   // жодного ПОВНОГО проходу звичайного режиму (цикл крутиться, але виходить раніше)
#define LOOP_WATCH_TICK 2000       // задача-сторож прокидається й скидає апаратний Task WDT (5 с)
constexpr uint32_t LOOP_TRACE_MAGIC = 0x4C574431;  // "LWD1"

static volatile uint32_t loopBeatMs = 0;
static volatile uint32_t loopFullMs = 0;
static const char* volatile loopHoldName = "";

void loopWatchBeat() { loopBeatMs = millis(); }
void loopWatchStep(const char* step) { loopStepName = step; }
void loopWatchFull() { loopFullMs = millis(); loopHoldName = ""; }
void loopWatchHold(const char* why) { loopHoldName = why; }

static void loopWatchRestart(const char* what, const char* name)
{
    rtcWdt.len = 0;
    wdtTraceAppend(nullptr, what);
    wdtTraceAppend(nullptr, name);
    wdtTraceAppend(nullptr, "» — перезапуск сторожем циклу");
    rtcWdt.data[rtcWdt.len] = 0;
    rtcWdt.magic = LOOP_TRACE_MAGIC;
    esp_restart();
}

static void loopWatchTask(void*)
{
    // сама задача — під апаратним Task WDT: якщо стане вся система і вона не прокинеться, чип скине він
    esp_task_wdt_add(nullptr);
    for (;;)
    {
        vTaskDelay(pdMS_TO_TICKS(LOOP_WATCH_TICK));
        esp_task_wdt_reset();

        uint32_t now = millis();
        uint32_t beat = loopBeatMs, full = loopFullMs;
        if (beat && now - beat >= LOOP_WATCH_MS)
            loopWatchRestart("loop() не відповідав 120 с, останній виконаний крок «", loopStepName);
        if (full && now - full >= LOOP_FULL_MS)
            loopWatchRestart("5 хв без повного проходу циклу, зупиняє «", loopHoldName[0] ? loopHoldName : loopStepName);
    }
}

// Окрема задача з найвищим пріоритетом, а не esp_timer: задача esp_timer спільна з таймерами Wi-Fi —
// коли під виснаженням гине Wi-Fi, вона стоїть разом з циклом (05.12: 13 хв тиші без рестарту)
void loopWatchStart()
{
    static TaskHandle_t h = nullptr;
    if (h) return;
    loopBeatMs = loopFullMs = millis();
    xTaskCreatePinnedToCore(loopWatchTask, "loopwatch", 2048, nullptr, configMAX_PRIORITIES - 1, &h, 1);
}

// debugLog() кличуть loop task і AsyncTCP — під замком лише копіювання байтів
static portMUX_TYPE logMux = portMUX_INITIALIZER_UNLOCKED;

static bool     logFlushRequested = false;
static uint32_t logLastFlush = 0;

uint32_t rtcCrc32(const void* data, size_t len)
{
    // FNV-1a: досить, щоб відрізнити сміття після ввімкнення живлення
    const uint8_t* p = (const uint8_t*)data;
    uint32_t h = 2166136261UL;
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= 16777619UL;
    }
    return h;
}

void initDebugLogBuffer()
{
    bool keep =
        esp_reset_reason() != ESP_RST_POWERON &&
        rtcLog.magic == LOG_BUF_MAGIC &&
        rtcLog.len <= DEBUG_LOG_BUF_SIZE &&
        (rtcLog.len == 0 || rtcLog.data[rtcLog.len - 1] == '\n');

    if (!keep)
    {
        rtcLog.magic = LOG_BUF_MAGIC;
        rtcLog.len = 0;
        rtcLog.dropped = 0;
    }
    else if (rtcLog.len)
    {
        logFlushRequested = true;   // рядки попереднього запуску — у флеш якнайшвидше
    }
}

void debugLogRequestFlush()
{
    logFlushRequested = true;
}

//Converts reason type to a C string.
//Type is located in /tools/sdk/esp32/include/esp_system/include/esp_system.h
const char *resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_UNKNOWN:   return "Unknown";
    case ESP_RST_POWERON:   return "PowerOn";    //Power on or RST pin toggled
    case ESP_RST_EXT:       return "ExtPin";     //External pin - not applicable for ESP32
    case ESP_RST_SW:        return "Reboot";     //esp_restart()
    case ESP_RST_PANIC:     return "Crash";      //Exception/panic
    case ESP_RST_INT_WDT:   return "WDT_Int";    //Interrupt watchdog (software or hardware)
    case ESP_RST_TASK_WDT:  return "WDT_Task";   //Task watchdog
    case ESP_RST_WDT:       return "WDT_Other";  //Other watchdog
    case ESP_RST_DEEPSLEEP: return "Sleep";      //Reset after exiting deep sleep mode
    case ESP_RST_BROWNOUT:  return "BrownOut";   //Brownout reset (software or hardware)
    case ESP_RST_SDIO:      return "SDIO";       //Reset over SDIO
    default:                return "";
  }
}



 const TagMap tagMap[] =
{
    {LOG_CORE,         "CORE"},
    {LOG_BLE,        "BLE"},
    {LOG_AUDIO,   "AUDIO"},
    {LOG_CHARGER,    "Charger"},
    {LOG_SOLAR,      "Solar state"},
    {LOG_THERMOSTAT, "Thermostat"},
    {LOG_BMS,        "BMS"},
    {LOG_CTRL,       "CTRL"},
    {LOG_ESPNOW,     "ESP_NOW"},
    {LOG_CACHE,      "CACHE"},
    {LOG_DS,         "DS"},
    {LOG_KWS,        "KWS"},
    {LOG_RS485,      "RS485"},
    {LOG_TG,         "[TG]"},
    {LOG_PROVISION,  "PROVISION"},
    {LOG_JSON,       "JSON"},
    {LOG_PARAM,      "PARAM"},
    {LOG_REKEY,      "REKEY"},
    {LOG_RTC,        "RTC"},
    {LOG_SCH,        "SCH"},
    {LOG_GOOGLE,     "GOOGLE"}
};

const size_t TAG_COUNT =
    sizeof(tagMap) / sizeof(tagMap[0]);
LoggerConfig loggerCfg;

const char* logTagToString(LogTag tag)
{
    for (size_t i = 0; i < TAG_COUNT; i++)
    {
        if (tagMap[i].tag == tag)
            return tagMap[i].name;
    }

    return "UNKNOWN";
}

bool stringToLogTag(const char* str, LogTag& tag)
{
    for (size_t i = 0; i < TAG_COUNT; i++)
    {
        if (strcmp(str, tagMap[i].name) == 0)
        {
            tag = tagMap[i].tag;
            return true;
        }
    }

    return false;
}
bool heapOkForSsl()
{
    return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= HEAP_SSL_BLOCK;
}

bool heapOkForHeavyTask()
{
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);

    if (largest < HEAP_TLS_BLOCK) {
        return false;
    }
    return true;
}

// Раз на 10 хв (і одразу після старту) — стан heap у лог CORE:
// за цими рядками видно, після якої дії heap фрагментувався
void heapReportTick()
{
    constexpr uint32_t HEAP_REPORT_INTERVAL = 600000;
    static bool     first = true;
    static uint32_t last  = 0;

    if (!first && millis() - last < HEAP_REPORT_INTERVAL) return;
    first = false;
    last  = millis();

    debugLog(LOG_CORE, "[MEM] free=%u largest=%u min=%u",
             ESP.getFreeHeap(),
             heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
             ESP.getMinFreeHeap());
}

static void formatHumanTime(time_t ts, char* out, size_t len)
{
  struct tm t;
  localtime_r(&ts, &t);

  snprintf(out, len, "%04d-%02d-%02d %02d:%02d:%02d",
           t.tm_year + 1900,
           t.tm_mon + 1,
           t.tm_mday,
           t.tm_hour,
           t.tm_min,
           t.tm_sec);
}

// Старі архіви журналу (debug_РРММДД_ГГХХСС.csv) не видалялись ніколи: за півтора місяця 44 файли по 1 МБ
// забили 58-МБ розділ SD-карти основного (ESP32), і запис на неї мовчки обривався (06.12: обрізані сторінки, не
// зберігались застосунки). Лишаємо DEBUG_LOG_KEEP найновіших; якщо вільного місця менше DEBUG_LOG_MIN_FREE —
// видаляємо й ці, від найстаріших. Ім'я з датою — сортування за рядком є сортуванням за часом.
#define DEBUG_LOG_KEEP      1                     // S3: поточний + 1 архів по 512 КБ
#define DEBUG_LOG_MIN_FREE  (512ULL * 1024)
#define DEBUG_LOG_SCAN_MAX  80                    // більше імен за раз не тримаємо (решта — наступного разу)

void pruneDebugLogs()
{
  File dir = LittleFS.open("/logs");
  if (!dir || !dir.isDirectory()) { if (dir) dir.close(); return; }
  std::vector<String> names;
  names.reserve(16);
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    const char* n = f.name();
    const char* s = n ? strrchr(n, '/') : nullptr;
    if (s) n = s + 1;
    if (n && strncmp(n, "debug_", 6) == 0 && strlen(n) == 23 && names.size() < DEBUG_LOG_SCAN_MAX)
      names.push_back(String(n));
    f.close();
  }
  dir.close();
  std::sort(names.begin(), names.end());

  size_t removed = 0;
  for (size_t i = 0; i < names.size(); i++) {
    bool tooMany = names.size() - i > DEBUG_LOG_KEEP;
    bool lowFree = LittleFS.totalBytes() - LittleFS.usedBytes() < DEBUG_LOG_MIN_FREE;
    if (!tooMany && !lowFree) break;
    if (LittleFS.remove("/logs/" + names[i])) removed++;
  }
  if (removed)
    Serial.printf("[LOG] видалено старих архівів журналу: %u, вільно %llu КБ\n", (unsigned)removed,
                  (LittleFS.totalBytes() - LittleFS.usedBytes()) >> 10);
}

// Викликається з debugLogFlush() під SdLock, коли debug.csv досяг ліміту
static void rotateDebugLog()
{
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);

  char archiveName[32];
  snprintf(archiveName, sizeof(archiveName),
           "/logs/debug_%02d%02d%02d_%02d%02d%02d.csv",
           t.tm_year % 100,
           t.tm_mon + 1,
           t.tm_mday,
           t.tm_hour,
           t.tm_min,
           t.tm_sec);

  LittleFS.remove(archiveName);
  LittleFS.rename(DEBUG_LOG_FILE, archiveName);

  // створюємо новий порожній файл
  File nf = LittleFS.open(DEBUG_LOG_FILE, FILE_WRITE);
  if (nf) nf.close();

  pruneDebugLogs();
}

bool saveDebugSettings()
{
    StaticJsonDocument<256> doc;

    doc["serial"] =
        loggerCfg.serialEnabled;

    doc["sd"] =
        loggerCfg.sdEnabled;

    doc["enabledTags"] =
        loggerCfg.enabledTags;

    File file =
        LittleFS.open(
            "/debug_settings.tmp",
            FILE_WRITE);

    if (!file)
    {
        debugLog(
            LOG_CORE,
            "Cannot save debug settings");

        return false;
    }

    bool ok =
        serializeJsonPretty(doc, file) > 0;

    file.close();

    ok = ok && sdReplaceFile("/debug_settings.tmp", DEBUG_SETTINGS_FILE);

    if (ok)
    {
        debugLog(
            LOG_CORE,
            "Debug settings saved");
    }

    return ok;
}

bool loadDebugSettings()
{
    File file =
        LittleFS.open("/debug_settings.json");

    if (!file)
    {
        debugLog(
            LOG_CORE,
            "debug_settings.json not found");

        return false;
    }

    StaticJsonDocument<256> doc;

    DeserializationError err =
        deserializeJson(doc, file);

    file.close();

    if (err)
    {
        debugLog(
            LOG_CORE,
            "Failed to parse debug_settings.json");

        return false;
    }

    loggerCfg.serialEnabled =
        doc["serial"] | true;

    loggerCfg.sdEnabled =
        doc["sd"] | true;

    loggerCfg.enabledTags =
        doc["enabledTags"] | 0;

    debugLog(
        LOG_CORE,
        "Debug settings loaded serial=%d sd=%d mask=0x%08X",
        loggerCfg.serialEnabled,
        loggerCfg.sdEnabled,
        loggerCfg.enabledTags);

    return true;
}
void debugLog(LogTag tag, const char* fmt, ...)
{
    if (!isLogEnabled(tag))
        return;

    time_t now = time(nullptr);

    char human[24];
    formatHumanTime(now, human, sizeof(human));

    char message[192];
    char line[DEBUG_LOG_LINE_MAX];

    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    const char* tagName = logTagToString(tag);

    if (loggerCfg.serialEnabled)
    {
        Serial.printf("[%s] [%s] %s\n",
                      human,
                      tagName,
                      message);
    }

    if (loggerCfg.sdEnabled && now > 1700000000)
    {
        // У флеш не пишемо: лише дописуємо рядок у RTC-буфер, файл пише debugLogTick()
        int n = snprintf(line, sizeof(line), "%lu,%s,%s,%s\n",
                         (unsigned long)now,
                         human,
                         tagName,
                         message);

        if (n <= 0)
            return;

        if (n >= (int)sizeof(line))
        {
            n = sizeof(line) - 1;
            line[n - 1] = '\n';
        }

        bool full;

        portENTER_CRITICAL(&logMux);

        if (rtcLog.len + n <= DEBUG_LOG_BUF_SIZE)
        {
            memcpy(rtcLog.data + rtcLog.len, line, n);
            rtcLog.len += n;
        }
        else if (rtcLog.dropped < 0xFFFF)
        {
            rtcLog.dropped++;
        }

        full = rtcLog.len >= DEBUG_LOG_BUF_SIZE * 3 / 4;

        portEXIT_CRITICAL(&logMux);

        if (full)
            logFlushRequested = true;
    }
}
// Скинути RTC-буфер у debug.csv. Лише з loop task: тримає SdLock і відкриває
// файл один раз на пачку замість open/close на кожен рядок
bool debugLogFlush()
{
  uint16_t n;
  uint16_t dropped;

  portENTER_CRITICAL(&logMux);
  n = rtcLog.len;
  dropped = rtcLog.dropped;
  portEXIT_CRITICAL(&logMux);

  logLastFlush = millis();

  if (n == 0 && dropped == 0)
  {
    logFlushRequested = false;
    return true;
  }

  SdLock sdGuard(50);
  if (!sdGuard)
    return false;   // файли зайняті — спробуємо на наступному тіку

  File f = LittleFS.open(DEBUG_LOG_FILE, FILE_APPEND);

  if (f && f.size() >= DEBUG_LOG_MAX_SIZE)
  {
    f.close();
    rotateDebugLog();
    f = LittleFS.open(DEBUG_LOG_FILE, FILE_APPEND);
  }

  if (!f)
    return false;   // рядки лишаються в буфері

  // [0, n) ніхто не змінює: інша задача лише дописує після len
  f.write((const uint8_t*)rtcLog.data, n);

  portENTER_CRITICAL(&logMux);
  dropped = rtcLog.dropped;
  rtcLog.dropped = 0;
  memmove(rtcLog.data, rtcLog.data + n, rtcLog.len - n);
  rtcLog.len -= n;
  portEXIT_CRITICAL(&logMux);

  if (dropped)
  {
    time_t now = time(nullptr);
    char human[24];
    formatHumanTime(now, human, sizeof(human));

    f.printf("%lu,%s,CORE,Буфер логу переповнено: пропущено %u рядків\n",
             (unsigned long)now,
             human,
             dropped);
  }

  f.close();

  logFlushRequested = false;
  return true;
}

void debugLogTick()
{
  if (!logFlushRequested &&
      millis() - logLastFlush < DEBUG_LOG_FLUSH_MS)
    return;

  debugLogFlush();
}

void PrintResetReason(void)
{
  esp_reset_reason_t r = esp_reset_reason();
  debugLog(LOG_CORE, "%s", resetReasonName(r));

  if (r == ESP_RST_TASK_WDT &&
      rtcWdt.magic == WDT_TRACE_MAGIC &&
      rtcWdt.len < WDT_TRACE_SIZE)
  {
    rtcWdt.data[rtcWdt.len] = 0;
    // рядок журналу вміщує ~190 знаків, траса — до 448: частинами
    for (uint16_t off = 0, part = 1; off < rtcWdt.len; off += 150, part++)
      debugLog(LOG_CORE, "WDT/%u %.150s", (unsigned)part, rtcWdt.data + off);
  }
  if (rtcWdt.magic == LOOP_TRACE_MAGIC && rtcWdt.len < WDT_TRACE_SIZE)
  {
    rtcWdt.data[rtcWdt.len] = 0;
    debugLog(LOG_CORE, "%s", rtcWdt.data);
  }
  rtcWdt.magic = 0;
}
