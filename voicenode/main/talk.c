// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "talk.h"

#include <string.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define Q_MAX 200
#define A_MAX 400

typedef struct {
    int64_t at;
    char    q[Q_MAX];
    char    a[A_MAX];
} Talk;

static Talk *gTalk;          // TALK_MAX, PSRAM — по колу
static int gHead, gNum;
static SemaphoreHandle_t gMx;

// Обрізати, не розриваючи символ UTF-8
static void copyUtf8(char *dst, const char *src, size_t size) {
    size_t n = strlen(src);
    if (n >= size) {
        n = size - 1;
        while (n && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

void talkAdd(const char *question, const char *answer) {
    if (!gMx) gMx = xSemaphoreCreateMutex();
    if (!gTalk) gTalk = heap_caps_calloc(TALK_MAX, sizeof(Talk), MALLOC_CAP_SPIRAM);
    if (!gMx || !gTalk || !question || !question[0]) return;
    xSemaphoreTake(gMx, portMAX_DELAY);
    Talk *t = &gTalk[gHead];
    t->at = time(NULL);
    copyUtf8(t->q, question, sizeof(t->q));
    copyUtf8(t->a, answer ? answer : "", sizeof(t->a));
    gHead = (gHead + 1) % TALK_MAX;
    if (gNum < TALK_MAX) gNum++;
    xSemaphoreGive(gMx);
}

void talkList(TalkFn fn, void *ctx) {
    if (!gMx || !gTalk) return;
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 1; i <= gNum; i++) {
        const Talk *t = &gTalk[(gHead - i + TALK_MAX) % TALK_MAX];
        fn(ctx, t->at, t->q, t->a);
    }
    xSemaphoreGive(gMx);
}
