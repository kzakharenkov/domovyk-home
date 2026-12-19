// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include "esp_err.h"

// Озвучення відповіді: кеш фраз (tts_cache.c) або Gemini Live (WebSocket, «рідний» голос моделі,
// PCM 24 кГц) → динамік (speaker.c). Ключ — Google AI Studio (net.c, NVS).

esp_err_t ttsInit(void);

// Відкрити сесію заздалегідь (на WAKE — поки людина говорить і працюють Whisper та ШІ); не блокує
void ttsPrepare(void);

// Озвучити (блокує до кінця звуку); false — вимкнено, немає ключа чи помилка
bool ttsSay(const char *text);

// Нагадування: озвучити з гучністю volume (0–100); фраза кешується й з цифрами
bool ttsSayAt(const char *text, int volume);
// Лише синтезувати фразу в кеш (без звуку) — щоб нагадування прозвучало й без інтернету
bool ttsRender(const char *text);
bool ttsInCache(const char *text);

// Голос сесії змінився (налаштування) — наступна фраза відкриє нову сесію
void ttsReset(void);
