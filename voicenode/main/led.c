// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "led.h"

#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "led_strip.h"

static const char *TAG = "led";

#define FLASH_MS  600    // тривалість спалаху OK / ERR
#define BRIGHT    24     // 0..255 — щоб не сліпив
#define FADE_MS   2000   // нічник плавно гасне за останні 2 с
#define FADE_STEP 50     // крок згасання, мс

static led_strip_handle_t gStrip;
static esp_timer_handle_t gFlashTimer, gNightTimer;
static SemaphoreHandle_t gLock;

// Нічник: колір уже з яскравістю; fade — скільки кроків згасання лишилось (0 — ще світить рівно)
static volatile bool gNight;
static uint8_t gNr, gNg, gNb;
static int gFade;

static void rgb(uint8_t r, uint8_t g, uint8_t b) {
    xSemaphoreTake(gLock, portMAX_DELAY);
    if (r | g | b) {
        led_strip_set_pixel(gStrip, 0, r, g, b);
        led_strip_refresh(gStrip);
    } else {
        led_strip_clear(gStrip);
    }
    xSemaphoreGive(gLock);
}

static void show(LedState st) {
    uint8_t r = 0, g = 0, b = 0;
    switch (st) {
        case LED_LISTEN: b = BRIGHT; break;
        case LED_THINK:  r = BRIGHT; g = BRIGHT * 2 / 3; break;
        case LED_OK:     g = BRIGHT; break;
        case LED_ERR:    r = BRIGHT; break;
        default: break;
    }
    rgb(r, g, b);
}

static void flashEnd(void *arg) {
    if (!gNight) show(LED_OFF);
}

// Таймер нічника: спершу один раз — «пора гаснути», далі кроками по FADE_STEP
static void nightTick(void *arg) {
    if (!gNight) return;
    const int steps = FADE_MS / FADE_STEP;
    if (gFade == 0) {
        gFade = steps;
        esp_timer_start_periodic(gNightTimer, FADE_STEP * 1000);
    }
    if (--gFade <= 0) {
        esp_timer_stop(gNightTimer);
        gNight = false;
        rgb(0, 0, 0);
        ESP_LOGI(TAG, "нічник згас");
        return;
    }
    float k = (float)gFade / steps;
    rgb((uint8_t)(gNr * k), (uint8_t)(gNg * k), (uint8_t)(gNb * k));
}

static void nightStop(void) {
    if (!gNight) return;
    esp_timer_stop(gNightTimer);
    gNight = false;
    ESP_LOGI(TAG, "нічник вимкнено");
}

void ledSet(LedState st) {
    if (!gStrip) return;

    if (st == LED_LISTEN) nightStop();       // нова команда — нічник гасне
    else if (gNight) return;                 // нічник світить — стани не показуємо

    esp_timer_stop(gFlashTimer);
    show(st);
    if (st == LED_OK || st == LED_ERR) esp_timer_start_once(gFlashTimer, FLASH_MS * 1000);
}

// Яскравість за сприйняттям: 10 % — справді тьмяно (гама 2,2); ненульовий канал — щонайменше 1
static uint8_t scale(uint8_t c, int percent) {
    if (!c) return 0;
    float v = c * powf(percent / 100.0f, 2.2f);
    return v < 1 ? 1 : (uint8_t)lroundf(v);
}

bool ledNight(uint8_t r, uint8_t g, uint8_t b, int percent, int seconds) {
    if (!gStrip) return false;
    if (percent < 1) percent = 1;
    if (percent > 100) percent = 100;
    if (seconds < 3) seconds = 3;

    esp_timer_stop(gFlashTimer);
    esp_timer_stop(gNightTimer);
    gNr = scale(r, percent); gNg = scale(g, percent); gNb = scale(b, percent);
    gFade = 0;
    gNight = true;
    rgb(gNr, gNg, gNb);
    esp_timer_start_once(gNightTimer, (int64_t)(seconds * 1000 - FADE_MS) * 1000);
    ESP_LOGI(TAG, "нічник %u,%u,%u на %d с", gNr, gNg, gNb, seconds);
    return true;
}

void ledNightOff(void) {
    if (!gNight) return;
    nightStop();
    show(LED_OFF);
}

bool ledNightOn(void) {
    return gNight;
}

esp_err_t ledInit(int pin) {
    if (pin < 0) return ESP_OK;

    led_strip_config_t sc = {
        .strip_gpio_num = pin,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
    };
    led_strip_rmt_config_t rc = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
    };
    esp_err_t err = led_strip_new_rmt_device(&sc, &rc, &gStrip);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "WS2812 на GPIO %d не запустився: %s", pin, esp_err_to_name(err));
        gStrip = NULL;
        return err;
    }

    gLock = xSemaphoreCreateMutex();
    const esp_timer_create_args_t ta = { .callback = flashEnd, .name = "ledflash" };
    esp_timer_create(&ta, &gFlashTimer);
    const esp_timer_create_args_t tn = { .callback = nightTick, .name = "lednight" };
    esp_timer_create(&tn, &gNightTimer);

    led_strip_clear(gStrip);
    ESP_LOGI(TAG, "WS2812 на GPIO %d", pin);
    return ESP_OK;
}
