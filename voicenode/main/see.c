// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "see.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "cJSON.h"

#include "config.h"

static const char *TAG = "see";

#define SEE_MAX   128                       // застосунки й розклади всіх контролерів
#define SEE_FILE  CFG_BASE "/see.json"
#define SEE_TMP   CFG_BASE "/see.tmp"

// Таблиці — у PSRAM (внутрішньої пам'яті обмаль); stage — набір зі сторінки до збереження
typedef struct { uint32_t key[SEE_MAX]; uint8_t lv[SEE_MAX]; int n; bool saved, weather; } SeeTable;
static SeeTable *gT, *gStage;
static SemaphoreHandle_t gMx;

uint32_t seeKey(int ctl, const char *id) {
    // FNV-1a: номер контролера, потім id
    uint32_t h = 2166136261u;
    h = (h ^ (uint8_t)ctl) * 16777619u;
    for (const char *p = id; p && *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    return h;
}

static void load(void) {
    FILE *f = fopen(SEE_FILE, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *txt = size > 0 && size < 16384 ? heap_caps_malloc(size + 1, MALLOC_CAP_SPIRAM) : NULL;
    if (txt && fread(txt, 1, size, f) == (size_t)size) {
        txt[size] = 0;
        cJSON *root = cJSON_Parse(txt);
        if (root) {
            gT->saved = true;
            gT->weather = !cJSON_IsFalse(cJSON_GetObjectItem(root, "weather"));
            cJSON *it;
            cJSON_ArrayForEach(it, cJSON_GetObjectItem(root, "items")) {
                if (gT->n >= SEE_MAX || !it->string || !cJSON_IsNumber(it)) continue;
                gT->key[gT->n] = (uint32_t)strtoul(it->string, NULL, 16);
                gT->lv[gT->n++] = it->valueint < 0 ? 0 : it->valueint > 2 ? 2 : it->valueint;
            }
            cJSON_Delete(root);
        } else ESP_LOGW(TAG, "%s не розібрався — усе «керує»", SEE_FILE);
    }
    free(txt);
    fclose(f);
}

esp_err_t seeInit(void) {
    gMx = xSemaphoreCreateMutex();
    gT = heap_caps_calloc(1, sizeof(SeeTable), MALLOC_CAP_SPIRAM);
    gStage = heap_caps_calloc(1, sizeof(SeeTable), MALLOC_CAP_SPIRAM);
    if (!gMx || !gT || !gStage) return ESP_ERR_NO_MEM;
    gT->weather = true;
    load();
    ESP_LOGI(TAG, "що бачить Клавдія: %s, %d елементів, погода %s", gT->saved ? "налаштовано" : "усе (ще не налаштовано)",
             gT->n, gT->weather ? "так" : "ні");
    return ESP_OK;
}

SeeLevel seeLevel(uint32_t key) {
    if (!gT) return SEE_CONTROL;
    xSemaphoreTake(gMx, portMAX_DELAY);
    SeeLevel lv = gT->saved ? SEE_VIEW : SEE_CONTROL;
    for (int i = 0; i < gT->n; i++) if (gT->key[i] == key) { lv = gT->lv[i]; break; }
    xSemaphoreGive(gMx);
    return lv;
}

bool seeWeather(void) {
    return !gT || gT->weather;
}

void seeBegin(bool weather) {
    xSemaphoreTake(gMx, portMAX_DELAY);
    memset(gStage, 0, sizeof(*gStage));
    gStage->weather = weather;
    xSemaphoreGive(gMx);
}

void seeSet(uint32_t key, SeeLevel lv) {
    xSemaphoreTake(gMx, portMAX_DELAY);
    if (gStage->n < SEE_MAX) {
        gStage->key[gStage->n] = key;
        gStage->lv[gStage->n++] = lv;
    }
    xSemaphoreGive(gMx);
}

esp_err_t seeCommit(void) {
    cJSON *root = cJSON_CreateObject();
    xSemaphoreTake(gMx, portMAX_DELAY);
    cJSON_AddBoolToObject(root, "weather", gStage->weather);
    cJSON *items = cJSON_AddObjectToObject(root, "items");
    char k[12];
    for (int i = 0; i < gStage->n; i++) {
        snprintf(k, sizeof(k), "%08lx", (unsigned long)gStage->key[i]);
        cJSON_AddNumberToObject(items, k, gStage->lv[i]);
    }
    gStage->saved = true;
    memcpy(gT, gStage, sizeof(*gT));
    xSemaphoreGive(gMx);

    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt) return ESP_ERR_NO_MEM;
    // Через тимчасовий файл і rename — обрив живлення не лишить половину файлу
    FILE *f = fopen(SEE_TMP, "wb");
    bool ok = f && fwrite(txt, 1, strlen(txt), f) == strlen(txt);
    if (f) fclose(f);
    free(txt);
    if (ok) {
        remove(SEE_FILE);
        ok = rename(SEE_TMP, SEE_FILE) == 0;
    }
    ESP_LOGI(TAG, "збережено %d елементів, погода %s%s", gT->n, gT->weather ? "так" : "ні", ok ? "" : " — ПОМИЛКА запису");
    return ok ? ESP_OK : ESP_FAIL;
}
