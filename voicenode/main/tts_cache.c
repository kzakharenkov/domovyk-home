// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "tts_cache.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"

#include "speaker.h"

static const char *TAG = "ttscache";

#define SECTOR        4096
#define MAGIC         0x43535454u          // В«TTSCВ»
#define MAX_ENTRIES   160
#define MAX_TEXT      280   // «голос|текст», кирилиця ~2 Б/літеру
#define MAX_SAMPLES   (SPK_RATE_HZ * 8)    // РґРѕРІС€С– С„СЂР°Р·Рё РЅРµ РєРµС€СѓС”РјРѕ

typedef struct {
    uint32_t magic;
    uint32_t seq;          // Р·СЂРѕСЃС‚Р°С” Р· РєРѕР¶РЅРёРј Р·Р°РїРёСЃРѕРј вЂ” РЅР°Р№Р±С–Р»СЊС€РёР№ = РЅР°Р№РЅРѕРІС–С€РёР№
    uint32_t hash;         // FNV-1a С‚РµРєСЃС‚Сѓ
    uint16_t textLen;
    uint16_t rate;
    uint32_t samples;
    uint32_t crc;          // CRC32 С‚РµРєСЃС‚Сѓ Р№ Р·РІСѓРєСѓ
    uint32_t reserved[2];
} Head;                    // 32 Р±Р°Р№С‚Рё

typedef struct {
    uint32_t off, seq, hash, samples;
    uint16_t textLen;
} Entry;

typedef struct {
    char *text;
    int16_t *pcm;
    size_t samples;
    void (*fn)(void);   // не NULL — замість запису фрази виконати чужу роботу з flash
} Job;

static const esp_partition_t *gPart;
static const uint8_t *gMap;
static esp_partition_mmap_handle_t gMapHandle;
static Entry *gEntries;     // MAX_ENTRIES, PSRAM: у .bss забирав 3,2 КБ внутрішньої пам'яті
static int gNum;
static uint32_t gHead;      // РЅР°СЃС‚СѓРїРЅРёР№ Р·Р°РїРёСЃ вЂ” С‚СѓС‚ (РїРѕС‡Р°С‚РѕРє СЃРµРєС‚РѕСЂР°)
static uint32_t gSeq;
static SemaphoreHandle_t gMx;
static QueueHandle_t gQueue;

static uint32_t fnv(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= (uint8_t)s[i]; h *= 16777619u; }
    return h;
}

static uint32_t entryBytes(uint32_t textLen, uint32_t samples) {
    uint32_t n = sizeof(Head) + textLen + samples * 2;
    return (n + SECTOR - 1) / SECTOR * SECTOR;
}

bool ttsCacheWorthy(const char *text) {
    size_t n = strlen(text);
    if (n == 0 || n > MAX_TEXT) return false;
    for (const char *p = text; *p; p++) if (isdigit((unsigned char)*p)) return false;
    return true;
}

// РџРµСЂРµР±СѓРґСѓРІР°С‚Рё С–РЅРґРµРєСЃ Р·С– РІРјС–СЃС‚Сѓ СЂРѕР·РґС–Р»Сѓ (РЅР° СЃС‚Р°СЂС‚С–)
static void scan(void) {
    gNum = 0;
    gSeq = 0;
    gHead = 0;
    uint32_t newestEnd = 0;
    for (uint32_t off = 0; off + sizeof(Head) <= gPart->size; ) {
        const Head *h = (const Head *)(gMap + off);
        uint32_t len = h->magic == MAGIC ? entryBytes(h->textLen, h->samples) : 0;
        bool ok = len && h->textLen <= MAX_TEXT && h->samples <= MAX_SAMPLES && off + len <= gPart->size &&
                  esp_rom_crc32_le(0, gMap + off + sizeof(Head), h->textLen + h->samples * 2) == h->crc;
        if (!ok) { off += SECTOR; continue; }
        if (gNum < MAX_ENTRIES) {
            gEntries[gNum++] = (Entry){ off, h->seq, h->hash, h->samples, h->textLen };
        }
        if (h->seq >= gSeq) { gSeq = h->seq; newestEnd = off + len; }
        off += len;
    }
    gHead = newestEnd >= gPart->size ? 0 : newestEnd;
}

static void dropRange(uint32_t from, uint32_t to) {
    for (int i = 0; i < gNum; ) {
        Entry *e = &gEntries[i];
        uint32_t end = e->off + entryBytes(e->textLen, e->samples);
        if (e->off < to && end > from) gEntries[i] = gEntries[--gNum];
        else i++;
    }
}

// Р—Р°РґР°С‡Р° Р·Р°РїРёСЃСѓ: СЃС‚РµРє Сѓ РІРЅСѓС‚СЂС–С€РЅС–Р№ РїР°Рј'СЏС‚С– вЂ” РїС–Рґ С‡Р°СЃ Р·Р°РїРёСЃСѓ flash РєРµС€ РІРёРјРєРЅРµРЅРѕ
static void writerTask(void *arg) {
    Job job;
    for (;;) {
        if (xQueueReceive(gQueue, &job, portMAX_DELAY) != pdTRUE) continue;
        if (job.fn) {   // чужа робота з flash (ttsCacheRunJob)
            job.fn();
            continue;
        }

        size_t textLen = strlen(job.text);
        uint32_t len = entryBytes(textLen, job.samples);
        uint8_t *blob = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
        if (blob) {
            memset(blob, 0xFF, len);
            Head *h = (Head *)blob;
            memcpy(blob + sizeof(Head), job.text, textLen);
            memcpy(blob + sizeof(Head) + textLen, job.pcm, job.samples * 2);
            *h = (Head){ .magic = MAGIC, .hash = fnv(job.text, textLen), .textLen = textLen,
                         .rate = SPK_RATE_HZ, .samples = job.samples };
            h->crc = esp_rom_crc32_le(0, blob + sizeof(Head), textLen + job.samples * 2);

            xSemaphoreTake(gMx, portMAX_DELAY);
            uint32_t off = gHead + len <= gPart->size ? gHead : 0;   // РЅРµ РїРµСЂРµС‚РёРЅР°С”РјРѕ РєС–РЅРµС†СЊ СЂРѕР·РґС–Р»Сѓ
            h->seq = ++gSeq;
            dropRange(off, off + len);                                // С†С– Р·Р°РїРёСЃРё Р±СѓРґРµ СЃС‚РµСЂС‚Рѕ
            xSemaphoreGive(gMx);

            // Р—РЅС–РјРѕРє РїРѕС‚РѕС‡РЅРѕРіРѕ СЃС‚Р°РЅСѓ вЂ” С‰РѕР± С‡РёС‚Р°С‡С– РЅРµ Р±Р°С‡РёР»Рё РЅР°РїС–РІСЃС‚РµСЂС‚РёС… Р·Р°РїРёСЃС–РІ, РїРѕРєРё РїРёС€РµРјРѕ
            esp_err_t err = esp_partition_erase_range(gPart, off, len);
            if (err == ESP_OK) err = esp_partition_write(gPart, off, blob, len);

            xSemaphoreTake(gMx, portMAX_DELAY);
            if (err == ESP_OK) {
                if (gNum < MAX_ENTRIES) gEntries[gNum++] = (Entry){ off, h->seq, h->hash, job.samples, (uint16_t)textLen };
                gHead = off + len >= gPart->size ? 0 : off + len;
                ESP_LOGI(TAG, "Р·Р±РµСЂРµР¶РµРЅРѕ В«%sВ» (%u РљР‘, @%u РљР‘)", job.text, (unsigned)(len / 1024), (unsigned)(off / 1024));
            } else {
                ESP_LOGE(TAG, "Р·Р°РїРёСЃ РЅРµ РІРґР°РІСЃСЏ: %s", esp_err_to_name(err));
            }
            xSemaphoreGive(gMx);
            free(blob);
        }
        free(job.text);
        free(job.pcm);
    }
}

esp_err_t ttsCacheInit(void) {
    gEntries = heap_caps_calloc(MAX_ENTRIES, sizeof(Entry), MALLOC_CAP_SPIRAM);
    if (!gEntries) return ESP_ERR_NO_MEM;
    gPart = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x41, "ttscache");
    if (!gPart) {
        ESP_LOGW(TAG, "РЅРµРјР°С” СЂРѕР·РґС–Р»Сѓ ttscache вЂ” РїСЂРѕС€РёР№С‚Рµ Р· РЅРѕРІРѕСЋ С‚Р°Р±Р»РёС†РµСЋ СЂРѕР·РґС–Р»С–РІ (idf.py flash)");
        return ESP_ERR_NOT_FOUND;
    }
    const void *ptr;
    esp_err_t err = esp_partition_mmap(gPart, 0, gPart->size, ESP_PARTITION_MMAP_DATA, &ptr, &gMapHandle);
    if (err != ESP_OK) return err;
    gMap = ptr;

    gMx = xSemaphoreCreateMutex();
    gQueue = xQueueCreate(4, sizeof(Job));
    if (!gMx || !gQueue) return ESP_ERR_NO_MEM;
    if (xTaskCreatePinnedToCore(writerTask, "ttscw", 3 * 1024, NULL, 1, NULL, 0) != pdPASS) return ESP_ERR_NO_MEM;

    scan();
    ESP_LOGI(TAG, "%d С„СЂР°Р·, РЅР°СЃС‚СѓРїРЅРёР№ Р·Р°РїРёСЃ @%u РљР‘ Р· %u РљР‘", gNum, (unsigned)(gHead / 1024), (unsigned)(gPart->size / 1024));
    return ESP_OK;
}

bool ttsCacheFind(const char *text, const int16_t **pcm, size_t *samples) {
    if (!gMap) return false;
    size_t n = strlen(text);
    uint32_t h = fnv(text, n);
    bool found = false;
    uint32_t off = 0;

    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 0; i < gNum && !found; i++) {
        Entry *e = &gEntries[i];
        if (e->hash != h || e->textLen != n || memcmp(gMap + e->off + sizeof(Head), text, n)) continue;
        off = e->off;
        *pcm = (const int16_t *)(gMap + e->off + sizeof(Head) + n);
        *samples = e->samples;
        found = true;
    }
    // Р—Р°РїРёСЃ РЅР°Р№Р±Р»РёР¶С‡РёР№ РґРѕ РїРµСЂРµР·Р°РїРёСЃСѓ (РѕРґСЂР°Р·Сѓ Р·Р° РіРѕР»РѕРІРѕСЋ РєРѕР»Р°) вЂ” РїРµСЂРµРїРёСЃР°С‚Рё РЅР°РїРµСЂРµРґ, С‰РѕР± СѓР¶РёРІР°РЅС–
    // С„СЂР°Р·Рё РЅРµ РІРёС‚С–СЃРЅСЏР»РёСЃСЊ (С‚РѕР±С‚Рѕ РІРёС‚С–СЃРЅСЏСЋС‚СЊСЃСЏ РЅР°Р№РґР°РІРЅС–С€Рµ РІР¶РёРІР°РЅС–, Р° РЅРµ РЅР°Р№РґР°РІРЅС–С€Рµ Р·Р°РїРёСЃР°РЅС–)
    uint32_t ahead = found ? (off + gPart->size - gHead) % gPart->size : 0;
    xSemaphoreGive(gMx);

    if (found && ahead < gPart->size / 4) ttsCachePut(text, *pcm, *samples);
    return found;
}

// Прибрані записи: magic → 0 (запис нулів у flash без стирання), при наступному скануванні їх немає
#define KILL_MAX 8
static uint32_t gKill[KILL_MAX];
static int gKillN;

static void killJob(void) {
    xSemaphoreTake(gMx, portMAX_DELAY);
    int n = gKillN;
    uint32_t offs[KILL_MAX];
    memcpy(offs, gKill, sizeof(offs));
    gKillN = 0;
    xSemaphoreGive(gMx);
    uint32_t zero = 0;
    for (int i = 0; i < n; i++) esp_partition_write(gPart, offs[i], &zero, sizeof(zero));
}

int ttsCacheForget(const char *phrase) {
    if (!gMap) return 0;
    size_t pl = strlen(phrase);
    int n = 0;
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 0; i < gNum; ) {
        Entry *e = &gEntries[i];
        const char *key = (const char *)gMap + e->off + sizeof(Head);
        const char *bar = memchr(key, '|', e->textLen);
        if (bar && (size_t)(key + e->textLen - bar - 1) == pl && !memcmp(bar + 1, phrase, pl) && gKillN < KILL_MAX) {
            gKill[gKillN++] = e->off;
            gEntries[i] = gEntries[--gNum];
            n++;
        } else i++;
    }
    xSemaphoreGive(gMx);
    if (n) ttsCacheRunJob(killJob);
    return n;
}

bool ttsCacheRunJob(void (*fn)(void)) {
    Job job = { .fn = fn };
    return gQueue && xQueueSend(gQueue, &job, 0) == pdTRUE;
}

void ttsCachePut(const char *text, const int16_t *pcm, size_t samples) {
    if (!gQueue || strlen(text) > MAX_TEXT || samples == 0 || samples > MAX_SAMPLES) return;
    Job job = { .text = strdup(text), .pcm = heap_caps_malloc(samples * 2, MALLOC_CAP_SPIRAM), .samples = samples };
    if (!job.text || !job.pcm) { free(job.text); free(job.pcm); return; }
    memcpy(job.pcm, pcm, samples * 2);
    if (xQueueSend(gQueue, &job, 0) != pdTRUE) { free(job.text); free(job.pcm); }
}

void ttsCachePrint(void) {
    if (!gMap) { printf("РєРµС€Сѓ РЅРµРјР°С” (СЂРѕР·РґС–Р» ttscache)\n"); return; }
    xSemaphoreTake(gMx, portMAX_DELAY);
    uint32_t used = 0;
    for (int i = 0; i < gNum; i++) {
        Entry *e = &gEntries[i];
        used += entryBytes(e->textLen, e->samples);
        printf("%3d  %.1f СЃ  В«%.*sВ»\n", i + 1, e->samples / (float)SPK_RATE_HZ, e->textLen,
               (const char *)(gMap + e->off + sizeof(Head)));
    }
    printf("С„СЂР°Р·: %d, Р·Р°Р№РЅСЏС‚Рѕ %u РљР‘ Р· %u РљР‘\n", gNum, (unsigned)(used / 1024), (unsigned)(gPart->size / 1024));
    xSemaphoreGive(gMx);
}
