// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <Arduino.h>

// ============================================================
// Підстановки й приховування секретів для HTTP-запитів сповіщень (з 2.2.0 — допоміжне для notify.cpp;
// вебхук застосунку тепер — канал «Вебхук» на сторінці сповіщень, /webhooks.json лишається для відкату).
// Шаблон вмісту й адреса — з підстановками {text} {name} {state} {ts} {night} {v1}…{v4},
// екранування — за типом вмісту (JSON / форма / текст).
// ============================================================

#define WH_URL_MAX           400
#define WH_BODY_MAX          512     // шаблон вмісту
#define WH_HEADER_MAX        200
#define WH_TIMEOUT_MS        10000UL
#define WH_VARS              4       // {v1}…{v4}
#define WH_MASK              "•••"

// Значення для підстановок
struct WebhookVars
{
    const char* name = "";
    const char* state = "";     // alert | normal | on | off
    const char* text = "";
    uint32_t ts = 0;            // час події, Unix (0 — годинник ще не встановлено)
    float v[WH_VARS] = { 0 };
    uint8_t vok = 0;            // біт i — значення v[i] є
};

// Підстановки в рядку; enc: 0 — як є, 1 — JSON-рядок (без лапок), 2 — для адреси (urlencode)
String webhookExpand(const char* tpl, const WebhookVars& vars, uint8_t enc);

// Секрети в адресі (токен бота /bot<id>:<секрет>/, параметри key/token/secret/pass/sig) і заголовку — «•••»
String webhookMaskUrl(const String& url);
String webhookMaskHeader(const String& h);
// Поле зі сторінки: приховане збережене значення → збережене
String webhookUnmask(const String& incoming, const String& stored, String (*mask)(const String&));

// https://host[:port]/path?query → частини; false — адреса не http(s)
bool webhookSplitUrl(const String& url, bool& https, String& host, uint16_t& port, String& path);
