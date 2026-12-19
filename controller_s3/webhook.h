// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <Arduino.h>

// ============================================================
// Вебхук застосунку (з 2.0.1): на подію застосунку — HTTP-запит на адресу користувача.
// Налаштування — /webhooks.json, за id застосунку (окремо від apps.json: адреса й шаблон —
// сотні байтів, а застосунки розбираються маленьким документом):
//   {"hooks":[{"app":"vc_17...","url":"https://…","method":"POST","type":"json","body":"…","header":"…"}]}
// Подія: застосунок із тривогою — тривога / норма (state alert|normal, разом зі сповіщенням,
// але й уночі — ніч вирішує приймач); «Керування пристроєм» — вихід увімкнено / вимкнено (on|off).
// Шаблон вмісту й адреса — з підстановками {text} {name} {state} {ts} {night} {v1}…{v4},
// екранування — за типом вмісту (JSON / форма / текст). Telegram — лише окремий випадок шаблону.
// Доставка — у головному циклі, як Telegram: успіх — HTTP 2xx/3xx (Apps Script відповідає 302),
// інакше повтор до 10 хв від події; час події ({ts}) — початковий.
// ============================================================

#define WEBHOOKS_FILE        "/webhooks.json"
#define WH_URL_MAX           400
#define WH_BODY_MAX          512     // шаблон вмісту
#define WH_HEADER_MAX        200
#define WH_QUEUE_SIZE        6
#define WH_RETRY_WINDOW_MS   (10UL * 60UL * 1000UL)
#define WH_RETRY_GAP_MS      30000UL
#define WH_TIMEOUT_MS        10000UL
#define WH_VARS              4       // {v1}…{v4}
#define WH_APPID_MAX         48      // id застосунку: «value_control_1780995129101» — 27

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

// Подія застосунку: зібрати запит за його налаштуванням (якщо є) і поставити в чергу.
// Лише з головного циклу (читає /webhooks.json)
void webhookFire(const char* appId, const WebhookVars& vars);

void webhookProcess();       // головний цикл: надсилання й повтори, стеження за «Керуванням пристроєм»
void webhookAppsChanged();   // apps.json змінено — перечитати, за чим стежити
void setupWebhookApi();      // GET /api/webhook, POST /api/webhook/save, /api/webhook/test, GET /api/webhook/test
