// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdint.h>

// Останні розмови для сторінки (блок «Остання розмова»): фраза й відповідь, лише в ОЗП (PSRAM),
// після перезапуску — порожньо
#define TALK_MAX 5

void talkAdd(const char *question, const char *answer);

// Від нових до старих
typedef void (*TalkFn)(void *ctx, int64_t at, const char *question, const char *answer);
void talkList(TalkFn fn, void *ctx);
