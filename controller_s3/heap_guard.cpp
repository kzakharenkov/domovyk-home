// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include "esp_heap_caps.h"
#include "esp_attr.h"
#include <algorithm>
#include "heap_guard.h"
#include "voice_out.h"
#include "debug_log.h"
#include "audio_notify.h"
#include "notification.h"
#include "cloudsync.h"
#include "node_ota.h"

extern bool timeIsValid;
extern bool otaAuthorized;

constexpr uint32_t HEAP_MARK_MAGIC = 0x48505231;  // "HPR1"

struct RtcHeapMark
{
    uint32_t magic;
    uint32_t lastTs;   // epoch останнього рестарту через пам'ять
    uint8_t  count;    // скільки їх підряд у межах HEAP_RESTART_WINDOW
    uint8_t  silent;   // останній був тихим
    uint8_t  pending;  // рестарт щойно зроблено — ще не оброблено при старті
    uint8_t  pad;
    uint32_t hist[HEAP_RESTART_HIST];  // epoch останніх рестартів через пам'ять, [0] — найновіший
    uint32_t crc;
};

static RTC_NOINIT_ATTR RtcHeapMark rtcHeapMark;

static bool    silentBoot  = false;
static uint8_t repeatCount = 0;

// Хвилинні зразки heap для медіани (короткі провали TLS її не зачіпають)
static uint32_t sampleFree[HEAP_SAMPLE_COUNT];
static uint32_t sampleLargest[HEAP_SAMPLE_COUNT];
static uint8_t  sampleCount = 0;
static uint8_t  sampleHead  = 0;

static uint32_t markCrc()
{
    return rtcCrc32(&rtcHeapMark, offsetof(RtcHeapMark, crc));
}

static bool markValid()
{
    return rtcHeapMark.magic == HEAP_MARK_MAGIC &&
           rtcHeapMark.crc == markCrc();
}

static void markSave()
{
    rtcHeapMark.magic = HEAP_MARK_MAGIC;
    rtcHeapMark.crc = markCrc();
}

void heapGuardInit()
{
    esp_reset_reason_t r = esp_reset_reason();

    if (r == ESP_RST_POWERON || !markValid())
    {
        memset(&rtcHeapMark, 0, sizeof(rtcHeapMark));
        markSave();
        return;
    }

    if (rtcHeapMark.pending)
    {
        // позначка дійсна лише для програмного рестарту, який зробили ми самі
        if (r == ESP_RST_SW)
        {
            silentBoot  = rtcHeapMark.silent;
            repeatCount = rtcHeapMark.count;
        }

        rtcHeapMark.pending = 0;
        markSave();
    }
}

bool heapGuardSilentBoot()
{
    return silentBoot;
}

uint8_t heapGuardRepeatCount()
{
    return silentBoot ? 0 : repeatCount;
}

// Рестарт лише тоді, коли нічого не обірветься посередині
static bool restartSafe()
{
    return timeIsValid &&
           !isAudioRunning() &&
           !voiceOutActive() &&
           !otaAuthorized &&
           !wifiClientBusy &&
           !nodeOtaBusy();
}

static void heapRestart(size_t largest)
{
    uint32_t now = time(nullptr);

    bool recent =
        rtcHeapMark.lastTs != 0 &&
        now - rtcHeapMark.lastTs < HEAP_RESTART_WINDOW;

    if (!recent)                  rtcHeapMark.count = 1;
    else if (rtcHeapMark.count < 255) rtcHeapMark.count++;

    rtcHeapMark.silent  = !recent;
    rtcHeapMark.lastTs  = now;
    memmove(&rtcHeapMark.hist[1], &rtcHeapMark.hist[0],
            sizeof(rtcHeapMark.hist[0]) * (HEAP_RESTART_HIST - 1));
    rtcHeapMark.hist[0] = now;
    rtcHeapMark.pending = 1;
    markSave();

    if (rtcHeapMark.silent)
        debugLog(LOG_CORE, "Тихий рестарт: free=%u largest=%u min=%u",
                 ESP.getFreeHeap(), largest, ESP.getMinFreeHeap());
    else
        debugLog(LOG_CORE, "Рестарт через пам'ять, %u-й за 6 год: free=%u largest=%u",
                 rtcHeapMark.count, ESP.getFreeHeap(), largest);

    // стан сповіщень і черга TG уже в RTC-пам'яті; лог теж, але скинемо у флеш
    debugLogFlush();
    delay(100);
    ESP.restart();
}

uint8_t heapGuardRestarts24h()
{
    if (!timeIsValid) return 0;

    uint32_t now = time(nullptr);
    uint8_t n = 0;

    for (uint8_t i = 0; i < HEAP_RESTART_HIST; i++)
    {
        uint32_t ts = rtcHeapMark.hist[i];
        if (ts && now >= ts && now - ts < 86400UL) n++;
    }
    return n;
}

static uint32_t median(const uint32_t* src, uint8_t n)
{
    uint32_t tmp[HEAP_SAMPLE_COUNT];
    memcpy(tmp, src, n * sizeof(uint32_t));
    std::sort(tmp, tmp + n);
    return tmp[n / 2];
}

void heapGuardMedian(uint32_t& freeHeap, uint32_t& largest)
{
    uint8_t n = sampleCount;
    if (n == 0)
    {
        freeHeap = ESP.getFreeHeap();
        largest  = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
        return;
    }
    freeHeap = median(sampleFree, n);
    largest  = median(sampleLargest, n);
}

static void heapSampleTick(size_t largest)
{
    static uint32_t lastSample = 0;

    if (lastSample && millis() - lastSample < HEAP_SAMPLE_INTERVAL) return;
    lastSample = millis() | 1;

    sampleFree[sampleHead]    = ESP.getFreeHeap();
    sampleLargest[sampleHead] = largest;
    sampleHead = (sampleHead + 1) % HEAP_SAMPLE_COUNT;
    if (sampleCount < HEAP_SAMPLE_COUNT) sampleCount++;
}

void heapGuardTick()
{
    static uint32_t lastCheck = 0;
    static uint32_t lowSince  = 0;
    static bool     lowLogged = false;
    static uint32_t deadSince = 0;

    if (millis() - lastCheck < HEAP_GUARD_INTERVAL) return;
    lastCheck = millis();

    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    heapSampleTick(largest);

    if (largest >= HEAP_DEAD_BLOCK) deadSince = 0;
    else if (!deadSince) deadSince = millis() | 1;
    else if (millis() - deadSince >= HEAP_DEAD_TIME && restartSafe())
    {
        debugLog(LOG_CORE, "Heap зруйновано: free=%u largest=%u уже %lu с — рестарт без очікування",
                 ESP.getFreeHeap(), largest, (millis() - deadSince) / 1000);
        heapRestart(largest);
        return;
    }

    if (largest >= HEAP_CRITICAL_BLOCK)
    {
        if (lowLogged)
            debugLog(LOG_CORE, "Heap відновився: largest=%u за %lu с",
                     largest, (millis() - lowSince) / 1000);
        lowSince  = 0;
        lowLogged = false;
        return;
    }

    if (!lowSince)
    {
        lowSince = millis() | 1;
        return;
    }

    if (!lowLogged && millis() - lowSince >= HEAP_LOW_LOG_DELAY)
    {
        lowLogged = true;
        debugLog(LOG_CORE, "Heap фрагментовано: free=%u largest=%u — рестарт через %lu хв, якщо не відновиться",
                 ESP.getFreeHeap(), largest, (HEAP_CRITICAL_TIME - HEAP_LOW_LOG_DELAY) / 60000);
    }

    if (millis() - lowSince < HEAP_CRITICAL_TIME) return;
    if (!restartSafe()) return;

    heapRestart(largest);
}
