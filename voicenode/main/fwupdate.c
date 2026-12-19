// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// Оновлення прошивки Клавдії по повітрю (OTA) — як у вузлів ESP-NOW, але нода питає сама:
//  - образ лежить на контролері: update.html → /fw/voicenode.bin (main/voice_ota.cpp);
//  - раз на POLL_MS нода питає GET <ctrlUrl>/api/voice/fw/info?v=<версія>&st=<стан>[&p=%][&e=помилка]
//    (контролер так бачить її версію й стан); якщо користувач натиснув «Оновити» (go) і версія інша —
//    завантажує GET /api/voice/fw у вільний розділ ota_*, звіряє розмір і MD5, перезапускається;
//  - новий образ підтверджує себе (rollback), щойно дістався до контролера або пропрацював VALID_AFTER_US;
//    не підтвердив (паніка, зависання до того) — завантажувач сам поверне попередній образ.
// Запис flash — лише із задачі з внутрішнім стеком (стек у PSRAM недоступний, поки кеш flash вимкнено):
// завантаження йде в окремій задачі «fwdl», яку створюємо лише на час оновлення; підтвердження образу —
// у задачі запису кешу озвучення (ttsCacheRunJob). Сторінка ноди пише з задачі httpd (стек внутрішній).

#include "fwupdate.h"

#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "mbedtls/md5.h"
#include "cJSON.h"

#include "config.h"
#include "net.h"
#include "tts_cache.h"

static const char *TAG = "fwupd";

#define POLL_MS          60000                        // як часто питати контролер
#define VALID_AFTER_US   (5LL * 60 * 1000000)         // підтвердити образ і без контролера
#define RETRY_AFTER_US   (10LL * 60 * 1000000)        // після помилки — не раніше
#define DL_STACK         (6 * 1024)                   // внутрішня пам'ять — лише на час оновлення
#define DL_BUF           4096
#define INFO_MAX         512
#define HEAD_LEN         (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t))

static TaskHandle_t      gPoll;
static SemaphoreHandle_t gOtaMx;            // одне оновлення за раз (сторінка або контролер)
static esp_ota_handle_t  gOta;
static const esp_partition_t *gOtaPart;
static size_t            gOtaSize, gOtaDone;
static uint8_t           gHead[HEAD_LEN];   // початок образу — перевірка, що це voicenode для S3

static volatile bool     gDlRunning;
static char              gState[8] = "idle";   // idle | dl | ok | err — те, що бачить контролер
static volatile int      gProgress = -1;
static char              gErr[24];
static int64_t           gRetryAt;
static bool              gValidPending;     // образ ще не підтверджений (перший старт після OTA)

typedef struct {
    char   base[CFG_URL_MAX];
    char   version[32];
    char   md5[33];
    size_t size;
} DlJob;
static DlJob gJob;

static void setState(const char *st, const char *err) {
    strlcpy(gState, st, sizeof(gState));
    strlcpy(gErr, err ? err : "", sizeof(gErr));
}

// ---------------------------------------------------------------- запис образу

static bool headOk(void) {
    const esp_image_header_t *h = (const esp_image_header_t *)gHead;
    const esp_app_desc_t *d = (const esp_app_desc_t *)(gHead + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t));
    return h->magic == ESP_IMAGE_HEADER_MAGIC && h->chip_id == ESP_CHIP_ID_ESP32S3 &&
           d->magic_word == ESP_APP_DESC_MAGIC_WORD && !strncmp(d->project_name, "voicenode", sizeof(d->project_name));
}

static esp_err_t otaBeginLocked(size_t size) {
    gOtaPart = esp_ota_get_next_update_partition(NULL);
    if (!gOtaPart) return ESP_ERR_NOT_FOUND;              // немає розділів ota_* (стара таблиця)
    if (size < HEAD_LEN || size > gOtaPart->size) return ESP_ERR_INVALID_SIZE;
    gOtaSize = size;
    gOtaDone = 0;
    // послідовні записи — стирання сектор за сектором, без довгої паузи на старті
    return esp_ota_begin(gOtaPart, OTA_WITH_SEQUENTIAL_WRITES, &gOta);
}

esp_err_t fwOtaBegin(size_t size) {
    if (!gOtaMx || xSemaphoreTake(gOtaMx, 0) != pdTRUE) return ESP_ERR_INVALID_STATE;
    esp_err_t err = otaBeginLocked(size);
    if (err != ESP_OK) xSemaphoreGive(gOtaMx);
    return err;
}

esp_err_t fwOtaWrite(const void *data, size_t len) {
    if (gOtaDone + len > gOtaSize) return ESP_ERR_INVALID_SIZE;
    if (gOtaDone < HEAD_LEN) {
        size_t n = HEAD_LEN - gOtaDone < len ? HEAD_LEN - gOtaDone : len;
        memcpy(gHead + gOtaDone, data, n);
        if (gOtaDone + n == HEAD_LEN && !headOk()) return ESP_ERR_OTA_VALIDATE_FAILED;
    }
    esp_err_t err = esp_ota_write(gOta, data, len);
    if (err == ESP_OK) gOtaDone += len;
    return err;
}

esp_err_t fwOtaEnd(void) {
    esp_err_t err = gOtaDone == gOtaSize ? esp_ota_end(gOta) : ESP_ERR_INVALID_SIZE;   // esp_ota_end перевіряє образ
    if (gOtaDone != gOtaSize) esp_ota_abort(gOta);
    if (err == ESP_OK) err = esp_ota_set_boot_partition(gOtaPart);
    xSemaphoreGive(gOtaMx);
    if (err == ESP_OK) ESP_LOGI(TAG, "новий образ у розділі %s — після перезапуску", gOtaPart->label);
    return err;
}

void fwOtaAbort(void) {
    esp_ota_abort(gOta);
    xSemaphoreGive(gOtaMx);
}

static void restartCb(void *arg) { esp_restart(); }

void fwRestartSoon(void) {
    const esp_timer_create_args_t a = { .callback = restartCb, .name = "fwrst" };
    esp_timer_handle_t t;
    if (esp_timer_create(&a, &t) == ESP_OK) esp_timer_start_once(t, 1000 * 1000);
    else esp_restart();
}

// ---------------------------------------------------------------- завантаження з контролера

static void dlTask(void *arg) {
    char url[CFG_URL_MAX + 24];
    snprintf(url, sizeof(url), "%s/api/voice/fw", gJob.base);
    const char *err = NULL;
    uint8_t *buf = heap_caps_malloc(DL_BUF, MALLOC_CAP_SPIRAM);
    mbedtls_md5_context md5;
    mbedtls_md5_init(&md5);

    esp_http_client_config_t cfg = { .url = url, .timeout_ms = 15000 };
    esp_http_client_handle_t h = buf ? esp_http_client_init(&cfg) : NULL;
    bool begun = false;

    if (!h) err = "mem";
    else if (esp_http_client_open(h, 0) != ESP_OK) err = "http";
    else if (esp_http_client_fetch_headers(h) != (int64_t)gJob.size ||
             esp_http_client_get_status_code(h) != 200) err = "size";
    else if (fwOtaBegin(gJob.size) != ESP_OK) err = "begin";
    else {
        begun = true;
        mbedtls_md5_starts(&md5);
        size_t got = 0;
        while (got < gJob.size) {
            int r = esp_http_client_read(h, (char *)buf, DL_BUF);
            if (r <= 0) { err = "read"; break; }
            mbedtls_md5_update(&md5, buf, r);
            esp_err_t we = fwOtaWrite(buf, r);
            if (we != ESP_OK) { err = we == ESP_ERR_OTA_VALIDATE_FAILED ? "notvoice" : "flash"; break; }
            got += r;
            gProgress = (int)(got * 100 / gJob.size);
        }
        if (!err) {
            uint8_t sum[16];
            char hex[33];
            mbedtls_md5_finish(&md5, sum);
            for (int i = 0; i < 16; i++) sprintf(hex + i * 2, "%02x", sum[i]);
            if (strcasecmp(hex, gJob.md5)) err = "md5";
        }
    }
    if (h) { esp_http_client_close(h); esp_http_client_cleanup(h); }
    mbedtls_md5_free(&md5);
    free(buf);

    if (begun) {
        if (err) fwOtaAbort();
        else if (fwOtaEnd() != ESP_OK) err = "image";
    }

    if (err) {
        ESP_LOGE(TAG, "оновлення до %s не вдалося: %s", gJob.version, err);
        setState("err", err);
        gProgress = -1;
        gRetryAt = esp_timer_get_time() + RETRY_AFTER_US;
        gDlRunning = false;
        fwUpdateCheckNow();          // доповісти контролеру
    } else {
        ESP_LOGI(TAG, "оновлення до %s записано — перезапуск", gJob.version);
        setState("ok", NULL);
        fwRestartSoon();
    }
    vTaskDelete(NULL);
}

// ---------------------------------------------------------------- опитування контролера

// GET із тілом до INFO_MAX байт; повертає HTTP-код (0 — немає зв'язку)
static int httpGetSmall(const char *url, char *out, size_t size) {
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = 5000 };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) return 0;
    int code = 0;
    out[0] = 0;
    if (esp_http_client_open(h, 0) == ESP_OK && esp_http_client_fetch_headers(h) >= 0) {
        code = esp_http_client_get_status_code(h);
        int n = 0, r;
        while (n < (int)size - 1 && (r = esp_http_client_read(h, out + n, size - 1 - n)) > 0) n += r;
        out[n] = 0;
    }
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
    return code;
}

static void markValidJob(void) {
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) ESP_LOGI(TAG, "образ підтверджено");
}

static void confirmImage(void) {
    if (gValidPending && ttsCacheRunJob(markValidJob)) gValidPending = false;
}

static void pollOnce(void) {
    NetStatus ns;
    netGetStatus(&ns);
    if (!ns.staConnected) return;

    char base[CFG_URL_MAX];
    VoiceConfig *c = configLock();
    strlcpy(base, c->ctrlUrl, sizeof(base));
    configUnlock(false);
    if (!base[0]) return;

    const char *mine = esp_app_get_description()->version;
    char url[CFG_URL_MAX + 120];
    int n = snprintf(url, sizeof(url), "%s/api/voice/fw/info?v=%s&st=%s", base, mine, gState);
    if (gProgress >= 0) n += snprintf(url + n, sizeof(url) - n, "&p=%d", gProgress);
    if (gErr[0]) snprintf(url + n, sizeof(url) - n, "&e=%s", gErr);

    char body[INFO_MAX];
    int code = httpGetSmall(url, body, sizeof(body));
    if (code > 0) confirmImage();                  // контролер досяжний — новий образ працює
    if (code != 200 || gDlRunning) return;

    cJSON *j = cJSON_Parse(body);
    if (!j) return;
    const cJSON *v = cJSON_GetObjectItem(j, "version"), *m = cJSON_GetObjectItem(j, "md5");
    const cJSON *s = cJSON_GetObjectItem(j, "size"), *go = cJSON_GetObjectItem(j, "go");
    bool want = cJSON_IsTrue(go) && cJSON_IsString(v) && cJSON_IsString(m) && cJSON_IsNumber(s) &&
                strcmp(v->valuestring, mine) && strlen(m->valuestring) == 32 &&
                esp_timer_get_time() >= gRetryAt;
    if (want) {
        strlcpy(gJob.base, base, sizeof(gJob.base));
        strlcpy(gJob.version, v->valuestring, sizeof(gJob.version));
        strlcpy(gJob.md5, m->valuestring, sizeof(gJob.md5));
        gJob.size = (size_t)s->valuedouble;
    }
    cJSON_Delete(j);
    if (!want) return;

    ESP_LOGI(TAG, "оновлення %s → %s (%u Б)", mine, gJob.version, (unsigned)gJob.size);
    setState("dl", NULL);
    gProgress = 0;
    gDlRunning = true;
    // Стек — у внутрішній пам'яті (запис flash); 6 КБ лише на час оновлення
    if (xTaskCreatePinnedToCore(dlTask, "fwdl", DL_STACK, NULL, 3, NULL, 0) != pdPASS) {
        gDlRunning = false;
        gProgress = -1;
        setState("err", "nomem");
        gRetryAt = esp_timer_get_time() + RETRY_AFTER_US;
    }
}

static void pollTask(void *arg) {
    vTaskDelay(pdMS_TO_TICKS(20000));              // після старту — дати мережі й розпізнаванню піднятись
    for (;;) {
        pollOnce();
        if (gValidPending && esp_timer_get_time() > VALID_AFTER_US) confirmImage();
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(POLL_MS));
    }
}

void fwUpdateCheckNow(void) {
    if (gPoll) xTaskNotifyGive(gPoll);
}

void fwUpdatePrint(void) {
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    printf("версія %s, розділ %s, наступний %s; стан %s%s%s, %d%%%s\n",
           esp_app_get_description()->version, run ? run->label : "?", next ? next->label : "немає (стара таблиця)",
           gState, gErr[0] ? ": " : "", gErr, gProgress, gValidPending ? ", образ ще не підтверджено" : "");
}

esp_err_t fwUpdateInit(void) {
    gOtaMx = xSemaphoreCreateMutex();
    if (!gOtaMx) return ESP_ERR_NO_MEM;

    esp_ota_img_states_t st;
    const esp_partition_t *run = esp_ota_get_running_partition();
    if (run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        gValidPending = true;
        ESP_LOGW(TAG, "перший старт нового образу — підтвердиться після зв'язку з контролером");
    }
    if (!esp_ota_get_next_update_partition(NULL))
        ESP_LOGW(TAG, "немає розділів OTA — потрібна прошивка з новою таблицею розділів (idf.py flash)");

    // Опитування — лише HTTP і JSON, flash не пише: стек у PSRAM
    if (xTaskCreatePinnedToCoreWithCaps(pollTask, "fwpoll", 4 * 1024, NULL, 1, &gPoll, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}
