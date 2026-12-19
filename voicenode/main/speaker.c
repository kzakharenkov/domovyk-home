// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "speaker.h"

#include <math.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "spk";

// 40 с звуку в PSRAM (~1,9 МБ). Без «міркувань» Gemini шле звук швидше, ніж він грає: з буфером на 2 с обробник
// WebSocket блокувався в spkWrite, а дані з мережі накопичувались у буферах Wi-Fi/lwIP у внутрішній пам'яті
// (мінімум вільної падав до 2 КБ на брифі новин)
#define STREAM_BYTES   (SPK_RATE_HZ * 2 * 40)
#define CHUNK          480                      // відліків за один запис у I2S (20 мс)

static i2s_chan_handle_t gTx;
static StreamBufferHandle_t gStream;
static SemaphoreHandle_t gLock;          // один потік звуку за раз
static volatile bool gOpen;              // Begin..End
static volatile bool gPlaying;           // підсилювач увімкнено
static volatile int64_t gLastUs;         // коли востаннє грав
static volatile int gGain = 218;         // гучність у 1/256 (85 %)
#define LEAD_SHORT     (SPK_RATE_HZ * 2 * 2)   // звичайний потік: у черзі не більше 2 с (будильник міняє гучність
                                                // між шматками й зупиняється одразу — йому потрібне гальмування)
static volatile size_t gLead = LEAD_SHORT;

static void renderChimes(void);

void spkSetVolume(int volume) {
    if (volume < 0) volume = 0;
    if (volume > 100) volume = 100;
    // Лінійно: квадратична шкала на 60 % давала лише 0,36 амплітуди — надто тихо для 3-Вт динаміка
    gGain = volume * 256 / 100;
}

static void ampOn(bool on) {
    gpio_set_level(SPK_PIN_SD, on);
    gPlaying = on;
}

// Фільтр верхніх частот 200 Гц (Баттерворт 2-го порядку): маленький динамік на басах робить великий
// хід котушки й хрипить, а розбірливості голосу ці частоти не додають
#define HPF_HZ 200.0f
static float hb0, hb1, hb2, ha1, ha2, hx1, hx2, hy1, hy2;

static void hpfInit(void) {
    float w = 2.0f * (float)M_PI * HPF_HZ / SPK_RATE_HZ, c = cosf(w), al = sinf(w) / (2.0f * 0.7071f);
    float a0 = 1 + al;
    hb0 = (1 + c) / 2 / a0;
    hb1 = -(1 + c) / a0;
    hb2 = (1 + c) / 2 / a0;
    ha1 = -2 * c / a0;
    ha2 = (1 - al) / a0;
}

static inline float hpf(float x) {
    float y = hb0 * x + hb1 * hx1 + hb2 * hx2 - ha1 * hy1 - ha2 * hy2;
    hx2 = hx1; hx1 = x;
    hy2 = hy1; hy1 = y;
    return y;
}

// Стерео: той самий відлік у лівий і правий слот — MAX98357A грає лівий (SD високий) або суміш
// (SD вільний), а в якому слоті ESP32 віддає «моно», від версії IDF залежить
static void writeI2s(const int16_t *pcm, size_t n) {
    int16_t buf[CHUNK * 2];
    while (n) {
        size_t k = n < CHUNK ? n : CHUNK;
        float g = gGain / 256.0f;
        for (size_t i = 0; i < k; i++) {
            float v = hpf(pcm[i]) * g;
            buf[2 * i] = buf[2 * i + 1] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
        }
        size_t done;
        i2s_channel_write(gTx, buf, k * 2 * sizeof(int16_t), &done, portMAX_DELAY);
        pcm += k;
        n -= k;
    }
    gLastUs = esp_timer_get_time();
}

static void silence(int ms) {
    int16_t z[CHUNK * 2] = {0};
    for (int left = SPK_RATE_HZ * ms / 1000; left > 0; left -= CHUNK) {
        size_t done;
        i2s_channel_write(gTx, z, (left < CHUNK ? left : CHUNK) * 2 * sizeof(int16_t), &done, portMAX_DELAY);
    }
}

// Задача відтворення: бере з потоку і пише в I2S
static void spkTask(void *arg) {
    int16_t pcm[CHUNK];
    for (;;) {
        // Перед стартом — накопичити ~300 мс, щоб мережеві паузи не рвали звук (150 мс бракувало)
        if (!gPlaying && gOpen && xStreamBufferBytesAvailable(gStream) < SPK_RATE_HZ * 2 * 300 / 1000) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        size_t got = xStreamBufferReceive(gStream, pcm, sizeof(pcm), pdMS_TO_TICKS(100));
        if (got) {
            if (!gPlaying) {
                ampOn(true);
                silence(20);   // підсилювач прокидається — щоб не з'їв початок
            }
            writeI2s(pcm, got / sizeof(int16_t));
        } else if (gPlaying && !gOpen) {
            silence(40);       // дограти DMA, потім вимкнути — без клацання
            ampOn(false);
            gLastUs = esp_timer_get_time();
        }
    }
}

esp_err_t spkInit(void) {
    gpio_config_t sd = { .pin_bit_mask = 1ULL << SPK_PIN_SD, .mode = GPIO_MODE_OUTPUT };
    gpio_config(&sd);
    gpio_set_level(SPK_PIN_SD, 0);

    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    chan.auto_clear = true;   // нема даних — тиша, а не повтор останнього шматка
    esp_err_t err = i2s_new_channel(&chan, &gTx, NULL);
    if (err != ESP_OK) return err;

    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SPK_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = SPK_PIN_BCLK,
            .ws = SPK_PIN_LRC,
            .dout = SPK_PIN_DIN,
            .din = I2S_GPIO_UNUSED,
        },
    };
    if ((err = i2s_channel_init_std_mode(gTx, &std)) != ESP_OK) return err;
    if ((err = i2s_channel_enable(gTx)) != ESP_OK) return err;

    gLock = xSemaphoreCreateMutex();
    gStream = xStreamBufferCreateWithCaps(STREAM_BYTES, 1, MALLOC_CAP_SPIRAM);
    if (!gLock || !gStream) return ESP_ERR_NO_MEM;

    // Стек — у PSRAM (задача не пише flash)
    if (xTaskCreatePinnedToCoreWithCaps(spkTask, "spk", 4 * 1024, NULL, 6, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;

    hpfInit();
    renderChimes();
    ESP_LOGI(TAG, "MAX98357A: BCLK %d, LRC %d, DIN %d, SD %d", SPK_PIN_BCLK, SPK_PIN_LRC, SPK_PIN_DIN, SPK_PIN_SD);
    return ESP_OK;
}

void spkBegin(void) {
    xSemaphoreTake(gLock, portMAX_DELAY);
    gLead = LEAD_SHORT;
    gOpen = true;
    gLastUs = esp_timer_get_time();
}

void spkBeginLong(void) {
    spkBegin();
    gLead = STREAM_BYTES;
}

bool spkWrite(const int16_t *pcm, size_t samples) {
    if (!gOpen) return false;
    const uint8_t *p = (const uint8_t *)pcm;
    size_t left = samples * sizeof(int16_t);
    while (left) {
        size_t part = left;
        if (gLead < STREAM_BYTES) {
            // Короткий запас: чекати, поки в черзі стане менше gLead, і писати шматками до 100 мс
            for (int w = 0; w < 300 && xStreamBufferBytesAvailable(gStream) > gLead; w++) vTaskDelay(pdMS_TO_TICKS(10));
            if (part > SPK_RATE_HZ * 2 / 10) part = SPK_RATE_HZ * 2 / 10;
        }
        size_t sent = xStreamBufferSend(gStream, p, part, pdMS_TO_TICKS(2000));
        if (!sent) return false;
        p += sent;
        left -= sent;
    }
    gLastUs = esp_timer_get_time();
    return true;
}

void spkEnd(void) {
    gOpen = false;
    // дочекатися, поки задача дограє й вимкне підсилювач (до 60 с: у буфері буває 30+ с брифу, а 6 с
    // відпускали динамік раніше, ніж дограв звук)
    for (int i = 0; i < 3000 && (xStreamBufferBytesAvailable(gStream) || gPlaying); i++) vTaskDelay(pdMS_TO_TICKS(20));
    gLastUs = esp_timer_get_time();
    xSemaphoreGive(gLock);
}

bool spkActive(int hangMs) {
    return gOpen || gPlaying || esp_timer_get_time() - gLastUs < (int64_t)hangMs * 1000;
}


// ---------------------------------------------------------------- дзвіночки

// Нота дзвіночка: основний тон + нецілі обертони (як у металофона), м'яка атака й згасання
typedef struct { float hz; int startMs; float amp; } Note;

static void bell(float *mix, int n, const Note *note) {
    static const float kPartial[] = { 1.0f, 2.76f, 5.40f };   // обертони дзвона
    static const float kLevel[]   = { 1.0f, 0.35f, 0.12f };
    static const float kDecay[]   = { 3.5f, 6.0f, 10.0f };    // вищі згасають швидше, 1/с
    int start = SPK_RATE_HZ * note->startMs / 1000;
    int attack = SPK_RATE_HZ * 4 / 1000;                       // 4 мс — без клацання
    for (int i = start; i < n; i++) {
        float t = (float)(i - start) / SPK_RATE_HZ;
        float env = i - start < attack ? (float)(i - start) / attack : 1.0f;
        float v = 0;
        for (int k = 0; k < 3; k++) {
            float hz = note->hz * kPartial[k];
            if (hz >= SPK_RATE_HZ / 2) continue;
            v += kLevel[k] * expf(-kDecay[k] * t) * sinf(2.0f * (float)M_PI * hz * t);
        }
        mix[i] += note->amp * env * v;
    }
}

// Сигнали рахуються один раз на старті (синтез ~0,1 с — після WAKE це затримало б запис фрази)
static int16_t *gChime[3];
static int gChimeLen[3];

static void renderChimes(void) {
    // «Чарівний» висхідний арпеджіо — слухаю; низхідні нижчі — не почула / помилка
    static const Note kWake[]   = { {1046.5f, 0, 0.55f}, {1318.5f, 70, 0.5f}, {1568.0f, 140, 0.5f}, {2093.0f, 210, 0.3f} };
    static const Note kUnsure[] = { {1318.5f, 0, 0.55f}, {1046.5f, 120, 0.55f} };
    static const Note kError[]  = { {659.3f, 0, 0.6f}, {523.3f, 160, 0.6f}, {392.0f, 320, 0.6f} };
    static const struct { const Note *notes; int count, lenMs; } kChime[3] = {
        [SPK_BEEP_WAKE] = { kWake, 4, 900 }, [SPK_BEEP_ERROR] = { kError, 3, 1100 }, [SPK_BEEP_UNSURE] = { kUnsure, 2, 900 },
    };
    for (int b = 0; b < 3; b++) {
        int n = SPK_RATE_HZ * kChime[b].lenMs / 1000;
        float *mix = heap_caps_calloc(n, sizeof(float), MALLOC_CAP_SPIRAM);
        int16_t *pcm = heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        if (!mix || !pcm) { free(mix); free(pcm); continue; }
        for (int i = 0; i < kChime[b].count; i++) bell(mix, n, &kChime[b].notes[i]);
        // Ноти накладаються — нормуємо за піком до 70 % шкали (без цього сума обрізалась і хрипіла)
        float peak = 1e-6f;
        for (int i = 0; i < n; i++) if (fabsf(mix[i]) > peak) peak = fabsf(mix[i]);
        float scale = 0.7f * 32767.0f / peak;
        for (int i = 0; i < n; i++) {
            float fade = i > n - SPK_RATE_HZ / 20 ? (float)(n - i) / (SPK_RATE_HZ / 20) : 1.0f;   // хвіст 50 мс
            float v = mix[i] * fade * scale;
            pcm[i] = v > 32767 ? 32767 : (v < -32768 ? -32768 : (int16_t)v);
        }
        free(mix);
        gChime[b] = pcm;
        gChimeLen[b] = n;
    }
}

void spkBeep(SpkBeep b) {
    if (b < 0 || b > 2 || !gChime[b]) return;
    // Не чекаємо, поки дограє: звук іде в потік, далі його грає spkTask. Якщо зараз звучить
    // мова — сигнал пропускаємо
    if (xSemaphoreTake(gLock, 0) != pdTRUE) return;
    gLead = LEAD_SHORT;
    gOpen = true;
    spkWrite(gChime[b], gChimeLen[b]);
    gOpen = false;
    xSemaphoreGive(gLock);
}

// ---------------------------------------------------------------- діагностика

// Чистий тон 440 Гц 1,5 с на половині шкали, повз гучність; swap — поміняти BCLK і LRC місцями,
// bits32 — 32-бітні слоти. Після тесту — назад звичайні піни й 16 біт
void spkTest(bool swap, bool bits32) {
    xSemaphoreTake(gLock, portMAX_DELAY);
    i2s_channel_disable(gTx);
    i2s_std_gpio_config_t g = {
        .mclk = I2S_GPIO_UNUSED,
        .bclk = swap ? SPK_PIN_LRC : SPK_PIN_BCLK,
        .ws = swap ? SPK_PIN_BCLK : SPK_PIN_LRC,
        .dout = SPK_PIN_DIN,
        .din = I2S_GPIO_UNUSED,
    };
    i2s_channel_reconfig_std_gpio(gTx, &g);
    i2s_std_slot_config_t sl = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
        bits32 ? I2S_DATA_BIT_WIDTH_32BIT : I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    i2s_channel_reconfig_std_slot(gTx, &sl);
    i2s_channel_enable(gTx);
    printf("TONE 440 Гц, %s, %s слоти\n", swap ? "BCLK↔LRC поміняно" : "піни як є", bits32 ? "32-бітні" : "16-бітні");

    ampOn(true);
    void *buf = heap_caps_malloc(CHUNK * 2 * 4, MALLOC_CAP_SPIRAM);
    int total = SPK_RATE_HZ * 3 / 2;
    for (int done = 0; buf && done < total; done += CHUNK) {
        for (int i = 0; i < CHUNK; i++) {
            float v = 0.5f * sinf(2.0f * (float)M_PI * 440.0f * (done + i) / SPK_RATE_HZ);
            if (bits32) ((int32_t *)buf)[2 * i] = ((int32_t *)buf)[2 * i + 1] = (int32_t)(v * 2147483647.0f);
            else ((int16_t *)buf)[2 * i] = ((int16_t *)buf)[2 * i + 1] = (int16_t)(v * 32767.0f);
        }
        size_t w;
        i2s_channel_write(gTx, buf, CHUNK * 2 * (bits32 ? 4 : 2), &w, portMAX_DELAY);
    }
    free(buf);
    silence(50);
    ampOn(false);

    i2s_channel_disable(gTx);
    i2s_std_gpio_config_t g0 = { .mclk = I2S_GPIO_UNUSED, .bclk = SPK_PIN_BCLK, .ws = SPK_PIN_LRC,
                                 .dout = SPK_PIN_DIN, .din = I2S_GPIO_UNUSED };
    i2s_channel_reconfig_std_gpio(gTx, &g0);
    i2s_std_slot_config_t sl0 = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO);
    i2s_channel_reconfig_std_slot(gTx, &sl0);
    i2s_channel_enable(gTx);
    gLastUs = esp_timer_get_time();
    xSemaphoreGive(gLock);
}
