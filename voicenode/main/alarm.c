// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "alarm.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "config.h"
#include "speaker.h"
#include "stt.h"

static const char *TAG = "alarm";

#define CHUNK 480                         // 20 мс звуку за раз — щоб швидко реагувати на «вимкни»

static volatile bool gRinging;
static volatile bool gStopReq;            // «вимкни»
static volatile int gSnoozeReq;           // «відклади на N хв» (0 — ні)
static volatile int64_t gSnoozeDue;       // коли дзвонити після «відклади» (UTC, лише в ОЗП)

static const char *kDayNames[] = { "нд", "пн", "вт", "ср", "чт", "пт", "сб" };

// ---------------------------------------------------------------- звук

static int16_t *gPhrase[2];
static int gPhraseLen[2];
static int16_t *gChime;                   // сигнал нагадування — три дзвіночки вгору
static int gChimeLen;

// Згасаюча синусоїда без sinf/expf на кожен відлік: обертання вектора (cos, sin) і множення на
// коефіцієнт згасання. Наївний варіант рахував ~20 млн трансцендентних функцій і тримав старт ~2 хв
static void partial(float *mix, int n, int start, float hz, float level, float decayPerS, int attack) {
    if (hz >= SPK_RATE_HZ / 2) return;
    float w = 2.0f * (float)M_PI * hz / SPK_RATE_HZ, c = cosf(w), sn = sinf(w);
    float d = expf(-decayPerS / SPK_RATE_HZ), re = 1, im = 0, a = level;
    for (int i = start; i < n && a > 1e-4f; i++) {
        float env = i - start < attack ? (float)(i - start) / attack : 1.0f;
        mix[i] += a * env * im;
        float r2 = re * c - im * sn;
        im = re * sn + im * c;
        re = r2;
        a *= d;
    }
}

// Струна арфи: гармоніки 1/k^1.5, вищі згасають швидше, м'яка атака 3 мс
static void harp(float *mix, int n, float hz, int startMs, float amp) {
    int start = SPK_RATE_HZ * startMs / 1000, attack = SPK_RATE_HZ * 3 / 1000;
    for (int k = 1; k <= 6; k++)
        partial(mix, n, start, hz * k, amp * powf(k, -1.5f), 1.6f * powf(k, 0.7f), attack);
}

// Дзвіночок (челеста): нецілі обертони металу, довге згасання
static void bell(float *mix, int n, float hz, int startMs, float amp) {
    static const float kPartial[] = { 1.0f, 2.76f, 5.40f }, kLevel[] = { 1.0f, 0.3f, 0.1f },
                       kDecay[] = { 2.2f, 4.5f, 8.0f };
    int start = SPK_RATE_HZ * startMs / 1000, attack = SPK_RATE_HZ * 4 / 1000;
    for (int k = 0; k < 3; k++) partial(mix, n, start, hz * kPartial[k], amp * kLevel[k], kDecay[k], attack);
}

static int16_t *finish(float *mix, int n) {
    int16_t *pcm = heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!pcm) return NULL;
    float peak = 1e-6f;
    for (int i = 0; i < n; i++) if (fabsf(mix[i]) > peak) peak = fabsf(mix[i]);
    float scale = 0.7f * 32767.0f / peak;   // ноти накладаються — нормуємо за піком
    for (int i = 0; i < n; i++) {
        float fade = i > n - SPK_RATE_HZ / 5 ? (float)(n - i) / (SPK_RATE_HZ / 5) : 1.0f;   // хвіст 0,2 с
        pcm[i] = (int16_t)(mix[i] * fade * scale);
    }
    return pcm;
}

// Синтез раз на старті (~1 с): глісандо арфи пентатонікою вгору й акорд; мелодія дзвіночків
static void renderSounds(void) {
    static const float kGliss[] = { 392.0f, 440.0f, 523.3f, 587.3f, 659.3f, 784.0f, 880.0f, 1046.5f, 1174.7f, 1318.5f, 1568.0f };
    static const float kBells[] = { 1318.5f, 1568.0f, 2093.0f, 1975.5f, 1568.0f, 1318.5f, 1174.7f, 1568.0f };
    const int lenMs[2] = { 3200, 3800 };
    for (int p = 0; p < 2; p++) {
        int n = SPK_RATE_HZ * lenMs[p] / 1000;
        float *mix = heap_caps_calloc(n, sizeof(float), MALLOC_CAP_SPIRAM);
        if (!mix) continue;
        if (p == 0) {
            int nGliss = sizeof(kGliss) / sizeof(kGliss[0]);
            for (int i = 0; i < nGliss; i++) harp(mix, n, kGliss[i], i * 85, 0.6f);
            int t = nGliss * 85 + 150;   // акорд до-мажор унизу
            harp(mix, n, 261.6f, t, 0.5f);
            harp(mix, n, 329.6f, t + 30, 0.45f);
            harp(mix, n, 392.0f, t + 60, 0.45f);
            harp(mix, n, 523.3f, t + 90, 0.4f);
        } else {
            for (int i = 0; i < (int)(sizeof(kBells) / sizeof(kBells[0])); i++) bell(mix, n, kBells[i], i * 380, 0.55f);
        }
        gPhrase[p] = finish(mix, n);
        gPhraseLen[p] = gPhrase[p] ? n : 0;
        free(mix);
    }
    int n = SPK_RATE_HZ * 1600 / 1000;
    float *mix = heap_caps_calloc(n, sizeof(float), MALLOC_CAP_SPIRAM);
    if (mix) {
        bell(mix, n, 1318.5f, 0, 0.55f);
        bell(mix, n, 1568.0f, 220, 0.55f);
        bell(mix, n, 2093.0f, 440, 0.6f);
        gChime = finish(mix, n);
        gChimeLen = gChime ? n : 0;
        free(mix);
    }
}

void alarmChime(int volume) {
    if (!gChime) return;
    spkSetVolume(volume);
    spkBegin();
    spkWrite(gChime, gChimeLen);
    spkEnd();
}

// ---------------------------------------------------------------- розклад

// Останній момент дзвінка будильника ≤ now (UTC); 0 — немає (дні не задано правильно)
static time_t lastOccurrence(const AlarmCfg *al, time_t now) {
    struct tm t;
    localtime_r(&now, &t);
    t.tm_hour = al->hour;
    t.tm_min = al->min;
    t.tm_sec = 0;
    t.tm_isdst = -1;
    for (int back = 0; back < 8; back++) {
        struct tm c = t;
        c.tm_mday -= back;
        time_t occ = mktime(&c);
        if (occ > now) continue;
        if (!al->days || (al->days & (1 << c.tm_wday))) return occ;
    }
    return 0;
}

static void daysText(uint8_t days, char *out, size_t size) {
    if (!days) { snprintf(out, size, "раз"); return; }
    if (days == 0x7F) { snprintf(out, size, "щодня"); return; }
    if (days == 0x3E) { snprintf(out, size, "пн–пт"); return; }
    if (days == 0x41) { snprintf(out, size, "сб, нд"); return; }
    size_t o = 0;
    out[0] = 0;
    for (int i = 1; i <= 7; i++) {   // з понеділка
        int w = i % 7;
        if (days & (1 << w)) o += snprintf(out + o, o < size ? size - o : 0, "%s%s", o ? "," : "", kDayNames[w]);
    }
}

// ---------------------------------------------------------------- дзвінок

static void restoreVolume(void) {
    VoiceConfig *c = configLock();
    int v = c->volume;
    configUnlock(false);
    spkSetVolume(v);
}

static void ring(void) {
    VoiceConfig *c = configLock();
    int top = c->alarmVolume;
    configUnlock(false);

    printf("БУДИЛЬНИК дзвонить\n");
    gStopReq = false;
    gSnoozeReq = 0;
    gRinging = true;
    int playedMs = 0, phrase = 0;
    while (playedMs < ALARM_RING_S * 1000 && !gStopReq && !gSnoozeReq) {
        // Клавдія слухає чи відповідає — будильник чекає, час дзвінка не йде, гучність — звичайна
        if (sttBusy() || sttRecording()) {
            restoreVolume();
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (gPhrase[phrase]) {
            spkBegin();
            // Почули «Клавдія» — мелодія обривається одразу (інакше глушила б команду)
            for (int off = 0; off < gPhraseLen[phrase] && !gStopReq && !gSnoozeReq && !sttBusy() && !sttRecording();
                 off += CHUNK) {
                float k = playedMs >= ALARM_RAMP_S * 1000 ? 1.0f : (float)playedMs / (ALARM_RAMP_S * 1000);
                spkSetVolume(5 + (int)((top - 5) * k));
                int n = gPhraseLen[phrase] - off < CHUNK ? gPhraseLen[phrase] - off : CHUNK;
                if (!spkWrite(gPhrase[phrase] + off, n)) break;
                playedMs += n * 1000 / SPK_RATE_HZ;
            }
            spkEnd();
            restoreVolume();
        }
        phrase ^= 1;
        // Пауза — тут мікрофон чує «Клавдія, вимкни / відклади»
        for (int w = 0; w < ALARM_GAP_MS && !gStopReq && !gSnoozeReq && !sttBusy() && !sttRecording(); w += 100) {
            vTaskDelay(pdMS_TO_TICKS(100));
            playedMs += 100;
        }
    }
    gRinging = false;
    restoreVolume();
    if (gSnoozeReq) {
        gSnoozeDue = time(NULL) + gSnoozeReq * 60;
        printf("БУДИЛЬНИК відкладено на %d хв\n", gSnoozeReq);
    } else {
        printf("БУДИЛЬНИК %s\n", gStopReq ? "вимкнено" : "замовк сам — ніхто не відреагував");
    }
    gStopReq = false;
    gSnoozeReq = 0;
}

static void alarmTask(void *arg) {
    int64_t t0 = esp_timer_get_time();
    renderSounds();   // у задачі, а не в alarmInit: старт ноди не чекає синтезу
    ESP_LOGI(TAG, "звук будильника: %d + %d відліків за %lld мс", gPhraseLen[0], gPhraseLen[1],
             (long long)(esp_timer_get_time() - t0) / 1000);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        time_t now = time(NULL);
        if (now < 1700000000) continue;   // часу ще немає

        if (gSnoozeDue && now >= gSnoozeDue) {
            gSnoozeDue = 0;
            ring();
            continue;
        }

        int due = -1;
        bool changed = false;
        VoiceConfig *c = configLock();
        for (int i = 0; i < ALARM_MAX; i++) {
            AlarmCfg *al = &c->alarms[i];
            if (!al->used) continue;
            time_t occ = lastOccurrence(al, now);
            if (!occ || occ <= al->last) continue;      // уже дзвонив (або заведено пізніше)
            al->last = occ;
            changed = true;
            if (al->off) continue;                      // вимкнений: час іде, але не дзвонить
            if (!al->days) al->used = false;            // разовий — один раз
            if (now - occ <= ALARM_LATE_S) due = i;
            else printf("БУДИЛЬНИК %02d:%02d пропущено (запізнення %lld хв)\n", al->hour, al->min,
                        (long long)(now - occ) / 60);
        }
        configUnlock(changed);
        if (changed) configSaveLater();
        if (due >= 0) ring();
    }
}

esp_err_t alarmInit(void) {
    // Стек — у PSRAM: flash пише configSaveLater
    if (xTaskCreatePinnedToCoreWithCaps(alarmTask, "alarm", 4 * 1024, NULL, 3, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}

void alarmRingNow(void) {
    if (!gRinging) gSnoozeDue = time(NULL);
}

int alarmVolumeCfg(void) {
    VoiceConfig *c = configLock();
    int v = c->alarmVolume;
    configUnlock(false);
    return v;
}

bool alarmRinging(void) {
    return gRinging;
}

bool alarmAnyEnabled(void) {
    bool any = gSnoozeDue != 0;
    VoiceConfig *c = configLock();
    for (int i = 0; i < ALARM_MAX && !any; i++) any = c->alarms[i].used && !c->alarms[i].off;
    configUnlock(false);
    return any;
}

// Наступний момент дзвінка будильника > now (UTC); 0 — немає
static time_t nextOccurrence(const AlarmCfg *al, time_t now) {
    struct tm t;
    localtime_r(&now, &t);
    t.tm_hour = al->hour;
    t.tm_min = al->min;
    t.tm_sec = 0;
    t.tm_isdst = -1;
    for (int ahead = 0; ahead < 8; ahead++) {
        struct tm c = t;
        c.tm_mday += ahead;
        time_t occ = mktime(&c);
        if (occ <= now) continue;
        if (!al->days || (al->days & (1 << c.tm_wday))) return occ;
    }
    return 0;
}

time_t alarmNext(void) {
    time_t now = time(NULL), best = gSnoozeDue;
    if (now < 1700000000) return 0;
    VoiceConfig *c = configLock();
    for (int i = 0; i < ALARM_MAX; i++) {
        const AlarmCfg *al = &c->alarms[i];
        if (!al->used || al->off) continue;
        time_t occ = nextOccurrence(al, now);
        if (occ && (!best || occ < best)) best = occ;
    }
    configUnlock(false);
    return best;
}

void alarmDescribe(char *out, size_t size) {
    size_t o = 0;
    out[0] = 0;
    VoiceConfig *c = configLock();
    for (int i = 0; i < ALARM_MAX; i++) {
        const AlarmCfg *al = &c->alarms[i];
        if (!al->used) continue;
        char d[48];
        daysText(al->days, d, sizeof(d));
        o += snprintf(out + o, o < size ? size - o : 0, "%sb%d %02d:%02d %s%s", o ? "; " : "Будильники: ", i + 1,
                      al->hour, al->min, d, al->off ? " (вимкнено на сторінці)" : "");
    }
    int vol = c->alarmVolume;
    configUnlock(false);
    if (!o) o += snprintf(out, size, "Будильників немає");
    if (gSnoozeDue && o < size) {
        time_t s = gSnoozeDue;
        struct tm t;
        localtime_r(&s, &t);
        o += snprintf(out + o, size - o, "; відкладений — о %02d:%02d", t.tm_hour, t.tm_min);
    }
    if (o < size) o += snprintf(out + o, size - o, " (гучність будильника %d).\n", vol);
    if (gRinging && o < size) snprintf(out + o, size - o, "БУДИЛЬНИК ЗАРАЗ ДЗВОНИТЬ.\n");
}

// ---------------------------------------------------------------- дії ШІ

static int freeSlot(VoiceConfig *c) {
    for (int i = 0; i < ALARM_MAX; i++) if (!c->alarms[i].used) return i;
    return -1;
}

bool alarmAction(const cJSON *a, bool *handled, char *msg, size_t msgSize) {
    const char *op = cJSON_GetStringValue(cJSON_GetObjectItem(a, "do"));
    *handled = op && !strncmp(op, "alarm_", 6);
    if (!*handled) return false;
    time_t now = time(NULL);

    if (!strcmp(op, "alarm_stop")) {
        if (!gRinging) { snprintf(msg, msgSize, "будильник зараз не дзвонить"); return true; }
        gStopReq = true;
        snprintf(msg, msgSize, "будильник вимкнено");
        return true;
    }
    if (!strcmp(op, "alarm_snooze")) {
        cJSON *m = cJSON_GetObjectItem(a, "minutes");
        int min = cJSON_IsNumber(m) && m->valueint > 0 && m->valueint <= 120 ? m->valueint : ALARM_SNOOZE_MIN;
        if (gRinging) gSnoozeReq = min;
        else gSnoozeDue = now + min * 60;
        snprintf(msg, msgSize, "будильник відкладено на %d хв", min);
        return true;
    }
    if (!strcmp(op, "alarm_volume")) {
        cJSON *v = cJSON_GetObjectItem(a, "value");
        if (!cJSON_IsNumber(v)) { snprintf(msg, msgSize, "немає value"); return false; }
        int vol = v->valueint < 5 ? 5 : v->valueint > 100 ? 100 : v->valueint;
        VoiceConfig *c = configLock();
        c->alarmVolume = vol;
        configUnlock(true);
        configSaveLater();
        snprintf(msg, msgSize, "гучність будильника %d", vol);
        return true;
    }
    if (!strcmp(op, "alarm_off")) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(a, "id"));
        int idx = id && id[0] == 'b' ? atoi(id + 1) - 1 : -1;
        bool all = id && !strcmp(id, "all");
        VoiceConfig *c = configLock();
        bool ok = all || (idx >= 0 && idx < ALARM_MAX && c->alarms[idx].used);
        if (all) { memset(c->alarms, 0, sizeof(c->alarms)); gSnoozeDue = 0; }
        else if (ok) c->alarms[idx].used = false;
        configUnlock(ok);
        if (!ok) { snprintf(msg, msgSize, "немає будильника «%s»", id ? id : "?"); return false; }
        configSaveLater();
        snprintf(msg, msgSize, all ? "усі будильники прибрано" : "будильник %s прибрано", id);
        return true;
    }
    if (!strcmp(op, "alarm_set") || !strcmp(op, "alarm_in")) {
        int h, m;
        uint8_t days = 0;
        if (!strcmp(op, "alarm_in")) {
            cJSON *mn = cJSON_GetObjectItem(a, "minutes");
            if (!cJSON_IsNumber(mn) || mn->valueint < 1 || mn->valueint > 24 * 60) {
                snprintf(msg, msgSize, "minutes — від 1 до 1440");
                return false;
            }
            time_t at = now + mn->valueint * 60;
            struct tm t;
            localtime_r(&at, &t);
            h = t.tm_hour;
            m = t.tm_min;
        } else {
            const char *tm = cJSON_GetStringValue(cJSON_GetObjectItem(a, "time"));
            if (!tm || sscanf(tm, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) {
                snprintf(msg, msgSize, "час має бути ГГ:ХХ");
                return false;
            }
            cJSON *d;
            cJSON_ArrayForEach(d, cJSON_GetObjectItem(a, "days"))
                if (cJSON_IsNumber(d) && d->valueint >= 0 && d->valueint <= 6) days |= 1 << d->valueint;
        }
        VoiceConfig *c = configLock();
        int slot = freeSlot(c);
        if (slot >= 0) {
            AlarmCfg *al = &c->alarms[slot];
            al->used = true;
            al->off = false;
            al->hour = h;
            al->min = m;
            al->days = days;
            al->last = now;   // момент, що вже минув, не дзвонить одразу
        }
        configUnlock(slot >= 0);
        if (slot < 0) { snprintf(msg, msgSize, "уже %d будильників — більше не можна", ALARM_MAX); return false; }
        configSaveLater();
        char dt[48];
        daysText(days, dt, sizeof(dt));
        snprintf(msg, msgSize, "будильник b%d на %02d:%02d, %s", slot + 1, h, m, dt);
        return true;
    }
    snprintf(msg, msgSize, "невідома дія будильника «%s»", op);
    return false;
}
