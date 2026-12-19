// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "display.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "esp_heap_caps.h"
#include "esp_lcd_io_i2c.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_ssd1306.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"

#include "config.h"
#include "ctrl.h"
#include "stt.h"
#include "alarm.h"
#include "font_ua.h"
#include "remind.h"

static const char *TAG = "disp";

#define W 128
#define H 64
#define ICON 12
#define MAX_ICONS 9
// Двоколірний модуль: 48 рядків сині (годинник), 16 — жовті (тривоги); жовта смуга — внизу кадру
#define BLUE_H    48
#define ALERT_Y   (BLUE_H + 2)
#define TZ_KYIV "EET-2EEST,M3.5.0/3,M10.5.0/4"

static esp_lcd_panel_io_handle_t gIo;
static esp_lcd_panel_handle_t gPanel;
static uint8_t gFb[W * H / 8];        // рідний формат SSD1306: байт = 8 пікселів по вертикалі
static int gDx, gDy;                   // зсув проти вигорання
static volatile bool gIsNight;         // зараз нічний період (для голосових команд яскравості)
static int gLevel = -1;                // застосована яскравість 0–100 (-1 — ще не задано)

// ---------------------------------------------------------------- малювання

static void px(int x, int y) {
    x += gDx;
    y += gDy;
    if (x < 0 || x >= W || y < 0 || y >= H) return;
    gFb[(y / 8) * W + x] |= 1 << (y % 8);
}

static void line(int x0, int y0, int x1, int y1) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    for (int err = dx + dy;;) {
        px(x0, y0);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static void fillRect(int x, int y, int w, int h) {
    for (int i = 0; i < w; i++)
        for (int j = 0; j < h; j++) px(x + i, y + j);
}

// ---------------------------------------------------------------- цифри

// Великі «сегментні» цифри 22×40 зі скошеними краями сегментів
//   a
//  f b
//   g
//  e c
//   d
static const uint8_t kSeg[10] = {
    0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F,   // біти: a b c d e f g
};

static void hSeg(int x, int y, int len, int t) {
    for (int i = 0; i < t; i++) {
        int inset = abs(i - t / 2);   // скіс — сегмент звужується до країв
        fillRect(x + inset, y + i, len - 2 * inset, 1);
    }
}

static void vSeg(int x, int y, int len, int t) {
    for (int i = 0; i < t; i++) {
        int inset = abs(i - t / 2);
        fillRect(x + i, y + inset, 1, len - 2 * inset);
    }
}

static void bigDigit(int x, int y, int d) {
    const int w = 22, h = 40, t = 5;
    uint8_t s = kSeg[d % 10];
    if (s & 0x01) hSeg(x + 2, y, w - 4, t);                        // a
    if (s & 0x02) vSeg(x + w - t, y + 2, h / 2 - 2, t);            // b
    if (s & 0x04) vSeg(x + w - t, y + h / 2, h / 2 - 2, t);        // c
    if (s & 0x08) hSeg(x + 2, y + h - t, w - 4, t);                // d
    if (s & 0x10) vSeg(x, y + h / 2, h / 2 - 2, t);                // e
    if (s & 0x20) vSeg(x, y + 2, h / 2 - 2, t);                    // f
    if (s & 0x40) hSeg(x + 2, y + h / 2 - t / 2, w - 4, t);        // g
}

// Дрібні цифри 3×5 — для «+N»
static const uint16_t kSmall[10] = {
    0x7B6F, 0x2C97, 0x73E7, 0x73CF, 0x5BC9, 0x79CF, 0x79EF, 0x7249, 0x7BEF, 0x7BCF,
};

static void smallDigit(int x, int y, int d) {
    uint16_t g = kSmall[d % 10];
    for (int r = 0; r < 5; r++)
        for (int c = 0; c < 3; c++)
            if (g & (1 << (14 - r * 3 - c))) px(x + c, y + r);
}

// ---------------------------------------------------------------- значки 12×12

typedef struct { const char *name; const char *rows[ICON]; } Icon;

static const Icon kIcons[] = {
    { "plug", {
        "...#....#...", "...#....#...", "...#....#...", ".##########.", ".##########.", ".##########.",
        "..########..", "...######...", "....####....", ".....##.....", ".....##.....", ".....##....." } },
    { "power-off", {
        ".....##.....", "..#..##..#..", ".##..##..##.", "##...##...##", "#....##....#", "#..........#",
        "#..........#", "##........##", ".##......##.", "..########..", "...######...", "............" } },
    { "door-open", {
        "..########..", "..#.....###.", "..#....####.", "..#....####.", "..#....####.", "..#...#####.",
        "..#...##.##.", "..#....####.", "..#....####.", "..#....####.", "..#.....###.", "############" } },
    { "door-closed", {
        "..########..", "..########..", "..########..", "..########..", "..########..", "..######.#..",
        "..########..", "..########..", "..########..", "..########..", "..########..", "############" } },
    { "temperature-half", {
        ".....##.....", "....#..#....", "....#..#....", "....#..#....", "....#..#....", "....####....",
        "....####....", "...######...", "..########..", "..########..", "...######...", "....####...." } },
    { "tag", {
        "#######.....", "#......#....", "#.##....#...", "#.##.....#..", "#.........#.", "#..........#",
        ".#........#.", "..#......#..", "...#....#...", "....#..#....", ".....##.....", "............" } },
    { "prescription-bottle", {
        "..########..", "..########..", "...######...", "..#......#..", "..#.####.#..", "..#......#..",
        "..#.####.#..", "..#......#..", "..#.####.#..", "..#......#..", "..########..", "............" } },
    { "battery-three-quarters", {
        "............", "............", "###########.", "#.........#.", "#.######..##", "#.######..##",
        "#.######..##", "#.........#.", "###########.", "............", "............", "............" } },
    { "tachometer-alt", {
        "....####....", "..##....##..", ".#........#.", ".#.....#..#.", "#.....#....#", "#....#.....#",
        "#...##.....#", "#...##.....#", ".#........#.", "..########..", "............", "............" } },
    { "faucet", {
        "....###.....", ".....#......", "..#######...", "##########..", "##########..", "........##..",
        "........##..", "............", "........##..", "........#...", "........##..", "............" } },
    { "cat", {
        "#........#..", "##......##..", "####..####..", "##########..", "#.##..##.#..", "##########..",
        ".########...", "..######..##", ".########..#", ".########.#.", ".##.##.##...", "............" } },
    { "car", {
        "............", "...######...", "..#......#..", ".#........#.", "############", "#.########.#",
        "############", "############", ".##......##.", ".##......##.", "............", "............" } },
    { "car-battery", {
        "..##....##..", "############", "#..........#", "#..#.......#", "#.###..###.#", "#..#.......#",
        "#..........#", "#..........#", "#..........#", "############", "............", "............" } },
    { "mic", {
        "....####....", "...######...", "...######...", "...######...", "...######...", "...######...",
        ".#.######.#.", ".#..####..#.", "..#......#..", "...######...", ".....##.....", "...######..." } },
    { "!", {
        ".....##.....", "....####....", "....####....", "....####....", "....####....", ".....##.....",
        ".....##.....", ".....##.....", "............", ".....##.....", ".....##.....", "............" } },
};

// Дзвіночок 7×8 — заведено будильник: у синій частині (жовта смуга — лише для тривог)
static const char *kBell[8] = {
    "   #   ",
    "  ###  ",
    " ##### ",
    " ##### ",
    " ##### ",
    "#######",
    "       ",
    "  ###  ",
};

static void bellIcon(int x, int y) {
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 7; c++)
            if (kBell[r][c] == '#') px(x + c, y + r);
}

// Аркуш зі списком 7×8 — на сьогодні є нагадування попереду (дзвіночок — уже будильник)
static const char *kNote[8] = {
    "###### ",
    "#    ##",
    "# ### #",
    "#     #",
    "# ### #",
    "#     #",
    "# ##  #",
    "#######",
};

static void noteIcon(int x, int y) {
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 7; c++)
            if (kNote[r][c] == '#') px(x + c, y + r);
}

// ---------------------------------------------------------------- текст (font_ua.h)

static void icon(int x, int y, const char *name);

static uint32_t nextCp(const char **s) {
    const unsigned char *p = (const unsigned char *)*s;
    uint32_t cp = *p++;
    int more = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
    if (more) cp &= 0x3F >> more;
    for (; more && (*p & 0xC0) == 0x80; more--) cp = (cp << 6) | (*p++ & 0x3F);
    *s = (const char *)p;
    return cp;
}

static const FontGlyph *glyphOf(uint32_t cp) {
    int lo = 0, hi = sizeof(kFontGlyphs) / sizeof(kFontGlyphs[0]) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (kFontGlyphs[mid].cp == cp) return &kFontGlyphs[mid];
        if (kFontGlyphs[mid].cp < cp) lo = mid + 1;
        else hi = mid - 1;
    }
    return cp == '?' ? NULL : glyphOf('?');   // немає в шрифті — «?»
}

static int textWidth(const char *s) {
    int w = 0;
    while (*s) {
        const FontGlyph *g = glyphOf(nextCp(&s));
        if (g) w += g->w;
    }
    return w;
}

// Рядок з x; стовпці лівіше minX не малюються (там значок мікрофона)
static void drawText(int x, int y, const char *s, int minX) {
    while (*s && x < W) {
        const FontGlyph *g = glyphOf(nextCp(&s));
        if (!g) continue;
        for (int c = 0; c < g->w; c++, x++) {
            if (x < minX || x >= W) continue;
            uint16_t bits = kFontCols[g->off + c];
            for (int r = 0; r < FONT_H; r++) if (bits & (1 << r)) px(x, y + r);
        }
    }
}

// Нагадування, що спрацювало, — у жовтій смузі замість значків тривог; довге — біжить по колу
static int gScroll;

static void drawReminder(const char *text) {
    int x0 = 0;
    if (sttRecording()) { icon(0, ALERT_Y, "mic"); x0 = ICON + 2; }
    const int y = BLUE_H + 1, gap = 24;
    int tw = textWidth(text);
    if (tw <= W - x0) { drawText(x0, y, text, x0); return; }
    int off = gScroll % (tw + gap);
    drawText(x0 - off, y, text, x0);
    drawText(x0 - off + tw + gap, y, text, x0);
    gScroll += 3;
}

static void icon(int x, int y, const char *name) {
    const Icon *ic = &kIcons[sizeof(kIcons) / sizeof(kIcons[0]) - 1];   // незнайома — «!»
    for (size_t i = 0; i < sizeof(kIcons) / sizeof(kIcons[0]); i++)
        if (!strcmp(kIcons[i].name, name)) { ic = &kIcons[i]; break; }
    for (int r = 0; r < ICON; r++)
        for (int c = 0; c < ICON; c++)
            if (ic->rows[r][c] == '#') px(x + c, y + r);
}

// ---------------------------------------------------------------- циферблат

// Нічого не блимає й не біжить щосекунди (двокрапка, секундна точка) — у спальні це дратує вночі
static void drawDigital(const struct tm *t) {
    const int y = (BLUE_H - 40) / 2;   // цифри 40 px — по центру синьої частини
    bigDigit(2, y, t->tm_hour / 10);
    bigDigit(28, y, t->tm_hour % 10);
    fillRect(61, y + 10, 5, 5);
    fillRect(61, y + 26, 5, 5);
    bigDigit(76, y, t->tm_min / 10);
    bigDigit(102, y, t->tm_min % 10);
}

static void drawAlerts(void) {
    static char icons[MAX_ICONS + 4][CTRL_ICON_MAX];
    int n = ctrlAlerts(icons, MAX_ICONS + 4);
    int x = 0;
    if (sttRecording()) { icon(x, ALERT_Y, "mic"); x += ICON + 2; }
    int room = (W - x) / (ICON + 2);
    int shown = n <= room ? n : room - 1;   // не вміщаються — останнє місце під «+N»
    for (int i = 0; i < shown; i++, x += ICON + 2) icon(x, ALERT_Y, icons[i]);
    if (n > shown) {
        line(x + 1, ALERT_Y + 6, x + 3, ALERT_Y + 6);
        line(x + 2, ALERT_Y + 5, x + 2, ALERT_Y + 7);
        int rest = n - shown;
        if (rest >= 10) { smallDigit(x + 5, ALERT_Y + 4, rest / 10); x += 4; }
        smallDigit(x + 5, ALERT_Y + 4, rest % 10);
    }
}

// ---------------------------------------------------------------- яскравість і час

static void cmd(uint8_t c, uint8_t v) {
    esp_lcd_panel_io_tx_param(gIo, c, &v, 1);
}

// Яскравість 0–100. Лише контрастом SSD1306 змінює яскравість дуже вузько, основне — заряд пікселя
// (pre-charge) і VCOMH. Тому три рівні щаблі живлення: 0–33 — найтемніший (мінімум матриці),
// 34–66 — середній, 67–100 — яскравий; усередині щабля контраст росте від 0x08 до 0xFF.
// (Раніше найтемніший щабель був лише при 0, а 1–49 світили однаково яскраво.)
static void setLevel(int level) {
    if (gLevel == level) return;
    gLevel = level;
    static const uint8_t kPre[3] = { 0x11, 0x22, 0xF1 }, kVcom[3] = { 0x00, 0x20, 0x40 };
    static const int kLo[3] = { 0, 34, 67 }, kHi[3] = { 33, 66, 100 };
    int tier = level <= 33 ? 0 : level <= 66 ? 1 : 2;
    int contrast = 0x08 + (level - kLo[tier]) * (0xFF - 0x08) / (kHi[tier] - kLo[tier]);
    if (level == 0) contrast = 0;                                 // абсолютний мінімум
    cmd(0x81, (uint8_t)contrast);                                 // контраст
    cmd(0xD9, kPre[tier]);                                        // pre-charge
    cmd(0xDB, kVcom[tier]);                                       // VCOMH
    ESP_LOGI(TAG, "яскравість: %d (щабель %d, контраст %d)", level, tier, contrast);
}

bool displayIsNight(void) {
    return gIsNight;
}

static volatile int gNowLevel = -1;     // тимчасова яскравість; -1 — з налаштувань
static volatile bool gNowNight;         // для якого періоду її задано

void displayBrightNow(int level) {
    gNowNight = gIsNight;
    gNowLevel = level < 0 ? 0 : level > 100 ? 100 : level;
}

int displayBrightCurrent(void) {
    return gLevel < 0 ? 0 : gLevel;
}

static bool timeValid(void) {
    return time(NULL) > 1700000000;   // після 2023 — значить, час уже є
}

static void displayTask(void *arg) {
    int lastMin = -1, shift = 0;
    static const int8_t kShift[][2] = { {0, 0}, {1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}, {0, -1}, {1, -1} };

    for (;;) {
        int nightStart = 23, nightEnd = 8;
        int64_t ctrlUtc;
        bool haveCtrl = ctrlLocalTime(&ctrlUtc, &nightStart, &nightEnd);
        // Немає NTP — беремо час контролера
        if (!timeValid() && haveCtrl && ctrlUtc > 1700000000) {
            struct timeval tv = { .tv_sec = ctrlUtc };
            settimeofday(&tv, NULL);
            ESP_LOGI(TAG, "час — з контролера");
        }

        time_t now = time(NULL);
        struct tm t;
        localtime_r(&now, &t);

        bool night = nightStart > nightEnd ? (t.tm_hour >= nightStart || t.tm_hour < nightEnd)
                                           : (t.tm_hour >= nightStart && t.tm_hour < nightEnd);
        gIsNight = timeValid() && night;

        // Проти вигорання — раз на хвилину зсув по колу на 1 px
        if (t.tm_min != lastMin) {
            lastMin = t.tm_min;
            shift = (shift + 1) % (int)(sizeof(kShift) / sizeof(kShift[0]));
            gDx = kShift[shift][0];
            gDy = kShift[shift][1];
        }

        VoiceConfig *c = configLock();
        int level = gIsNight ? c->brightNight : c->brightDay;
        configUnlock(false);
        if (gNowLevel >= 0 && gNowNight != gIsNight) gNowLevel = -1;   // день чи ніч змінились
        if (gNowLevel >= 0) level = gNowLevel;
        setLevel(level);

        memset(gFb, 0, sizeof(gFb));
        static char show[REMIND_TEXT_MAX];
        bool showing = remindShowText(show, sizeof(show));
        if (showing) drawReminder(show);
        else { gScroll = 0; drawAlerts(); }
        if (!timeValid()) {
            // часу ще немає — риски замість цифр
            hSeg(8, BLUE_H / 2 - 2, 40, 5);
            hSeg(80, BLUE_H / 2 - 2, 40, 5);
        } else drawDigital(&t);
        // над двокрапкою (цифри 4–43, двокрапка з 14)
        if (timeValid() && alarmAnyEnabled()) bellIcon(60, 4);
        // під двокрапкою
        if (timeValid() && remindAnyToday()) noteIcon(60, 38);
        esp_lcd_panel_draw_bitmap(gPanel, 0, 0, W, H, gFb);

        vTaskDelay(pdMS_TO_TICKS(showing ? 100 : 500));   // рядок біжить — частіше
    }
}

esp_err_t displayInit(void) {
    // Київський час з NTP (перехід на літній/зимовий — за правилом TZ)
    setenv("TZ", TZ_KYIV, 1);
    tzset();
    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&sntp);

    i2c_master_bus_config_t bus = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = DISP_PIN_SDA,
        .scl_io_num = DISP_PIN_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t busHandle;
    esp_err_t err = i2c_new_master_bus(&bus, &busHandle);
    if (err != ESP_OK) return err;

    esp_lcd_panel_io_i2c_config_t io = {
        .dev_addr = 0x3C,
        .scl_speed_hz = 400000,
        .control_phase_bytes = 1,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .dc_bit_offset = 6,
    };
    if ((err = esp_lcd_new_panel_io_i2c(busHandle, &io, &gIo)) != ESP_OK) return err;

    esp_lcd_panel_ssd1306_config_t ssd = { .height = H };
    esp_lcd_panel_dev_config_t dev = { .bits_per_pixel = 1, .reset_gpio_num = -1, .vendor_config = &ssd };
    if ((err = esp_lcd_new_panel_ssd1306(gIo, &dev, &gPanel)) != ESP_OK) return err;
    if ((err = esp_lcd_panel_reset(gPanel)) != ESP_OK) return err;
    if ((err = esp_lcd_panel_init(gPanel)) != ESP_OK) {
        ESP_LOGW(TAG, "SSD1306 не відповідає на 0x3C (SDA %d, SCL %d) — дисплей вимкнено", DISP_PIN_SDA, DISP_PIN_SCL);
        return err;
    }
    esp_lcd_panel_disp_on_off(gPanel, true);

    // Стек — у PSRAM: задача не пише flash
    if (xTaskCreatePinnedToCoreWithCaps(displayTask, "disp", 4 * 1024, NULL, 2, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;
    ESP_LOGI(TAG, "SSD1306 128×64: SDA %d, SCL %d", DISP_PIN_SDA, DISP_PIN_SCL);
    return ESP_OK;
}
