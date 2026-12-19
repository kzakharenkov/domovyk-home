// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// voicenode — голосовий вузол розумного будинку:
// INMP441 → «Клавдія» (microWakeWord) → фраза → Groq Whisper → ШІ (gpt-oss) → дії на контролері
// (ctrl.c) і коротка відповідь у консоль USB.

#include <stdio.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"

#include "esp_system.h"

#include "cJSON.h"

#include "config.h"
#include "see.h"
#include "ctrl.h"
#include "fwupdate.h"
#include "display.h"
#include "alarm.h"
#include "remind.h"
#include "notes.h"
#include "news.h"
#include "console_cmds.h"
#include "led.h"
#include "mic.h"
#include "net.h"
#include "recognizer.h"
#include "speaker.h"
#include "stt.h"
#include "tts.h"
#include "tts_cache.h"
#include "web.h"

static const char *TAG = "voicenode";

static void *psramMalloc(size_t size) {
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    return p ? p : malloc(size);
}

#define MIC_REPORT_SEC    20   // скільки секунд після старту друкувати рівень
#define MIC_REPORT_EVERY  2

// Рівень мікрофона в перші секунди після старту — помовчіть, потім скажіть щось:
// у тиші rms має бути ~-60…-45 dBFS, мова з 1 м ~-35…-20
static void micReportTask(void *arg) {
    while (!micLevelReady()) vTaskDelay(pdMS_TO_TICKS(100));

    for (int s = 0; s < MIC_REPORT_SEC; s += MIC_REPORT_EVERY) {
        float db = micLevelDbfs();
        const char *hint =
            db <= -99.0f ? "немає сигналу — перевірте SD/SCK/WS і живлення INMP441" :
            micClipRatio() > 0.01f ? "перевантаження — збільште «cmd set mic»" :
            micDcDbfs() > -20.0f ? "великий DC — дані I2S зсунуті (слот/формат)" :
            db < -75.0f ? "дуже тихо — L/R на GND? можна зменшити «cmd set mic»" :
            "";
        printf("MIC rms %.1f dBFS, пік %.1f, DC %.1f, обрізано %.2f%%, %.0f Гц, парні/непарні %+.1f дБ, повтори %.0f%%%s%s\n",
               db, micPeakDbfs(), micDcDbfs(), micClipRatio() * 100, micRateHz(), micEvenOddDb(),
               micDupRatio() * 100, hint[0] ? " — " : "", hint);
        vTaskDelay(pdMS_TO_TICKS(MIC_REPORT_EVERY * 1000));
    }
    vTaskDelete(NULL);
}

void app_main(void) {
    const esp_app_desc_t *app = esp_app_get_description();
    ESP_LOGI(TAG, "%s %s, PSRAM %u КБ, вільно внутрішньої %u КБ",
             app->project_name, app->version,
             (unsigned)(heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));

    ESP_LOGI(TAG, "причина старту: %d (1 — живлення, 3 — програмний restart, 4 — паніка, "
                  "5–7 — сторожові таймери, 9 — просідання живлення)", (int)esp_reset_reason());

    // cJSON — у PSRAM: дрібні виділення інакше йдуть у внутрішню пам'ять, якої після esp-sr,
    // Wi-Fi і TFLite Micro лишається ~17 КБ, а відповіді контролера й ШІ — десятки КБ
    cJSON_Hooks hooks = { .malloc_fn = psramMalloc, .free_fn = free };
    cJSON_InitHooks(&hooks);

    if (configInit() != ESP_OK) ESP_LOGW(TAG, "конфігурація — з помилками, див. вище");
    if (seeInit() != ESP_OK) ESP_LOGW(TAG, "«що бачить Клавдія» — без налаштувань (усе)");

    VoiceConfig *c = configLock();
    int ledPin = c->ledPin;
    int volume = c->volume;
    configUnlock(false);
    ledInit(ledPin);

    // Динамік — раніше за мережу й розпізнавання: I2S і DMA беруть внутрішню пам'ять
    if (spkInit() != ESP_OK) ESP_LOGE(TAG, "динамік (MAX98357A) не запустився");
    spkSetVolume(volume);
    ttsCacheInit();

    // Мережа — раніше за розпізнавання: Wi-Fi потрібна внутрішня пам'ять під DMA
    if (netInit() != ESP_OK) ESP_LOGE(TAG, "мережа не запустилась");
    else if (webStart() != ESP_OK) ESP_LOGE(TAG, "веб-сторінка не запустилась");

    if (ctrlInit() != ESP_OK) ESP_LOGE(TAG, "клієнт контролера не запустився");
    if (fwUpdateInit() != ESP_OK) ESP_LOGE(TAG, "оновлення по повітрю не запустилось");
    if (displayInit() != ESP_OK) ESP_LOGW(TAG, "дисплей не запустився");
    if (alarmInit() != ESP_OK) ESP_LOGE(TAG, "будильник не запустився");
    if (remindInit() != ESP_OK) ESP_LOGE(TAG, "нагадування не запустились");
    if (notesInit() != ESP_OK) ESP_LOGE(TAG, "пам'ятки не запустились");
    if (newsInit() != ESP_OK) ESP_LOGE(TAG, "новини не запустились");
    if (ttsInit() != ESP_OK) ESP_LOGE(TAG, "озвучення не запустилось");
    if (sttInit() != ESP_OK) ESP_LOGE(TAG, "хмарне розпізнавання не запустилось");

    ESP_ERROR_CHECK(micInit());

    esp_err_t err = recognizerStart();
    if (err != ESP_OK) ESP_LOGE(TAG, "розпізнавання не запустилось: %s", esp_err_to_name(err));

    xTaskCreate(micReportTask, "micrep", 3 * 1024, NULL, 2, NULL);

    ESP_ERROR_CHECK(consoleStart());
}
