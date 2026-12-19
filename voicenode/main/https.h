// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

// Одне HTTPS-з'єднання з хмарою (Groq: Whisper і чат) з keep-alive: розпізнавання фрази й розбір
// команди йдуть тим самим з'єднанням, без другого TLS-рукостискання. Лише з однієї задачі (stt).
// Авторизація — API-ключ з NVS (net.c).

typedef struct {
    int  status;              // HTTP-статус; 0 — немає відповіді
    bool reused;              // з'єднання вже було відкрите
    char retryAfter[16];      // при 429
    long remainRequests;      // x-ratelimit-remaining-requests (на добу); -1 — невідомо
    long remainTokens;        // x-ratelimit-remaining-tokens (на хвилину); -1 — невідомо
    float seconds;            // від запиту до відповіді
} HttpsMeta;

// Тіло запиту пише функція через httpsWrite()
typedef bool (*HttpsBodyFn)(void *ctx);
bool httpsWrite(const void *data, size_t len);

// Відкрити з'єднання заздалегідь (поки людина говорить); false — немає ключа чи мережі
bool httpsPrepare(const char *url);

// POST url. *resp — тіло відповіді (PSRAM, звільняти free), до maxResp байт.
// false — з'єднання не вдалося (meta->status = 0); інакше статус у meta.
bool httpsPost(const char *url, const char *contentType, size_t contentLen,
               HttpsBodyFn body, void *ctx, size_t maxResp, char **resp, HttpsMeta *meta);
