// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "mic.h"

#include <math.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

static const char *TAG = "mic";

#define MIC_CHUNK 256   // відліків за одне читання I2S

static i2s_chan_handle_t gRx;
static int32_t gRaw[MIC_CHUNK];

// Рівень за ~1 с: накопичуємо суму, суму квадратів і пік, раз на MIC_RATE_HZ відліків — підсумок.
// RMS рахуємо без постійної складової (DC) — вона окремо: великий DC означає проблему з даними.
static double gSum, gSumSq;
static uint32_t gCount, gClipped;
static int32_t gPeakAcc;
static volatile float gLevel = -100.0f;
static volatile float gDc = -100.0f;
static volatile float gPeak = -100.0f;
static volatile float gClip;
static volatile bool gReady;

// Перевірка формату: фактична частота (відліків за секунду) і енергія парних/непарних
// відліків — якщо драйвер віддає обидва слоти впереміш, вони сильно різнитимуться
static double gSqEven, gSqOdd;
static int64_t gWindowStartUs;
static volatile float gRateHz;
static volatile float gEvenOddDb;
static uint32_t gPairs, gPairsEqual;     // пари (2k, 2k+1) з однаковими відліками
static volatile float gDupRatio;

// ФВЧ 80 Гц (біквад Баттерворта, Q=0,707) — прибирає дрейф нуля INMP441 (~1 Гц, до -35 dBFS),
// який інакше домінує в сигналі й заважає АРП і моделям. Коефіцієнти — для 16 кГц.
static const float kHpB0 = 0.97803048f, kHpB1 = -1.95606096f, kHpB2 = 0.97803048f;
static const float kHpA1 = -1.95557824f, kHpA2 = 0.95654368f;
static float gHpX1, gHpX2, gHpY1, gHpY2;

static float highPass(float x) {
    float y = kHpB0 * x + kHpB1 * gHpX1 + kHpB2 * gHpX2 - kHpA1 * gHpY1 - kHpA2 * gHpY2;
    gHpX2 = gHpX1; gHpX1 = x;
    gHpY2 = gHpY1; gHpY1 = y;
    return y;
}

// Запис сирого звуку для діагностики (micCaptureStart)
static int16_t *gCap;
static volatile size_t gCapLen, gCapPos;

static float toDbfs(double v) {
    return v > 0.5 ? (float)(20.0 * log10(v / 32768.0)) : -100.0f;
}

esp_err_t micInit(void) {
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    esp_err_t err = i2s_new_channel(&chan, NULL, &gRx);
    if (err != ESP_OK) return err;

    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(MIC_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = MIC_PIN_SCK,
            .ws   = MIC_PIN_WS,
            .dout = I2S_GPIO_UNUSED,
            .din  = MIC_PIN_SD,
            .invert_flags = { 0 },
        },
    };
    std.slot_cfg.slot_mask = I2S_STD_SLOT_LEFT;   // L/R мікрофона — на GND

    if ((err = i2s_channel_init_std_mode(gRx, &std)) != ESP_OK) return err;
    if ((err = i2s_channel_enable(gRx)) != ESP_OK) return err;

    ESP_LOGI(TAG, "INMP441: SCK=%d WS=%d SD=%d, %d Гц", MIC_PIN_SCK, MIC_PIN_WS, MIC_PIN_SD, MIC_RATE_HZ);
    return ESP_OK;
}

esp_err_t micRead(int16_t *out, size_t samples, int shift) {
    size_t done = 0;

    while (done < samples) {
        size_t want = samples - done;
        if (want > MIC_CHUNK) want = MIC_CHUNK;

        size_t bytes = 0;
        esp_err_t err = i2s_channel_read(gRx, gRaw, want * sizeof(int32_t), &bytes, portMAX_DELAY);
        if (err != ESP_OK) return err;

        size_t n = bytes / sizeof(int32_t);
        for (size_t i = 0; i < n; i++) {
            // Фільтр — на повній точності (відлік 24 біти, зсув до 16 — після)
            float f = highPass((float)(gRaw[i] >> 8)) / (float)(1 << (shift - 8));
            int32_t v = (int32_t)lrintf(f);
            if (v > INT16_MAX)      { v = INT16_MAX; gClipped++; }
            else if (v < INT16_MIN) { v = INT16_MIN; gClipped++; }

            out[done + i] = (int16_t)v;
            gSum += v;
            gSumSq += (double)v * v;
            if ((gCount + i) & 1) {
                gSqOdd += (double)v * v;
                gPairs++;
                if (i > 0 && gRaw[i] == gRaw[i - 1]) gPairsEqual++;
            } else gSqEven += (double)v * v;

            if (gCap && gCapPos < gCapLen) gCap[gCapPos++] = (int16_t)v;
            if (abs(v) > gPeakAcc) gPeakAcc = abs(v);
        }
        done += n;
        gCount += n;

        if (gCount >= MIC_RATE_HZ) {
            double mean = gSum / gCount;
            double var = gSumSq / gCount - mean * mean;
            gLevel = toDbfs(var > 0 ? sqrt(var) : 0);
            gDc = toDbfs(fabs(mean));
            gPeak = toDbfs(gPeakAcc);
            gClip = (float)gClipped / gCount;

            int64_t now = esp_timer_get_time();
            if (gWindowStartUs) gRateHz = gCount * 1e6f / (float)(now - gWindowStartUs);
            gWindowStartUs = now;
            gEvenOddDb = (gSqEven > 0 && gSqOdd > 0) ? (float)(10.0 * log10(gSqEven / gSqOdd)) : 99.0f;

            gDupRatio = gPairs ? (float)gPairsEqual / gPairs : 0;
            gPairs = gPairsEqual = 0;

            gSum = gSumSq = gSqEven = gSqOdd = 0;
            gCount = gClipped = 0;
            gPeakAcc = 0;
            gReady = true;
        }
    }
    return ESP_OK;
}

float micLevelDbfs(void) {
    return gLevel;
}

float micClipRatio(void) {
    return gClip;
}

float micDupRatio(void) {
    return gDupRatio;
}

void micCaptureFree(void) {
    int16_t *buf = gCap;
    gCap = NULL;
    gCapLen = gCapPos = 0;
    if (buf) heap_caps_free(buf);
}

bool micCaptureStart(size_t samples) {
    if (gCap) return false;
    int16_t *buf = heap_caps_malloc(samples * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!buf) return false;
    gCapPos = 0;
    gCapLen = samples;
    gCap = buf;
    return true;
}

const int16_t *micCaptureResult(size_t *samples) {
    if (!gCap || gCapPos < gCapLen) return NULL;
    *samples = gCapLen;
    return gCap;
}

float micRateHz(void) {
    return gRateHz;
}

float micEvenOddDb(void) {
    return gEvenOddDb;
}

float micDcDbfs(void) {
    return gDc;
}

float micPeakDbfs(void) {
    return gPeak;
}

bool micLevelReady(void) {
    return gReady;
}
