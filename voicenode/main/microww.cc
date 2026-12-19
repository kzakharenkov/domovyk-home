// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// Власне слово активації на microWakeWord: сирий звук → microfrontend (40 смуг кожні 10 мс) →
// потокова модель TFLite Micro (3 кадри за виклик) → ковзне середнє ймовірності → поріг.
// Параметри обробника — як у pymicro-features / ESPHome micro_wake_word, інакше ознаки не
// збігатимуться з тренувальними і модель «оглухне».

#include "microww.h"

#include <math.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/stream_buffer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_allocator.h"
#include "tensorflow/lite/micro/micro_resource_variable.h"
#include "tensorflow/lite/micro/schema/schema_generated.h"

extern "C" {
#include "tensorflow/lite/experimental/microfrontend/lib/frontend.h"
#include "tensorflow/lite/experimental/microfrontend/lib/frontend_util.h"
}

static const char *TAG = "microww";

extern const uint8_t modelStart[] asm("_binary_klavdia_tflite_start");

#define RATE_HZ          16000
#define STEP_SAMPLES     160          // 10 мс — крок ознак
#define FEATURES         40
#define STRIDE           3            // кадрів ознак на один виклик моделі (вхід [1, 3, 40])
#define SLIDING_WINDOW   5            // середнє по стількох викликах (як у ESPHome)
#define REFRACTORY       40           // викликів (~1,2 с) після спрацювання не слухати
#define FEATURE_SCALE    0.0390625f   // uint16 обробника → float, як у тренуванні
#define TENSOR_ARENA     (48 * 1024)
#define VAR_ARENA        1024
#define STREAM_BYTES     (RATE_HZ * 2)  // 1 с звуку

static StreamBufferHandle_t gStream;
static tflite::MicroInterpreter *gInterp;
static FrontendState gFrontend;
static float gInScale;
static int gInZero;
static float gOutScale;
static int gOutZero;

static volatile float gCutoff = 0.97f;
static volatile bool gPaused;
static volatile bool gMuted;          // грає динамік
static volatile bool gDetected;
static volatile float gDetectedProb;
static volatile float gMaxProb;

static void frontendInit(void) {
    FrontendConfig cfg;
    cfg.window.size_ms = 30;
    cfg.window.step_size_ms = 10;
    cfg.filterbank.num_channels = FEATURES;
    cfg.filterbank.lower_band_limit = 125.0f;
    cfg.filterbank.upper_band_limit = 7500.0f;
    cfg.noise_reduction.smoothing_bits = 10;
    cfg.noise_reduction.even_smoothing = 0.025f;
    cfg.noise_reduction.odd_smoothing = 0.06f;
    cfg.noise_reduction.min_signal_remaining = 0.05f;
    cfg.pcan_gain_control.enable_pcan = 1;
    cfg.pcan_gain_control.strength = 0.95f;
    cfg.pcan_gain_control.offset = 80.0f;
    cfg.pcan_gain_control.gain_bits = 21;
    cfg.log_scale.enable_log = 1;
    cfg.log_scale.scale_shift = 6;
    FrontendPopulateState(&cfg, &gFrontend, RATE_HZ);
}

static void wwTask(void *arg) {
    int16_t pcm[STEP_SAMPLES];
    float window[SLIDING_WINDOW] = {0};
    int winPos = 0;
    int frame = 0;
    int ignore = SLIDING_WINDOW;
    bool wasPaused = false;
    int64_t invokeUs = 0;
    int invokes = 0;

    TfLiteTensor *in = gInterp->input(0);
    TfLiteTensor *out = gInterp->output(0);

    for (;;) {
        size_t got = 0;
        while (got < sizeof(pcm))
            got += xStreamBufferReceive(gStream, (uint8_t *)pcm + got, sizeof(pcm) - got, portMAX_DELAY);

        // Пауза — на час фрази після WAKE; приглушено — поки грає динамік: мікрофон чує саму Клавдію,
        // і шумозаглушення та PCAN обробника підлаштувались би під гучний звук, після чого голос
        // господаря здавався б «шумом» (саме так модель глухла після відповіді)
        if (gPaused || gMuted) {
            wasPaused = true;
            continue;
        }
        if (wasPaused) {
            // Після паузи: застарілий звук з буфера — геть, обробник — до початкового стану
            // (стан потокової моделі сам оновиться за ~1 с — вікно ігнорування REFRACTORY)
            wasPaused = false;
            xStreamBufferReset(gStream);
            FrontendReset(&gFrontend);
            memset(window, 0, sizeof(window));
            frame = 0;
            ignore = REFRACTORY;
        }

        size_t read = 0;
        FrontendOutput fo = FrontendProcessSamples(&gFrontend, pcm, STEP_SAMPLES, &read);
        if (fo.size != FEATURES) continue;

        int8_t *row = in->data.int8 + frame * FEATURES;
        for (int i = 0; i < FEATURES; i++) {
            int q = (int)lroundf(fo.values[i] * FEATURE_SCALE / gInScale) + gInZero;
            row[i] = (int8_t)(q < -128 ? -128 : (q > 127 ? 127 : q));
        }
        if (++frame < STRIDE) continue;
        frame = 0;

        int64_t t0 = esp_timer_get_time();
        if (gInterp->Invoke() != kTfLiteOk) {
            ESP_LOGE(TAG, "помилка виклику моделі");
            continue;
        }
        invokeUs += esp_timer_get_time() - t0;
        if (++invokes == 1000) {
            ESP_LOGI(TAG, "виклик моделі в середньому %lld мкс", invokeUs / invokes);
        }

        float p = (out->data.uint8[0] - gOutZero) * gOutScale;
        window[winPos] = p;
        winPos = (winPos + 1) % SLIDING_WINDOW;

        float avg = 0;
        for (int i = 0; i < SLIDING_WINDOW; i++) avg += window[i];
        avg /= SLIDING_WINDOW;

        if (ignore > 0) {
            ignore--;
            continue;
        }
        if (avg > gMaxProb) gMaxProb = avg;

        if (avg > gCutoff) {
            gDetectedProb = avg;
            gDetected = true;
            memset(window, 0, sizeof(window));
            ignore = REFRACTORY;
        }
    }
}

esp_err_t microwwInit(float cutoff) {
    if (cutoff > 0) gCutoff = cutoff;

    const tflite::Model *model = tflite::GetModel(modelStart);
    if (model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGE(TAG, "версія схеми моделі %lu ≠ %d", (unsigned long)model->version(), TFLITE_SCHEMA_VERSION);
        return ESP_FAIL;
    }

    // Операції потокової моделі microWakeWord (mixednet)
    static tflite::MicroMutableOpResolver<14> resolver;
    resolver.AddAssignVariable();
    resolver.AddCallOnce();
    resolver.AddConcatenation();
    resolver.AddConv2D();
    resolver.AddDepthwiseConv2D();
    resolver.AddFullyConnected();
    resolver.AddLogistic();
    resolver.AddQuantize();
    resolver.AddReadVariable();
    resolver.AddReshape();
    resolver.AddSplitV();
    resolver.AddStridedSlice();
    resolver.AddVarHandle();

    uint8_t *arena = (uint8_t *)heap_caps_aligned_alloc(16, TENSOR_ARENA, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *varArena = (uint8_t *)heap_caps_aligned_alloc(16, VAR_ARENA, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!arena || !varArena) return ESP_ERR_NO_MEM;

    // Стан потокової моделі живе в змінних ресурсів — їм потрібен окремий розподільник
    tflite::MicroAllocator *varAlloc = tflite::MicroAllocator::Create(varArena, VAR_ARENA);
    tflite::MicroResourceVariables *vars = tflite::MicroResourceVariables::Create(varAlloc, 20);

    gInterp = new tflite::MicroInterpreter(model, resolver, arena, TENSOR_ARENA, vars);
    if (gInterp->AllocateTensors() != kTfLiteOk) {
        ESP_LOGE(TAG, "не вистачає арени (%d Б) для моделі", TENSOR_ARENA);
        return ESP_FAIL;
    }

    TfLiteTensor *in = gInterp->input(0);
    TfLiteTensor *out = gInterp->output(0);
    if (in->type != kTfLiteInt8 || in->dims->size != 3 || in->dims->data[1] != STRIDE ||
        in->dims->data[2] != FEATURES || out->type != kTfLiteUInt8) {
        ESP_LOGE(TAG, "модель має інший вхід/вихід, ніж очікується ([1,%d,%d] int8 → uint8)", STRIDE, FEATURES);
        return ESP_FAIL;
    }
    gInScale = in->params.scale;
    gInZero = in->params.zero_point;
    gOutScale = out->params.scale;
    gOutZero = out->params.zero_point;

    frontendInit();

    gStream = xStreamBufferCreateWithCaps(STREAM_BYTES, sizeof(int16_t) * STEP_SAMPLES, MALLOC_CAP_SPIRAM);
    if (!gStream) return ESP_ERR_NO_MEM;

    ESP_LOGI(TAG, "модель «%s»: арена %u Б з %d, поріг %.2f",
             MICROWW_NAME, (unsigned)gInterp->arena_used_bytes(), TENSOR_ARENA, gCutoff);

    // Стек — у PSRAM: внутрішньої пам'яті після esp-sr і Wi-Fi обмаль, а без неї не стартують
    // задачі розпізнавача. Задача не чіпає flash, тож зовнішній стек їй не заважає
    if (xTaskCreatePinnedToCoreWithCaps(wwTask, "microww", 8 * 1024, NULL, 4, NULL, 1, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "не вдалося створити задачу");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void microwwFeed(const int16_t *pcm, size_t samples) {
    if (!gStream) return;
    // Не блокуємо подачу в AFE: якщо задача не встигає — відкидаємо шматок ЦІЛИМ. Частковий запис
    // (скільки влізло) міг бути непарної довжини — тоді всі наступні відліки зсувались на байт і
    // модель назавжди «глухла» (траплялось, коли процесор зайнятий озвученням)
    size_t bytes = samples * sizeof(int16_t);
    if (xStreamBufferSpacesAvailable(gStream) >= bytes) xStreamBufferSend(gStream, pcm, bytes, 0);
}

bool microwwTakeDetection(float *prob) {
    if (!gDetected) return false;
    gDetected = false;
    if (prob) *prob = gDetectedProb;
    return true;
}

void microwwMute(bool mute) {
    gMuted = mute;
}

void microwwPause(bool pause) {
    gPaused = pause;
}

void microwwSetCutoff(float cutoff) {
    if (cutoff > 0 && cutoff < 1) gCutoff = cutoff;
}

float microwwTakeMaxProb(void) {
    float m = gMaxProb;
    gMaxProb = 0;
    return m;
}
