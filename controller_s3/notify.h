// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <Arduino.h>

// ============================================================
// Сповіщення (з 2.2.0): окрема сторінка notify.html замість налаштувань у кожному застосунку.
//
//   /channels.json      {"channels":[{"id":"c1","type":"tg|viber|sound|voice|hook","name":…, поля типу}]}
//   /channel_keys.json  {"c1":"<токен>", …} — секрети каналів (Telegram, Viber), як security_settings.json
//   /notifications.json {"notifs":[{"slot":0,"name":…,"src":[…],"ch":[…],"at","nt","vt",
//                        "aw","nw","normal","night","morning","rep"}]}
//
// Джерело (src): id застосунку (тривога / норма; «Керування пристроєм» — увімкнено / вимкнено) або
// системне: sys:start (старт контролера), sys:batt (батарея датчика), sys:nodata (немає даних від датчиків умови).
// Канал: Telegram (свій бот і чат), Viber-канал, Звук (WAV тут чи на іншому контролері), Клавдія (голос,
// POST /say), Вебхук (свій HTTP-запит). Одне сповіщення — до 8 джерел і до 8 каналів.
//
// Стан подій (що вже надіслано, що змовчано вночі) — маски за slot сповіщення (0…31), переживає рестарт у
// RTC. Доставка — черга в головному циклі, повтор до 10 хв; журнал — останні 50 записів у PSRAM.
// Перенесення старих налаштувань було лише в 2.2.0 (прибрано в 2.2.1: на S3 сповіщення вже налаштовано вручну);
// поля alert у apps.json лишаються — з них id тривоги і опитування Клавдії.
// ============================================================

#define NOTIFY_FILE        "/notifications.json"
#define CHANNELS_FILE      "/channels.json"
#define CHANNEL_KEYS_FILE  "/channel_keys.json"

#define NOTIFY_MAX         32     // сповіщень (slot 0…31 — біт у масках подій)
#define CHANNEL_MAX        8
#define NOTIFY_SRC_MAX     8      // джерел в одному сповіщенні
#define NOTIFY_TEXT_CHARS  200    // символів у тексті (байтів — до ×3)
#define NOTIFY_LOG_MAX     50
#define NOTIFY_QUEUE_MAX   10
#define NOTIFY_RETRY_WINDOW_MS (10UL * 60UL * 1000UL)
#define NOTIFY_RETRY_GAP_MS    30000UL

void notifyInit();                 // setup(): кеш, стан тривог з RTC
void notifyProcess();              // loop(): події, ніч → ранок, повтори, черга доставки
void notifyAppsChanged();          // apps.json змінено — «Керування пристроєм» перечитати
int  notifyActiveCount();          // тривог, що тривають (червона цифра на дзвонику)
void setupNotifyApi();             // /api/notify/*

// Системна подія: src — "sys:start" | "sys:batt" | "sys:nodata"; text — готовий текст ({text} у шаблоні);
// alert=false — повернення в норму (лише sys:nodata). Лише з головного циклу
void notifySystem(const char* src, bool alert, const char* name, const String& text);
