// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#pragma once

#include <stdbool.h>
#include <stddef.h>

// Розбір фрази ШІ (API, сумісний з OpenAI /v1/chat/completions; типово Groq gpt-oss-120b):
// фраза + опис застосунків і стану контролера → JSON з діями й відповіддю → дії на контролері.
// Викликати лише із задачі stt (спільне HTTPS-з'єднання). true — усе вдалося (для світлодіода); reply — що сказати.
// listen — ШІ просить договорити (у фразі немає команди): слухати далі без слова активації.
bool assistantHandle(const char *text, char *reply, size_t replySize, bool *listen);
