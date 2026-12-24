// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Підозрілі спрацювання слова активації — для дотренування моделі. На кожен WAKE розпізнавач
// віддає сюди передзапис (звук до спрацювання, у ньому те, що модель прийняла за «Клавдію»).
// Якщо команди так і не було (тиша, вигадка Whisper, фраза без команди) — stt.c просить зберегти
// запис: /cfg/fw/<n>.raw (PCM 16 кГц, 16 біт) + рядок у /cfg/fw/index.txt «n|час|p|причина|текст».
// Записів — до WAKELOG_MAX, найстаріші витісняються. Консоль: fw list | fw dump <n|all> | fw clear.

#define WAKELOG_MAX 16

void wakelogHold(const int16_t *pcm, size_t samples, float prob);   // на WAKE
void wakelogCommit(const char *reason, const char *text);           // команди не було — зберегти
void wakelogDrop(void);                                             // була команда — забути

void wakelogList(void);
int wakelogCount(void);     // скільки записів на flash (сторінка)
void wakelogDump(int n);      // n < 0 — усі; рядки «FW BEGIN n …», «PCM …», «FW END»
void wakelogClear(void);

// Сторінка ноди й сервер збору (1.2.16): перелік, звук, видалення одного запису
#include <stdio.h>
typedef void (*WakelogFn)(void *ctx, int n, const char *when, float prob, const char *why, const char *text, long bytes);
void wakelogEach(WakelogFn fn, void *ctx);   // від старих до нових
FILE *wakelogOpenRaw(int n, long *bytes);    // PCM 16 кГц 16 біт моно; закрити fclose
bool wakelogDelete(int n);
