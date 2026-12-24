// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "wakelog.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "mbedtls/base64.h"

#include "config.h"
#include "tts_cache.h"
#include "mic.h"
#include "stt.h"

#define FW_DIR     CFG_BASE "/fw"
#define FW_INDEX   FW_DIR "/index.txt"
#define FW_TMP     FW_DIR "/index.tmp"
#define HOLD_MAX   (STT_PREROLL_MS * MIC_RATE_HZ / 1000)
#define FW_LINE   160
#define FS_RESERVE (96 * 1024)   // на LittleFS лишати вільним — для config.json

static int16_t *gHold;           // передзапис останнього WAKE (PSRAM)
static size_t gHoldLen;
static float gHoldProb;
static volatile bool gHeld;      // є запис, що чекає рішення
static volatile bool gWriting;   // задача запису ще працює — новий WAKE не чіпає gHold
static char gLine[FW_LINE];     // причина й текст для задачі запису

void wakelogHold(const int16_t *pcm, size_t samples, float prob) {
    if (gWriting) return;
    // 1.2.22: лише коли ввімкнено на сторінці («Зберігати хибні спрацювання»); типово вимкнено —
    // без сервера збору записи нікому не потрібні. Вимкнено — і буфер у PSRAM не береться
    VoiceConfig *cfg = configLock();
    bool keep = cfg->fwKeep;
    configUnlock(false);
    if (!keep) {
        gHeld = false;
        return;
    }
    if (!gHold) gHold = heap_caps_malloc(HOLD_MAX * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!gHold) return;
    if (samples > HOLD_MAX) {
        pcm += samples - HOLD_MAX;
        samples = HOLD_MAX;
    }
    memcpy(gHold, pcm, samples * sizeof(int16_t));
    gHoldLen = samples;
    gHoldProb = prob;
    gHeld = true;
}

void wakelogDrop(void) {
    if (!gWriting) gHeld = false;
}

static bool exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

static void rawPath(char *out, size_t size, int n) {
    snprintf(out, size, FW_DIR "/%d.raw", n);
}

// Індекс без рядків, чиїх записів уже немає, + новий рядок; повертає номер нового запису
static int rewriteIndex(const char *newTail) {
    char *buf = heap_caps_malloc(WAKELOG_MAX * 2 * FW_LINE, MALLOC_CAP_SPIRAM);
    if (!buf) return -1;
    size_t len = 0;
    int last = 0;
    FILE *f = fopen(FW_INDEX, "r");
    if (f) {
        static char line[FW_LINE + 8];   // стек задачі запису — 3 КБ
        while (fgets(line, sizeof(line), f)) {
            int n = atoi(line);
            if (n > last) last = n;
            char p[48];
            rawPath(p, sizeof(p), n);
            size_t l = strlen(line);
            if (n > 0 && exists(p) && len + l < WAKELOG_MAX * 2 * FW_LINE - FW_LINE) {
                memcpy(buf + len, line, l);
                len += l;
            }
        }
        fclose(f);
    }
    int seq = last + 1;
    f = fopen(FW_TMP, "w");
    if (f) {
        fwrite(buf, 1, len, f);
        fprintf(f, "%d|%s\n", seq, newTail);
        fclose(f);
        unlink(FW_INDEX);
        rename(FW_TMP, FW_INDEX);
    }
    free(buf);
    return f ? seq : -1;
}

static size_t fsFree(void) {
    size_t total = 0, used = 0;
    if (configFsInfo(&total, &used) != 0) return 0;
    return total > used ? total - used : 0;
}

// Запис flash — у задачі запису кешу озвучення (стек у внутрішній пам'яті; PSRAM-стек у цей момент
// недоступний). Окрема задача забирала б ~4 КБ внутрішньої пам'яті, і не створювалась задача
// websocket озвучення — пристрій замовкав
static void writerJob(void) {
    mkdir(FW_DIR, 0775);
    int seq = rewriteIndex(gLine);
    if (seq > 0) {
        char p[48];
        // Витіснити найстаріші: за номером і за вільним місцем
        for (int old = seq - WAKELOG_MAX; old > 0; old--) {
            rawPath(p, sizeof(p), old);
            if (!exists(p)) break;
            unlink(p);
        }
        for (int old = seq - WAKELOG_MAX + 1; old < seq && fsFree() < FS_RESERVE + gHoldLen * 2; old++) {
            rawPath(p, sizeof(p), old);
            unlink(p);
        }
        rawPath(p, sizeof(p), seq);
        FILE *f = fsFree() >= FS_RESERVE + gHoldLen * 2 ? fopen(p, "wb") : NULL;
        if (f) {
            fwrite(gHold, sizeof(int16_t), gHoldLen, f);
            fclose(f);
            printf("FW збережено підозріле спрацювання №%d (%s)\n", seq, gLine);
        } else {
            printf("FW не вдалося зберегти запис (місце на flash)\n");
        }
    }
    gHeld = false;
    gWriting = false;
}

void wakelogCommit(const char *reason, const char *text) {
    if (!gHeld || gWriting) return;
    char when[16] = "?";
    time_t t = time(NULL);
    struct tm tm;
    if (t > 1700000000) strftime(when, sizeof(when), "%d.%m %H:%M", localtime_r(&t, &tm));
    // Текст — без «|» і переносів, щоб рядок індексу лишався одним
    char clean[80];
    size_t n = 0;
    for (const char *s = text ? text : ""; *s && n + 1 < sizeof(clean); s++)
        clean[n++] = (*s == '|' || *s == '\n' || *s == '\r') ? ' ' : *s;
    // Обрізали посеред літери UTF-8 — прибрати недописану (інакше /api/fw віддає зіпсований JSON)
    size_t i = n;
    while (i > 0 && ((unsigned char)clean[i - 1] & 0xC0) == 0x80) i--;
    if (i > 0 && (unsigned char)clean[i - 1] >= 0xC0) {
        unsigned char lead = clean[i - 1];
        size_t want = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
        if (n - (i - 1) < want) n = i - 1;
    }
    clean[n] = 0;
    snprintf(gLine, sizeof(gLine), "%s|%.3f|%s|%s", when, gHoldProb, reason, clean);
    gWriting = true;
    if (!ttsCacheRunJob(writerJob)) {
        printf("FW запис не збережено — задача запису зайнята або не створена\n");
        gWriting = false;
        gHeld = false;
    }
}

int wakelogCount(void) {
    FILE *f = fopen(FW_INDEX, "r");
    if (!f) return 0;
    char line[FW_LINE + 8];
    int count = 0;
    while (fgets(line, sizeof(line), f)) {
        char p[48];
        rawPath(p, sizeof(p), atoi(line));
        if (exists(p)) count++;
    }
    fclose(f);
    return count;
}

void wakelogList(void) {
    FILE *f = fopen(FW_INDEX, "r");
    if (!f) {
        printf("FW записів немає\n");
        return;
    }
    char line[FW_LINE + 8];
    int count = 0;
    while (fgets(line, sizeof(line), f)) {
        char p[48];
        rawPath(p, sizeof(p), atoi(line));
        if (!exists(p)) continue;
        printf("FW %s", line);
        count++;
    }
    fclose(f);
    printf("FW усього %d (номер|час|ймовірність|причина|що почув Whisper); вільно на flash %u КБ\n",
           count, (unsigned)(fsFree() / 1024));
}

static void dumpOne(int n) {
    char p[48];
    rawPath(p, sizeof(p), n);
    FILE *f = fopen(p, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long bytes = ftell(f);
    fseek(f, 0, SEEK_SET);
    printf("FW BEGIN %d %d %ld\n", n, MIC_RATE_HZ, bytes / 2);
    static uint8_t raw[768];         // не на стеку консолі
    static unsigned char b64[1100];
    size_t got, olen;
    int chunk = 0;
    while ((got = fread(raw, 1, sizeof(raw), f)) > 0) {
        if (mbedtls_base64_encode(b64, sizeof(b64), &olen, raw, got) == 0) {
            b64[olen] = 0;
            printf("PCM %s\n", b64);
        }
        if (++chunk % 16 == 0) vTaskDelay(1);   // не душити інші задачі
    }
    fclose(f);
    printf("FW END %d\n", n);
}

void wakelogDump(int n) {
    if (n >= 0) {
        dumpOne(n);
        return;
    }
    FILE *f = fopen(FW_INDEX, "r");
    if (!f) return;
    char line[FW_LINE + 8];
    while (fgets(line, sizeof(line), f)) dumpOne(atoi(line));
    fclose(f);
}

void wakelogClear(void) {
    FILE *f = fopen(FW_INDEX, "r");
    if (f) {
        char line[FW_LINE + 8];
        while (fgets(line, sizeof(line), f)) {
            char p[48];
            rawPath(p, sizeof(p), atoi(line));
            unlink(p);
        }
        fclose(f);
    }
    unlink(FW_INDEX);
    printf("FW записи видалено\n");
}

// ---------------------------------------------------------------- для сторінки й сервера (1.2.16)

void wakelogEach(WakelogFn fn, void *ctx) {
    FILE *f = fopen(FW_INDEX, "r");
    if (!f) return;
    char *line = heap_caps_malloc(FW_LINE + 8, MALLOC_CAP_SPIRAM);   // стек задачі httpd невеликий
    if (!line) { fclose(f); return; }
    while (fgets(line, FW_LINE + 8, f)) {
        line[strcspn(line, "\r\n")] = 0;
        int n = atoi(line);
        char p[48];
        rawPath(p, sizeof(p), n);
        struct stat st;
        if (n <= 0 || stat(p, &st) != 0) continue;
        // n|час|p|причина|текст
        char *fld[5] = { line, "", "", "", "" };
        char *s = line;
        for (int i = 1; i < 5 && (s = strchr(s, '|')); i++) { *s++ = 0; fld[i] = s; }
        fn(ctx, n, fld[1], atof(fld[2]), fld[3], fld[4], (long)st.st_size);
    }
    free(line);
    fclose(f);
}

FILE *wakelogOpenRaw(int n, long *bytes) {
    char p[48];
    rawPath(p, sizeof(p), n);
    struct stat st;
    if (n <= 0 || stat(p, &st) != 0) return NULL;
    if (bytes) *bytes = (long)st.st_size;
    return fopen(p, "rb");
}

// Лише звук: рядок індексу зникне при наступному записі, номери не повторюються
bool wakelogDelete(int n) {
    char p[48];
    rawPath(p, sizeof(p), n);
    return n > 0 && unlink(p) == 0;
}
