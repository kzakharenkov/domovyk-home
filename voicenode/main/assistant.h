// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

// Розбір фрази ШІ (API, сумісний з OpenAI /v1/chat/completions; типово Groq gpt-oss-120b):
// фраза + опис застосунків і стану контролера → JSON з діями й відповіддю → дії на контролері.
// Викликати лише із задачі stt (спільне HTTPS-з'єднання). true — усе вдалося (для світлодіода); reply — що сказати.
// listen — ШІ просить договорити (у фразі немає команди): слухати далі без слова активації.
void assistantStyleTest(int style);   // консоль «ask -s N»: наступна фраза — з цим характером щоразу
bool assistantHandle(const char *text, char *reply, size_t replySize, bool *listen);

// Основна модель вичерпала ліміт — до якого часу відповідає запасна (UTC); 0 — основна
time_t assistantFallbackUntil(void);
