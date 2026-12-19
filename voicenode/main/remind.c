// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "remind.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "alarm.h"
#include "config.h"
#include "speaker.h"
#include "stt.h"
#include "tts.h"
#include "tts_cache.h"

static const char *TAG = "remind";

#define REMIND_FILE  CFG_BASE "/reminders.json"
#define REMIND_TMP   CFG_BASE "/reminders.tmp"

typedef struct {
    bool     used;
    bool     fired;            // уже прозвучало (або пропущене в інший день)
    uint32_t id;               // rN — не зсувається після видалення інших
    int64_t  at;               // UTC
    int64_t  renderTry;        // коли знову пробувати синтезувати наперед (лише в ОЗП)
    char     text[REMIND_TEXT_MAX];
} Reminder;

// PSRAM: 30 × ~150 Б у .bss забирали 4,5 КБ внутрішньої пам'яті (її на ноді ~10 КБ)
static Reminder *gList;
static uint32_t gNextId = 1;
static SemaphoreHandle_t gMx;
static volatile bool gSavePending;
static char gShow[REMIND_TEXT_MAX];
static volatile int64_t gShowUntil;

static const char *kWday[] = { "нд", "пн", "вт", "ср", "чт", "пт", "сб" };
static const char *kWdayAcc[] = { "у неділю", "у понеділок", "у вівторок", "у середу", "у четвер", "у п'ятницю",
                                  "у суботу" };
static const char *kWdayFull[] = { "неділя", "понеділок", "вівторок", "середа", "четвер", "п'ятниця", "субота" };
static const char *kMonthGen[] = { "січня", "лютого", "березня", "квітня", "травня", "червня", "липня", "серпня",
                                   "вересня", "жовтня", "листопада", "грудня" };

static bool timeValid(time_t now) {
    return now > 1700000000;
}

// ---------------------------------------------------------------- дати

// Північ того самого місцевого дня
static time_t midnight(time_t t) {
    struct tm m;
    localtime_r(&t, &m);
    m.tm_hour = m.tm_min = m.tm_sec = 0;
    m.tm_isdst = -1;
    return mktime(&m);
}

// На скільки днів at пізніше за now (за календарем, не за 24 год)
static int dayDiff(time_t at, time_t now) {
    double d = difftime(midnight(at), midnight(now)) / 86400.0;
    return (int)(d < 0 ? d - 0.5 : d + 0.5);
}

// «сьогодні», «завтра», «у п'ятницю, 20 листопада»
static void dayWord(time_t at, time_t now, char *out, size_t size) {
    int d = dayDiff(at, now);
    struct tm t;
    localtime_r(&at, &t);
    if (cfgReplyEn()) {
        static const char *const kDayEn[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
        static const char *const kMonEn[] = { "January", "February", "March", "April", "May", "June", "July", "August",
                                              "September", "October", "November", "December" };
        if (d == 0) snprintf(out, size, "today");
        else if (d == 1) snprintf(out, size, "tomorrow");
        else if (d == 2) snprintf(out, size, "the day after tomorrow");
        else if (d == -1) snprintf(out, size, "yesterday");
        else snprintf(out, size, "on %s, %s %d", kDayEn[t.tm_wday], kMonEn[t.tm_mon], t.tm_mday);
        return;
    }
    if (d == 0) snprintf(out, size, "сьогодні");
    else if (d == 1) snprintf(out, size, "завтра");
    else if (d == 2) snprintf(out, size, "післязавтра");
    else if (d == -1) snprintf(out, size, "учора");
    else snprintf(out, size, "%s, %d %s", kWdayAcc[t.tm_wday], t.tm_mday, kMonthGen[t.tm_mon]);
}

static void hhmm(time_t at, char *out, size_t size) {
    struct tm t;
    localtime_r(&at, &t);
    snprintf(out, size, "%02d:%02d", t.tm_hour, t.tm_min);
}

// Що звучить: «Нагадування: Подзвонити Михайлу.» (ця ж фраза — ключ кешу озвучення)
static void phraseOf(const Reminder *r, char *out, size_t size) {
    size_t n = strlen(r->text);
    bool dot = n && strchr(".!?", r->text[n - 1]);
    snprintf(out, size, cfgReplyEn() ? "Reminder: %s%s" : "Нагадування: %s%s", r->text, dot ? "" : ".");
}

// ---------------------------------------------------------------- файл

static void saveJob(void) {
    vTaskDelay(pdMS_TO_TICKS(300));   // кілька змін поспіль — одним записом
    gSavePending = false;
    cJSON *root = cJSON_CreateObject();
    xSemaphoreTake(gMx, portMAX_DELAY);
    cJSON_AddNumberToObject(root, "next", gNextId);
    cJSON *items = cJSON_AddArrayToObject(root, "items");
    for (int i = 0; i < REMIND_MAX; i++) {
        const Reminder *r = &gList[i];
        if (!r->used) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", r->id);
        cJSON_AddNumberToObject(o, "at", (double)r->at);
        cJSON_AddStringToObject(o, "text", r->text);
        cJSON_AddBoolToObject(o, "fired", r->fired);
        cJSON_AddItemToArray(items, o);
    }
    xSemaphoreGive(gMx);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return;
    // Через тимчасовий файл і rename — обрив живлення не лишить половину файлу
    FILE *f = fopen(REMIND_TMP, "wb");
    bool ok = f && fwrite(json, 1, strlen(json), f) == strlen(json);
    if (f) ok = (fclose(f) == 0) && ok;
    free(json);
    if (ok) {
        remove(REMIND_FILE);
        ok = rename(REMIND_TMP, REMIND_FILE) == 0;
    }
    if (!ok) ESP_LOGE(TAG, "не вдалось зберегти %s", REMIND_FILE);
}

// Запис flash — лише задачею кешу озвучення (стек у внутрішній пам'яті)
static void saveLater(void) {
    if (gSavePending) return;
    gSavePending = true;
    if (!ttsCacheRunJob(saveJob)) {
        gSavePending = false;
        ESP_LOGE(TAG, "черга запису повна — нагадування не збережено");
    }
}

static void load(void) {
    FILE *f = fopen(REMIND_FILE, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = len > 0 && len < 64 * 1024 ? malloc(len + 1) : NULL;
    if (!buf || fread(buf, 1, len, f) != (size_t)len) { free(buf); fclose(f); return; }
    fclose(f);
    buf[len] = 0;
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    cJSON *next = cJSON_GetObjectItem(root, "next");
    if (cJSON_IsNumber(next) && next->valuedouble >= 1) gNextId = (uint32_t)next->valuedouble;
    int n = 0;
    cJSON *o;
    cJSON_ArrayForEach(o, cJSON_GetObjectItem(root, "items")) {
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(o, "text"));
        cJSON *id = cJSON_GetObjectItem(o, "id"), *at = cJSON_GetObjectItem(o, "at");
        if (n >= REMIND_MAX || !text || !cJSON_IsNumber(id) || !cJSON_IsNumber(at)) continue;
        Reminder *r = &gList[n++];
        r->used = true;
        r->id = (uint32_t)id->valuedouble;
        r->at = (int64_t)at->valuedouble;
        r->fired = cJSON_IsTrue(cJSON_GetObjectItem(o, "fired"));
        strlcpy(r->text, text, sizeof(r->text));
        if (r->id >= gNextId) gNextId = r->id + 1;
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "нагадувань: %d", n);
}

// ---------------------------------------------------------------- спрацювання

static bool idle(void) {
    return !sttBusy() && !sttRecording() && !alarmRinging();
}

static bool exists(uint32_t id) {
    bool found = false;
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 0; i < REMIND_MAX && !found; i++) found = gList[i].used && gList[i].id == id;
    xSemaphoreGive(gMx);
    return found;
}

// Сигнал і фраза двічі. Між повтореннями людина заговорила до Клавдії — вона вже чула, другого
// разу немає. Нагадування прибрали, поки чекало, — теж
static void announce(uint32_t id, const char *phrase) {
    for (int rep = 0; rep < 2; rep++) {
        bool talked = false;
        if (rep) {
            for (int w = 0; w < REMIND_REPEAT_S * 10; w++) {
                vTaskDelay(pdMS_TO_TICKS(100));
                if (sttRecording()) talked = true;
            }
        }
        while (!idle()) {
            if (sttRecording()) talked = true;
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        if (talked) { printf("НАГАДУВАННЯ другий раз не звучить — була розмова з Клавдією\n"); return; }
        if (!exists(id)) return;
        int tries = 0;
        while (!sttRemind(phrase) && ++tries < 50) vTaskDelay(pdMS_TO_TICKS(200));
        if (tries >= 50) { printf("НАГАДУВАННЯ озвучення зайняте — лише дисплей\n"); return; }
        while (sttBusy()) vTaskDelay(pdMS_TO_TICKS(200));
    }
}

// Найраніше непрозвучале, чий час настав; -1 — немає
static int dueIndex(time_t now) {
    int best = -1;
    for (int i = 0; i < REMIND_MAX; i++) {
        const Reminder *r = &gList[i];
        if (r->used && !r->fired && r->at <= now && (best < 0 || r->at < gList[best].at)) best = i;
    }
    return best;
}

// Прибрати ті, що старші за початок учорашнього дня (прозвучали — лишаються до кінця наступного дня)
static bool cleanup(time_t now) {
    time_t keepFrom = midnight(midnight(now) - 12 * 3600);
    bool changed = false;
    for (int i = 0; i < REMIND_MAX; i++) {
        Reminder *r = &gList[i];
        if (r->used && r->at < keepFrom) {
            printf("НАГАДУВАННЯ r%lu «%s» — минуло, прибрано\n", (unsigned long)r->id, r->text);
            r->used = false;
            changed = true;
        }
    }
    return changed;
}

// Наперед синтезувати фразу найближчого нагадування, якої ще немає в кеші. true — щось робили
static bool renderAhead(time_t now) {
    char phrase[REMIND_TEXT_MAX + 32];
    uint32_t id = 0;
    int64_t best = INT64_MAX;
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 0; i < REMIND_MAX; i++) {
        Reminder *r = &gList[i];
        if (!r->used || r->fired || r->renderTry > now || r->at >= best) continue;
        best = r->at;
        id = r->id;
        phraseOf(r, phrase, sizeof(phrase));
    }
    xSemaphoreGive(gMx);
    if (!id || ttsInCache(phrase)) {
        // у кеші вже є — більше не перевіряти (до перезавантаження)
        if (id) {
            xSemaphoreTake(gMx, portMAX_DELAY);
            for (int i = 0; i < REMIND_MAX; i++) if (gList[i].used && gList[i].id == id) gList[i].renderTry = INT64_MAX;
            xSemaphoreGive(gMx);
        }
        return false;
    }
    bool ok = ttsRender(phrase);
    printf("НАГАДУВАННЯ r%lu: фразу %s\n", (unsigned long)id, ok ? "синтезовано в кеш наперед" : "наперед синтезувати не вдалось");
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 0; i < REMIND_MAX; i++)
        if (gList[i].used && gList[i].id == id) gList[i].renderTry = ok ? INT64_MAX : now + REMIND_RETRY_S;
    xSemaphoreGive(gMx);
    return true;
}

static void remindTask(void *arg) {
    vTaskDelay(pdMS_TO_TICKS(15000));   // після старту — дати мережі й озвученню піднятись
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        time_t now = time(NULL);
        if (!timeValid(now)) continue;

        xSemaphoreTake(gMx, portMAX_DELAY);
        bool changed = cleanup(now);
        int i = dueIndex(now);
        Reminder r = i >= 0 ? gList[i] : (Reminder){ 0 };
        // Пропущене в інший день (нода була вимкнена) — уже не кажемо
        if (i >= 0 && dayDiff(r.at, now) != 0) {
            gList[i].fired = true;
            changed = true;
            printf("НАГАДУВАННЯ r%lu «%s» пропущено — був інший день\n", (unsigned long)r.id, r.text);
            i = -1;
        }
        xSemaphoreGive(gMx);
        if (changed) saveLater();

        if (i < 0) {
            if (idle() && !spkActive(0)) renderAhead(now);
            continue;
        }
        if (!idle()) continue;   // Клавдія зайнята — чекає

        char phrase[REMIND_TEXT_MAX + 64];
        if (now - r.at > REMIND_LATE_S) {
            char at[8];
            hhmm(r.at, at, sizeof(at));
            size_t n = strlen(r.text);
            snprintf(phrase, sizeof(phrase), cfgReplyEn() ? "Missed reminder at %s: %s%s" : "Пропущене нагадування о %s: %s%s",
                     at, r.text,
                     n && strchr(".!?", r.text[n - 1]) ? "" : ".");
        } else {
            phraseOf(&r, phrase, sizeof(phrase));
        }
        xSemaphoreTake(gMx, portMAX_DELAY);
        for (int k = 0; k < REMIND_MAX; k++) if (gList[k].used && gList[k].id == r.id) gList[k].fired = true;
        strlcpy(gShow, r.text, sizeof(gShow));
        gShowUntil = now + REMIND_SHOW_S;
        xSemaphoreGive(gMx);
        saveLater();
        printf("НАГАДУВАННЯ r%lu «%s»\n", (unsigned long)r.id, r.text);
        announce(r.id, phrase);
    }
}

esp_err_t remindInit(void) {
    gList = heap_caps_calloc(REMIND_MAX, sizeof(Reminder), MALLOC_CAP_SPIRAM);
    if (!gList) return ESP_ERR_NO_MEM;
    gMx = xSemaphoreCreateMutex();
    if (!gMx) return ESP_ERR_NO_MEM;
    load();
    // Стек — у PSRAM: flash пише задача кешу озвучення
    if (xTaskCreatePinnedToCoreWithCaps(remindTask, "remind", 6 * 1024, NULL, 3, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}

// ---------------------------------------------------------------- стан для ШІ

bool remindAbout(const char *t) {
    // Без першої літери — фраза часто починається з великої («Перенеси…», «Запиши…»)
    static const char *kWords[] = { "агад", "прав", "лан", "апиш", "аписа", "еренес", "идал", "рибер",
                                    "касу", "зробит", "о в мене", "о у мене",
                                    // англійською (без першої літери — може бути велика)
                                    "emind", "ote ", "rite down", "ostpone", "eschedul", "elete", "ancel",
                                    "genda", "lans", "o i have", "o-do", "o do" };
    for (size_t i = 0; i < sizeof(kWords) / sizeof(kWords[0]); i++)
        if (strstr(t, kWords[i])) return true;
    return false;
}

// Індекси використаних — за часом
static int sorted(int *idx) {
    int n = 0;
    for (int i = 0; i < REMIND_MAX; i++) if (gList[i].used) idx[n++] = i;
    for (int a = 1; a < n; a++)
        for (int b = a; b > 0 && gList[idx[b]].at < gList[idx[b - 1]].at; b--) {
            int t = idx[b]; idx[b] = idx[b - 1]; idx[b - 1] = t;
        }
    return n;
}

void remindDescribe(char *out, size_t size, bool full, bool brief) {
    size_t o = 0;
    out[0] = 0;
    time_t now = time(NULL);
    if (!gMx || !timeValid(now)) return;
    int idx[REMIND_MAX];
    xSemaphoreTake(gMx, portMAX_DELAY);
    int n = sorted(idx);
    int today = 0, ahead = 0;
    for (int k = 0; k < n; k++) {
        const Reminder *r = &gList[idx[k]];
        if (dayDiff(r->at, now) != 0) continue;
        today++;
        if (!r->fired) ahead++;
    }
    if (full) {
        struct tm t;
        localtime_r(&now, &t);
        o += snprintf(out + o, size - o, "Сьогодні %s. Дні: ", kWdayFull[t.tm_wday]);
        for (int d = 0; d < 8 && o < size; d++) {
            struct tm c = t;
            c.tm_mday += d;
            c.tm_hour = 12;
            c.tm_isdst = -1;
            time_t ct = mktime(&c);
            localtime_r(&ct, &c);
            o += snprintf(out + o, size - o, "%s%s %04d-%02d-%02d", d ? ", " : "", kWday[c.tm_wday], c.tm_year + 1900,
                          c.tm_mon + 1, c.tm_mday);
        }
        if (o < size) o += snprintf(out + o, size - o, ".\nНагадування (id, день, час, текст, стан):");
        for (int k = 0; k < n && o < size; k++) {
            const Reminder *r = &gList[idx[k]];
            struct tm a;
            time_t at = r->at;
            localtime_r(&at, &a);
            o += snprintf(out + o, size - o, "%s r%lu %s %04d-%02d-%02d %02d:%02d «%s» — %s", k ? ";" : "",
                          (unsigned long)r->id, kWday[a.tm_wday], a.tm_year + 1900, a.tm_mon + 1, a.tm_mday,
                          a.tm_hour, a.tm_min, r->text, r->fired ? "прозвучало" : "попереду");
        }
        if (!n && o < size) o += snprintf(out + o, size - o, " немає");
        if (o < size) o += snprintf(out + o, size - o, ".\n");
    } else if (today) {
        o += snprintf(out + o, size - o, "Нагадувань на сьогодні: %d (попереду %d).\n", today, ahead);
    }
    if (brief && ahead && o < size) {
        o += snprintf(out + o, size - o, "Нагадування на сьогодні попереду:");
        int shown = 0;
        for (int k = 0; k < n && shown < 3 && o < size; k++) {
            const Reminder *r = &gList[idx[k]];
            if (r->fired || dayDiff(r->at, now) != 0) continue;
            char at[8];
            hhmm(r->at, at, sizeof(at));
            o += snprintf(out + o, size - o, "%s %s %s", shown ? ";" : "", at, r->text);
            shown++;
        }
        if (ahead > shown && o < size) o += snprintf(out + o, size - o, "; і ще %d", ahead - shown);
        if (o < size) o += snprintf(out + o, size - o, ".\n");
    }
    xSemaphoreGive(gMx);
}

// ---------------------------------------------------------------- дії ШІ

// Обрізати до max байтів, не розрізаючи літеру UTF-8; пробіли з країв — геть
static void cleanText(const char *in, char *out, size_t max) {
    while (*in == ' ') in++;
    strlcpy(out, in, max);
    size_t n = strlen(out);
    if (strlen(in) > n && n) {
        // обрізано — остання літера могла лишитись неповною: відкинути її
        size_t s = n - 1;
        while (s && ((unsigned char)out[s] & 0xC0) == 0x80) s--;
        unsigned char lead = out[s];
        size_t len = lead < 0x80 ? 1 : lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
        if (s + len > n) n = s;
    }
    out[n] = 0;
    while (n && out[n - 1] == ' ') out[--n] = 0;
}

bool remindAction(const cJSON *a, bool *handled, char *msg, size_t msgSize) {
    const char *op = cJSON_GetStringValue(cJSON_GetObjectItem(a, "do"));
    *handled = op && !strncmp(op, "remind_", 7);
    if (!*handled) return false;
    if (!gMx) { snprintf(msg, msgSize, "нагадування не запустились"); return false; }
    time_t now = time(NULL);
    if (!timeValid(now)) { snprintf(msg, msgSize, "%s", cfgReplyEn() ? "the exact time is not known yet" : "ще немає точного часу"); return false; }

    if (!strcmp(op, "remind_off")) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(a, "id"));
        const char *date = cJSON_GetStringValue(cJSON_GetObjectItem(a, "date"));
        bool all = id && !strcmp(id, "all");
        long num = id && id[0] == 'r' ? atol(id + 1) : -1;
        int y = 0, mo = 0, d = 0;
        bool byDate = !id && date && sscanf(date, "%d-%d-%d", &y, &mo, &d) == 3;
        int removed = 0;
        char last[REMIND_TEXT_MAX] = "";
        xSemaphoreTake(gMx, portMAX_DELAY);
        for (int i = 0; i < REMIND_MAX; i++) {
            Reminder *r = &gList[i];
            if (!r->used) continue;
            bool hit = all || (num > 0 && r->id == (uint32_t)num);
            if (byDate) {
                struct tm t;
                time_t at = r->at;
                localtime_r(&at, &t);
                hit = t.tm_year + 1900 == y && t.tm_mon + 1 == mo && t.tm_mday == d;
            }
            if (!hit) continue;
            strlcpy(last, r->text, sizeof(last));
            r->used = false;
            removed++;
        }
        xSemaphoreGive(gMx);
        if (!removed) {
            snprintf(msg, msgSize, cfgReplyEn() ? "no reminder «%s»" : "немає нагадування «%s»", id ? id : date ? date : "?");
            return false;
        }
        saveLater();
        if (removed == 1) snprintf(msg, msgSize, cfgReplyEn() ? "reminder «%s» removed" : "нагадування «%s» прибрано", last);
        else snprintf(msg, msgSize, cfgReplyEn() ? "reminders removed: %d" : "прибрано нагадувань: %d", removed);
        return true;
    }

    if (!strcmp(op, "remind_set") || !strcmp(op, "remind_in")) {
        char text[REMIND_TEXT_MAX];
        const char *tx = cJSON_GetStringValue(cJSON_GetObjectItem(a, "text"));
        cleanText(tx ? tx : "", text, sizeof(text));
        if (!text[0]) { snprintf(msg, msgSize, "%s", cfgReplyEn() ? "what to remind about was not said" : "не сказано, що нагадати"); return false; }
        time_t at;
        if (!strcmp(op, "remind_in")) {
            cJSON *mn = cJSON_GetObjectItem(a, "minutes");
            if (!cJSON_IsNumber(mn) || mn->valueint < 1 || mn->valueint > 7 * 24 * 60) {
                snprintf(msg, msgSize, "minutes — від 1 до 10080");
                return false;
            }
            at = now + mn->valueint * 60;
            at -= at % 60;   // рівно на початку хвилини, як у списку
        } else {
            const char *tm = cJSON_GetStringValue(cJSON_GetObjectItem(a, "time"));
            const char *date = cJSON_GetStringValue(cJSON_GetObjectItem(a, "date"));
            int h, m;
            if (!tm || sscanf(tm, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) {
                snprintf(msg, msgSize, "час має бути ГГ:ХХ");
                return false;
            }
            struct tm t;
            localtime_r(&now, &t);
            int y, mo, d;
            bool haveDate = date && date[0];
            if (haveDate) {
                if (sscanf(date, "%d-%d-%d", &y, &mo, &d) != 3) { snprintf(msg, msgSize, "дата має бути РРРР-ММ-ДД"); return false; }
                t.tm_year = y - 1900;
                t.tm_mon = mo - 1;
                t.tm_mday = d;
            }
            t.tm_hour = h;
            t.tm_min = m;
            t.tm_sec = 0;
            t.tm_isdst = -1;
            struct tm c = t;
            at = mktime(&c);
            // Без дати й цей час сьогодні минув — завтра (відповідь каже «завтра» явно)
            if (!haveDate && at <= now) {
                c = t;
                c.tm_mday++;
                at = mktime(&c);
            }
            if (at <= now) { snprintf(msg, msgSize, "%s", cfgReplyEn() ? "that time has already passed" : "цей час уже минув"); return false; }
        }
        if (at - now > 366L * 86400) { snprintf(msg, msgSize, "%s", cfgReplyEn() ? "no more than a year ahead" : "не далі, ніж на рік"); return false; }

        int slot = -1;
        bool dup = false;
        xSemaphoreTake(gMx, portMAX_DELAY);
        for (int i = 0; i < REMIND_MAX; i++) {
            if (gList[i].used && gList[i].at == at && !strcmp(gList[i].text, text)) dup = true;
            if (!gList[i].used && slot < 0) slot = i;
        }
        if (!dup && slot >= 0) {
            Reminder *r = &gList[slot];
            memset(r, 0, sizeof(*r));
            r->used = true;
            r->id = gNextId++;
            r->at = at;
            strlcpy(r->text, text, sizeof(r->text));
        }
        xSemaphoreGive(gMx);
        if (!dup && slot < 0) {
            snprintf(msg, msgSize, cfgReplyEn() ? "the list is full: %d reminders" : "список повний — уже %d нагадувань", REMIND_MAX);
            return false;
        }
        if (!dup) saveLater();
        char day[48], hm[8];
        dayWord(at, now, day, sizeof(day));
        hhmm(at, hm, sizeof(hm));
        snprintf(msg, msgSize, cfgReplyEn() ? "%s at %s — %s" : "%s о %s — %s", day, hm, text);
        return true;
    }
    snprintf(msg, msgSize, "невідома дія нагадувань «%s»", op);
    return false;
}

// ---------------------------------------------------------------- дисплей і консоль

bool remindShowText(char *out, size_t size) {
    if (!gMx || time(NULL) >= gShowUntil) return false;
    xSemaphoreTake(gMx, portMAX_DELAY);
    strlcpy(out, gShow, size);
    xSemaphoreGive(gMx);
    return out[0] != 0;
}

bool remindAnyToday(void) {
    time_t now = time(NULL);
    if (!gMx || !timeValid(now)) return false;
    bool any = false;
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 0; i < REMIND_MAX && !any; i++)
        any = gList[i].used && !gList[i].fired && dayDiff(gList[i].at, now) == 0;
    xSemaphoreGive(gMx);
    return any;
}

void remindPrint(void) {
    if (!gMx) { printf("нагадування не запустились\n"); return; }
    time_t now = time(NULL);
    int idx[REMIND_MAX];
    xSemaphoreTake(gMx, portMAX_DELAY);
    int n = sorted(idx);
    printf("Нагадувань: %d з %d\n", n, REMIND_MAX);
    for (int k = 0; k < n; k++) {
        const Reminder *r = &gList[idx[k]];
        char day[48], hm[8];
        dayWord(r->at, now, day, sizeof(day));
        hhmm(r->at, hm, sizeof(hm));
        printf("  r%-3lu %s о %s — %s%s\n", (unsigned long)r->id, day, hm, r->text, r->fired ? " (прозвучало)" : "");
    }
    xSemaphoreGive(gMx);
}

void remindList(RemindRowFn fn, void *ctx) {
    if (!gMx) return;
    int idx[REMIND_MAX];
    // Копія під м'ютексом — fn шле в мережу
    Reminder *copy = heap_caps_malloc(REMIND_MAX * sizeof(Reminder), MALLOC_CAP_SPIRAM);
    if (!copy) return;
    xSemaphoreTake(gMx, portMAX_DELAY);
    int n = sorted(idx);
    for (int k = 0; k < n; k++) copy[k] = gList[idx[k]];
    xSemaphoreGive(gMx);
    for (int k = 0; k < n; k++) fn(ctx, copy[k].id, copy[k].at, copy[k].fired, copy[k].text);
    free(copy);
}

bool remindDelete(uint32_t id) {
    if (!gMx) return false;
    bool ok = false;
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 0; i < REMIND_MAX && !ok; i++)
        if (gList[i].used && gList[i].id == id) { gList[i].used = false; ok = true; }
    xSemaphoreGive(gMx);
    if (ok) saveLater();
    return ok;
}
