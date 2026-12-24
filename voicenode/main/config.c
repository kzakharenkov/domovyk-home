// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_littlefs.h"
#include "cJSON.h"
#include "tts_cache.h"

static const char *TAG = "cfg";

#define CFG_FILE  CFG_BASE "/config.json"
#define CFG_TMP   CFG_BASE "/config.tmp"
#define CFG_OLD   CFG_BASE "/commands.json"   // до відмови від MultiNet — переносимо налаштування

// Стартовий файл, вшитий у прошивку (EMBED_TXTFILES)
extern const char defaultJsonStart[] asm("_binary_config_json_start");
extern const char defaultJsonEnd[]   asm("_binary_config_json_end");

static VoiceConfig *gCfg;
static SemaphoreHandle_t gLock;
static volatile uint32_t gVersion = 1;
static bool gFsOk;

const char *wakeEngineName(WakeEngine e) {
    return e == WAKE_MICROWW ? "microww" : "wakenet";
}

bool wakeEngineParse(const char *s, WakeEngine *out) {
    if (!s) return false;
    if (!strcmp(s, "wakenet")) { *out = WAKE_WAKENET; return true; }
    if (!strcmp(s, "microww")) { *out = WAKE_MICROWW; return true; }
    return false;
}

static void setDefaults(VoiceConfig *c) {
    memset(c, 0, sizeof(*c));
    c->wakeEngine = WAKE_MICROWW;
    c->wakeThr = 0;
    c->microThr = 0.97f;
    c->wakeMode = 90;
    c->micShift = 14;
    c->ledPin = 48;
    c->stt = true;
    strcpy(c->sttUrl, "https://api.groq.com/openai/v1/audio/transcriptions");
    strcpy(c->sttModel, "whisper-large-v3");
    strcpy(c->llmUrl, "https://api.groq.com/openai/v1/chat/completions");
    strcpy(c->llmModel, "openai/gpt-oss-120b");   // 20b на тестах плутала дії і відмовляла
    strcpy(c->llmFallback, "openai/gpt-oss-20b");  // окремі ліміти Groq — запас на день
    strcpy(c->ctrlUrl, "http://domovyk.local");
    c->ctrlActions = false;
    c->replyEn = false;
    c->tts = true;
    strcpy(c->ttsModel, "gemini-2.5-flash-native-audio-preview-12-2025");
    strcpy(c->ttsVoice, "Aoede");   // обрано на слух з Kore, Aoede, Leda, Despina
    c->volume = 100;
    c->spkRemote = false;
    c->alertsOwn = true;
    c->fwKeep = false;
    c->style = 0;
    c->styleFreq = 1;
    c->spkHost[0] = 0;
    c->brightDay = 100;
    c->brightNight = 0;
    memset(c->alarms, 0, sizeof(c->alarms));
    c->alarmVolume = 80;
    c->alarmBrief = true;
    c->unsureBeep = false;
    strcpy(c->newsUrls, "https://www.pravda.com.ua/rss/view_news/");
    c->newsMin = 60;
    strcpy(c->newsTopics, NEWS_TOPICS_DEF);
    c->newsBrief = true;
}

static float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static void getUrl(cJSON *root, const char *name, char *out, size_t size) {
    cJSON *it = cJSON_GetObjectItem(root, name);
    if (cJSON_IsString(it) && !strncmp(it->valuestring, "http", 4)) strlcpy(out, it->valuestring, size);
}

// Розбір JSON у c; невідомі поля (зокрема старі commands, thr, window) ігноруються
static bool parseJson(const char *text, VoiceConfig *c) {
    cJSON *root = cJSON_Parse(text);
    if (!root) {
        ESP_LOGE(TAG, "JSON не розібрався біля: %.20s", cJSON_GetErrorPtr() ? cJSON_GetErrorPtr() : "?");
        return false;
    }

    setDefaults(c);

    cJSON *it;
    if ((it = cJSON_GetObjectItem(root, "wakeEngine")) && cJSON_IsString(it)) {
        if (!wakeEngineParse(it->valuestring, &c->wakeEngine))
            ESP_LOGW(TAG, "невідомий wakeEngine «%s» — microww", it->valuestring);
    }
    if ((it = cJSON_GetObjectItem(root, "wakeThr")) && cJSON_IsNumber(it)) c->wakeThr = clampf(it->valuedouble, 0, 0.99f);
    if ((it = cJSON_GetObjectItem(root, "microThr")) && cJSON_IsNumber(it)) c->microThr = clampf(it->valuedouble, 0.5f, 0.999f);
    if ((it = cJSON_GetObjectItem(root, "wakeMode")) && cJSON_IsNumber(it)) c->wakeMode = it->valueint == 95 ? 95 : 90;
    if ((it = cJSON_GetObjectItem(root, "micShift")) && cJSON_IsNumber(it)) c->micShift = (int)clampf(it->valuedouble, 8, 20);
    if ((it = cJSON_GetObjectItem(root, "ledPin")) && cJSON_IsNumber(it)) c->ledPin = (int)clampf(it->valuedouble, -1, 48);
    if ((it = cJSON_GetObjectItem(root, "stt")) && cJSON_IsBool(it)) c->stt = cJSON_IsTrue(it);
    getUrl(root, "sttUrl", c->sttUrl, sizeof(c->sttUrl));
    if ((it = cJSON_GetObjectItem(root, "sttModel")) && cJSON_IsString(it) && it->valuestring[0])
        strlcpy(c->sttModel, it->valuestring, sizeof(c->sttModel));
    getUrl(root, "llmUrl", c->llmUrl, sizeof(c->llmUrl));
    if ((it = cJSON_GetObjectItem(root, "llmModel")) && cJSON_IsString(it) && it->valuestring[0])
        strlcpy(c->llmModel, it->valuestring, sizeof(c->llmModel));
    if ((it = cJSON_GetObjectItem(root, "llmFallback")) && cJSON_IsString(it))
        strlcpy(c->llmFallback, it->valuestring, sizeof(c->llmFallback));
    getUrl(root, "ctrlUrl", c->ctrlUrl, sizeof(c->ctrlUrl));
    if ((it = cJSON_GetObjectItem(root, "ctrlActions")) && cJSON_IsBool(it)) c->ctrlActions = cJSON_IsTrue(it);
    if ((it = cJSON_GetObjectItem(root, "replyLang")) && cJSON_IsString(it)) c->replyEn = !strcmp(it->valuestring, "en");
    if ((it = cJSON_GetObjectItem(root, "tts")) && cJSON_IsBool(it)) c->tts = cJSON_IsTrue(it);
    if ((it = cJSON_GetObjectItem(root, "ttsModel")) && cJSON_IsString(it) && it->valuestring[0])
        strlcpy(c->ttsModel, it->valuestring, sizeof(c->ttsModel));
    if ((it = cJSON_GetObjectItem(root, "ttsVoice")) && cJSON_IsString(it) && it->valuestring[0])
        strlcpy(c->ttsVoice, it->valuestring, sizeof(c->ttsVoice));
    if ((it = cJSON_GetObjectItem(root, "volume")) && cJSON_IsNumber(it)) c->volume = (int)clampf(it->valuedouble, 0, 100);
    if ((it = cJSON_GetObjectItem(root, "brightDay")) && cJSON_IsNumber(it)) c->brightDay = (int)clampf(it->valuedouble, 0, 100);
    if ((it = cJSON_GetObjectItem(root, "brightNight")) && cJSON_IsNumber(it)) c->brightNight = (int)clampf(it->valuedouble, 0, 100);
    if ((it = cJSON_GetObjectItem(root, "alarmVolume")) && cJSON_IsNumber(it)) c->alarmVolume = (int)clampf(it->valuedouble, 5, 100);
    if ((it = cJSON_GetObjectItem(root, "alarmBrief")) && cJSON_IsBool(it)) c->alarmBrief = cJSON_IsTrue(it);
    if ((it = cJSON_GetObjectItem(root, "unsureBeep")) && cJSON_IsBool(it)) c->unsureBeep = cJSON_IsTrue(it);
    if ((it = cJSON_GetObjectItem(root, "spkRemote")) && cJSON_IsBool(it)) c->spkRemote = cJSON_IsTrue(it);
    if ((it = cJSON_GetObjectItem(root, "alertsOwn")) && cJSON_IsBool(it)) c->alertsOwn = cJSON_IsTrue(it);
    if ((it = cJSON_GetObjectItem(root, "fwKeep")) && cJSON_IsBool(it)) c->fwKeep = cJSON_IsTrue(it);
    if ((it = cJSON_GetObjectItem(root, "style")) && cJSON_IsNumber(it) && it->valueint >= 0 && it->valueint <= 2)
        c->style = (uint8_t)it->valueint;
    if ((it = cJSON_GetObjectItem(root, "styleFreq")) && cJSON_IsNumber(it) && it->valueint >= 0 && it->valueint <= 2)
        c->styleFreq = (uint8_t)it->valueint;
    if ((it = cJSON_GetObjectItem(root, "spkHost")) && cJSON_IsString(it) && strlen(it->valuestring) < sizeof(c->spkHost))
        strcpy(c->spkHost, it->valuestring);
    if ((it = cJSON_GetObjectItem(root, "newsUrls")) && cJSON_IsString(it) && strlen(it->valuestring) < sizeof(c->newsUrls))
        strcpy(c->newsUrls, it->valuestring);
    if ((it = cJSON_GetObjectItem(root, "newsMin")) && cJSON_IsNumber(it)) c->newsMin = (int)clampf(it->valuedouble, 15, 1440);
    if ((it = cJSON_GetObjectItem(root, "newsTopics")) && cJSON_IsString(it) && it->valuestring[0])
        strlcpy(c->newsTopics, it->valuestring, sizeof(c->newsTopics));
    if ((it = cJSON_GetObjectItem(root, "newsBrief")) && cJSON_IsBool(it)) c->newsBrief = cJSON_IsTrue(it);
    if ((it = cJSON_GetObjectItem(root, "alarms")) && cJSON_IsArray(it)) {
        // {"t":"07:30","d":[1,2,3,4,5],"last":…}; d порожній — разовий
        memset(c->alarms, 0, sizeof(c->alarms));
        int n = 0;
        cJSON *a;
        cJSON_ArrayForEach(a, it) {
            cJSON *t = cJSON_GetObjectItem(a, "t");
            int h, m;
            if (n >= ALARM_MAX || !cJSON_IsString(t) || sscanf(t->valuestring, "%d:%d", &h, &m) != 2 ||
                h < 0 || h > 23 || m < 0 || m > 59) continue;
            AlarmCfg *al = &c->alarms[n++];
            al->used = true;
            al->hour = h;
            al->min = m;
            cJSON *dd;
            cJSON_ArrayForEach(dd, cJSON_GetObjectItem(a, "d"))
                if (cJSON_IsNumber(dd) && dd->valueint >= 0 && dd->valueint <= 6) al->days |= 1 << dd->valueint;
            cJSON *last = cJSON_GetObjectItem(a, "last");
            if (cJSON_IsNumber(last)) al->last = (int64_t)last->valuedouble;
            al->off = cJSON_IsTrue(cJSON_GetObjectItem(a, "off"));
        }
    }

    // «/» у кінці адреси контролера заважає склеювати шляхи
    size_t n = strlen(c->ctrlUrl);
    while (n > 0 && c->ctrlUrl[n - 1] == '/') c->ctrlUrl[--n] = 0;

    cJSON_Delete(root);
    return true;
}

static char *readFile(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;

    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);

    char *buf = NULL;
    if (len > 0 && len < 64 * 1024 && (buf = malloc(len + 1))) {
        if (fread(buf, 1, len, f) == (size_t)len) buf[len] = 0;
        else { free(buf); buf = NULL; }
    }
    fclose(f);
    return buf;
}

static bool loadDefaults(VoiceConfig *c) {
    size_t len = defaultJsonEnd - defaultJsonStart;
    char *txt = malloc(len + 1);
    if (!txt) return false;
    memcpy(txt, defaultJsonStart, len);
    txt[len] = 0;

    bool ok = parseJson(txt, c);
    free(txt);
    return ok;
}

esp_err_t configInit(void) {
    gLock = xSemaphoreCreateRecursiveMutex();
    gCfg = heap_caps_calloc(1, sizeof(VoiceConfig), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!gCfg) gCfg = calloc(1, sizeof(VoiceConfig));
    if (!gCfg || !gLock) return ESP_ERR_NO_MEM;

    esp_vfs_littlefs_conf_t fs = {
        .base_path = CFG_BASE,
        .partition_label = "storage",
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_littlefs_register(&fs);
    gFsOk = (err == ESP_OK);
    if (!gFsOk) ESP_LOGE(TAG, "LittleFS не змонтувався (%s) — лише стартова конфігурація", esp_err_to_name(err));

    struct stat st;
    if (gFsOk && stat(CFG_FILE, &st) == 0) return configReload();

    // Першого разу — стартовий файл, поверх нього налаштування зі старого commands.json
    loadDefaults(gCfg);
    char *old = gFsOk ? readFile(CFG_OLD) : NULL;
    // Тимчасова копія — у PSRAM: на стеку головної задачі (3,5 КБ) VoiceConfig (~2 КБ з новинами) переповнював
    // стек і затирав купу — 1.2.8 падала на старті в intr_alloc
    VoiceConfig *tmp = old ? heap_caps_malloc(sizeof(VoiceConfig), MALLOC_CAP_SPIRAM) : NULL;
    if (old && tmp) {
        if (parseJson(old, tmp)) {
            // зі старого файлу — лише те, що вже було; нове (llm*, ctrl*) — стартове
            gCfg->wakeEngine = tmp->wakeEngine;
            gCfg->wakeThr = tmp->wakeThr;
            gCfg->microThr = tmp->microThr;
            gCfg->wakeMode = tmp->wakeMode;
            gCfg->micShift = tmp->micShift;
            gCfg->ledPin = tmp->ledPin;
            gCfg->stt = tmp->stt;
            strcpy(gCfg->sttUrl, tmp->sttUrl);
            strcpy(gCfg->sttModel, tmp->sttModel);
            ESP_LOGI(TAG, "налаштування перенесено з %s", CFG_OLD);
        }
    }
    free(tmp);
    free(old);
    return gFsOk ? configSave() : ESP_OK;
}

VoiceConfig *configLock(void) {
    xSemaphoreTakeRecursive(gLock, portMAX_DELAY);
    return gCfg;
}

void configUnlock(bool changed) {
    if (changed) gVersion++;
    xSemaphoreGiveRecursive(gLock);
}

uint32_t configVersion(void) {
    return gVersion;
}

char *configToJson(void) {
    VoiceConfig *c = configLock();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "wakeEngine", wakeEngineName(c->wakeEngine));
    cJSON_AddNumberToObject(root, "wakeThr", c->wakeThr);
    cJSON_AddNumberToObject(root, "microThr", c->microThr);
    cJSON_AddNumberToObject(root, "wakeMode", c->wakeMode);
    cJSON_AddNumberToObject(root, "micShift", c->micShift);
    cJSON_AddNumberToObject(root, "ledPin", c->ledPin);
    cJSON_AddBoolToObject(root, "stt", c->stt);
    cJSON_AddStringToObject(root, "sttUrl", c->sttUrl);
    cJSON_AddStringToObject(root, "sttModel", c->sttModel);
    cJSON_AddStringToObject(root, "llmUrl", c->llmUrl);
    cJSON_AddStringToObject(root, "llmModel", c->llmModel);
    cJSON_AddStringToObject(root, "llmFallback", c->llmFallback);
    cJSON_AddStringToObject(root, "ctrlUrl", c->ctrlUrl);
    cJSON_AddBoolToObject(root, "ctrlActions", c->ctrlActions);
    cJSON_AddStringToObject(root, "replyLang", c->replyEn ? "en" : "uk");
    cJSON_AddBoolToObject(root, "tts", c->tts);
    cJSON_AddStringToObject(root, "ttsModel", c->ttsModel);
    cJSON_AddStringToObject(root, "ttsVoice", c->ttsVoice);
    cJSON_AddNumberToObject(root, "volume", c->volume);
    cJSON_AddNumberToObject(root, "brightDay", c->brightDay);
    cJSON_AddNumberToObject(root, "brightNight", c->brightNight);
    cJSON_AddNumberToObject(root, "alarmVolume", c->alarmVolume);
    cJSON_AddBoolToObject(root, "alarmBrief", c->alarmBrief);
    cJSON_AddBoolToObject(root, "unsureBeep", c->unsureBeep);
    cJSON_AddBoolToObject(root, "spkRemote", c->spkRemote);
    cJSON_AddBoolToObject(root, "alertsOwn", c->alertsOwn);
    cJSON_AddBoolToObject(root, "fwKeep", c->fwKeep);
    cJSON_AddNumberToObject(root, "style", c->style);
    cJSON_AddNumberToObject(root, "styleFreq", c->styleFreq);
    cJSON_AddStringToObject(root, "spkHost", c->spkHost);
    cJSON_AddStringToObject(root, "newsUrls", c->newsUrls);
    cJSON_AddNumberToObject(root, "newsMin", c->newsMin);
    cJSON_AddStringToObject(root, "newsTopics", c->newsTopics);
    cJSON_AddBoolToObject(root, "newsBrief", c->newsBrief);
    cJSON *alarms = cJSON_AddArrayToObject(root, "alarms");
    for (int i = 0; i < ALARM_MAX; i++) {
        const AlarmCfg *al = &c->alarms[i];
        if (!al->used) continue;
        cJSON *a = cJSON_CreateObject();
        char t[8];
        snprintf(t, sizeof(t), "%02d:%02d", al->hour, al->min);
        cJSON_AddStringToObject(a, "t", t);
        cJSON *dd = cJSON_AddArrayToObject(a, "d");
        for (int w = 0; w < 7; w++) if (al->days & (1 << w)) cJSON_AddItemToArray(dd, cJSON_CreateNumber(w));
        if (al->last) cJSON_AddNumberToObject(a, "last", (double)al->last);
        if (al->off) cJSON_AddBoolToObject(a, "off", true);
        cJSON_AddItemToArray(alarms, a);
    }

    configUnlock(false);

    char *out = cJSON_Print(root);
    cJSON_Delete(root);
    return out;
}

// Запис через тимчасовий файл і rename — обрив живлення не лишить половину файлу
esp_err_t configSave(void) {
    if (!gFsOk) return ESP_ERR_INVALID_STATE;

    char *json = configToJson();
    if (!json) return ESP_ERR_NO_MEM;

    FILE *f = fopen(CFG_TMP, "wb");
    if (!f) { free(json); return ESP_FAIL; }

    size_t len = strlen(json);
    bool ok = fwrite(json, 1, len, f) == len;
    ok = (fclose(f) == 0) && ok;
    free(json);

    if (!ok) { remove(CFG_TMP); return ESP_FAIL; }

    remove(CFG_FILE);
    if (rename(CFG_TMP, CFG_FILE) != 0) return ESP_FAIL;

    ESP_LOGI(TAG, "збережено %s", CFG_FILE);
    return ESP_OK;
}

// Задача збереження — зі стеком у внутрішній пам'яті: запис flash вимикає кеш, і задача зі стеком
// у PSRAM у цей момент упала б
static TaskHandle_t gSaver;

static void saverTask(void *arg) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        vTaskDelay(pdMS_TO_TICKS(500));   // кілька змін поспіль — одним записом
        ulTaskNotifyTake(pdTRUE, 0);
        configSave();
    }
}

static volatile bool gSavePending;

static void saveJob(void) {
    vTaskDelay(pdMS_TO_TICKS(500));   // кілька змін поспіль — одним записом
    gSavePending = false;             // зміни після цієї миті — уже наступним записом
    configSave();
}

// Зберігає задача запису кешу озвучення (вона і так живе постійно, стек — внутрішній). Окрема
// задача cfgsave з'являлась при першій зміні (гучність, будильник) і забирала 3 КБ внутрішньої
// пам'яті — після цього не створювалась задача websocket озвучення і пристрій замовкав.
// cfgsave — лише запасний шлях, якщо кешу немає
void configSaveLater(void) {
    if (gSavePending) return;         // запис уже в черзі — збереже й цю зміну
    gSavePending = true;
    if (ttsCacheRunJob(saveJob)) return;
    gSavePending = false;
    if (!gSaver && xTaskCreatePinnedToCore(saverTask, "cfgsave", 3 * 1024, NULL, 1, &gSaver, 0) != pdPASS) return;
    xTaskNotifyGive(gSaver);
}

int configFsInfo(size_t *total, size_t *used) {
    if (!gFsOk) return -1;
    return esp_littlefs_info("storage", total, used) == ESP_OK ? 0 : -1;
}

esp_err_t configReload(void) {
    if (!gFsOk) return ESP_ERR_INVALID_STATE;

    char *txt = readFile(CFG_FILE);
    if (!txt) return ESP_ERR_NOT_FOUND;

    VoiceConfig *tmp = heap_caps_malloc(sizeof(VoiceConfig), MALLOC_CAP_SPIRAM);   // не на стек (див. configInit)
    bool ok = tmp && parseJson(txt, tmp);
    free(txt);

    configLock();
    if (ok) memcpy(gCfg, tmp, sizeof(*gCfg));
    else {
        // Зіпсований файл не чіпаємо — його можна переписати з консолі (cfg reset / save)
        ESP_LOGE(TAG, "%s зіпсований — працюю на стартовій конфігурації", CFG_FILE);
        loadDefaults(gCfg);
    }
    configUnlock(true);
    free(tmp);
    return ok ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

esp_err_t configResetDefaults(void) {
    configLock();
    bool ok = loadDefaults(gCfg);
    configUnlock(true);
    return ok ? configSave() : ESP_FAIL;
}

bool cfgReplyEn(void) {
    VoiceConfig *c = configLock();
    bool en = c->replyEn;
    configUnlock(false);
    return en;
}
