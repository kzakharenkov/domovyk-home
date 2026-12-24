// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include "lwip/sockets.h"
#include "driver/i2s_std.h"
#include "freertos/stream_buffer.h"
#include "esp_heap_caps.h"
#include "voice_out.h"
#include "voice_ota.h"      // voiceNodeIp
#include "audio_notify.h"   // audioClaimI2s, піни
#include "debug_log.h"

static StreamBufferHandle_t ring;
static volatile bool sessionOpen = false;   // з'єднання з Клавдією відкрите
static volatile bool playing = false;       // канал I2S наш
static volatile uint16_t rate = 24000;

bool voiceOutActive()
{
    return sessionOpen || playing || (ring && xStreamBufferBytesAvailable(ring));
}

/* ==== прийом ==== */

static bool readExact(int s, uint8_t* p, size_t n)
{
    while (n) {
        int k = recv(s, p, n, 0);
        if (k <= 0) return false;
        p += k;
        n -= k;
    }
    return true;
}

static void netTask(void*)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(VOICE_OUT_PORT);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (ls < 0 || bind(ls, (struct sockaddr*)&a, sizeof(a)) < 0 || listen(ls, 1) < 0) {
        debugLog(LOG_AUDIO, "[Голос] порт %d не відкрито", VOICE_OUT_PORT);
        vTaskDelete(nullptr);
    }
    uint8_t buf[1024];
    for (;;) {
        struct sockaddr_in peer;
        socklen_t pl = sizeof(peer);
        int s = accept(ls, (struct sockaddr*)&peer, &pl);
        if (s < 0) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
        char ip[16];
        inet_ntoa_r(peer.sin_addr, ip, sizeof(ip));
        const char* node = voiceNodeIp();
        if (!node[0] || strcmp(ip, node)) {
            debugLog(LOG_AUDIO, "[Голос] відхилено з'єднання з %s (Клавдія — %s)", ip, node[0] ? node : "невідома");
            close(s);
            continue;
        }
        struct timeval tv = { 5, 0 };   // Клавдія замовкла посеред фрази — не тримати з'єднання
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        uint8_t head[8];
        if (!readExact(s, head, sizeof(head)) || memcmp(head, "DVP1", 4)) {
            debugLog(LOG_AUDIO, "[Голос] невідомий заголовок від %s", ip);
            close(s);
            continue;
        }
        uint16_t r = head[4] | (head[5] << 8);
        if (r >= 8000 && r <= 48000 && !playing) rate = r;
        sessionOpen = true;
        uint32_t t0 = millis(), total = 0;
        bool odd = false;
        uint8_t carry = 0;
        bool ok = true;
        for (;;) {
            int k = recv(s, buf + (odd ? 1 : 0), sizeof(buf) - 1, 0);
            if (k <= 0) { ok = (k == 0); break; }
            if (odd) { buf[0] = carry; k++; }
            odd = k & 1;
            if (odd) carry = buf[--k];
            // Кільце повне — грається в реальному часі, місце звільниться; 10 с — програвач завис
            if (k && xStreamBufferSend(ring, buf, k, pdMS_TO_TICKS(10000)) != (size_t)k) { ok = false; break; }
            total += k;
        }
        close(s);
        sessionOpen = false;
        debugLog(LOG_AUDIO, "[Голос] прийнято %lu КБ за %lu мс%s", (unsigned long)(total / 1024),
                 (unsigned long)(millis() - t0), ok ? "" : " — обірвано");
    }
}

/* ==== відтворення ==== */

static i2s_chan_handle_t openI2s(uint16_t hz)
{
    i2s_chan_handle_t tx = nullptr;
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan.dma_desc_num = 6;
    chan.dma_frame_num = 240;     // 6 × 10 мс
    chan.auto_clear = true;       // мережа запізнилась — тиша, а не повтор
    if (i2s_new_channel(&chan, &tx, nullptr) != ESP_OK) return nullptr;
    i2s_std_config_t std = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(hz),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)AUDIO_PIN_BCLK,
            .ws = (gpio_num_t)AUDIO_PIN_LRC,
            .dout = (gpio_num_t)AUDIO_PIN_DOUT,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = { false, false, false },
        },
    };
    if (i2s_channel_init_std_mode(tx, &std) != ESP_OK || i2s_channel_enable(tx) != ESP_OK) {
        i2s_del_channel(tx);
        return nullptr;
    }
    return tx;
}

static void playTask(void*)
{
    int16_t in[240];
    int16_t st[480];
    i2s_chan_handle_t tx = nullptr;
    uint32_t idleMs = 0;
    for (;;) {
        if (!playing) {
            size_t av = xStreamBufferBytesAvailable(ring);
            if (!(av >= VOICE_OUT_PREBUF || (av && !sessionOpen))) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
            // сповіщення контролера ще грає — дочекатися кінця (файли короткі), дані чекають у кільці
            if (!audioClaimI2s(AUDIO_OWNER_VOICE)) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
            tx = openI2s(rate);
            if (!tx) {
                audioReleaseI2s(AUDIO_OWNER_VOICE);
                debugLog(LOG_AUDIO, "[Голос] I2S не відкрито — фразу відкинуто");
                xStreamBufferReset(ring);
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            playing = true;
            idleMs = 0;
        }
        size_t got = xStreamBufferReceive(ring, in, sizeof(in), pdMS_TO_TICKS(50));
        if (got) {
            size_t n = got / 2;
            for (size_t i = 0; i < n; i++) st[2 * i] = st[2 * i + 1] = in[i];
            size_t w;
            i2s_channel_write(tx, st, n * 4, &w, pdMS_TO_TICKS(1000));
            idleMs = 0;
        } else if (!sessionOpen || (idleMs += 50) >= 3000) {
            // фраза скінчилась: дограти DMA тишею й віддати I2S сповіщенням
            memset(st, 0, sizeof(st));
            size_t w;
            for (int i = 0; i < 8; i++) i2s_channel_write(tx, st, sizeof(st), &w, pdMS_TO_TICKS(100));
            i2s_channel_disable(tx);
            i2s_del_channel(tx);
            tx = nullptr;
            playing = false;
            audioReleaseI2s(AUDIO_OWNER_VOICE);
        }
    }
}

void initVoiceOut()
{
    static bool started = false;
    if (started) return;
    // xStreamBufferCreateWithCaps у ядрі 3.0.7 немає — пам'ять кільця з PSRAM вручну
    static StaticStreamBuffer_t ringCtl;
    uint8_t* mem = (uint8_t*)heap_caps_malloc(VOICE_OUT_RING + 1, MALLOC_CAP_SPIRAM);
    if (mem) ring = xStreamBufferCreateStatic(VOICE_OUT_RING, 1, mem, &ringCtl);
    if (!ring) { debugLog(LOG_AUDIO, "[Голос] немає PSRAM під кільце"); return; }
    started = true;
    // Стеки — у внутрішній пам'яті: задачі пишуть журнал, а журнал — у флеш
    xTaskCreatePinnedToCore(netTask, "voiceNet", 3072, nullptr, 4, nullptr, 0);
    xTaskCreatePinnedToCore(playTask, "voicePlay", 3072, nullptr, 6, nullptr, 0);
    debugLog(LOG_AUDIO, "[Голос] чекаю Клавдію на порту %d", VOICE_OUT_PORT);
}
