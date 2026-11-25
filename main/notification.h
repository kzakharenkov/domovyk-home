// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#pragma once

// ============================================================
// NOTIFICATION FLAGS
// ============================================================

#define NF_ALERT        0x01
#define NF_TEXT_SENT    0x02
#define NF_AUDIO_SENT   0x04
#define NF_RESTORED     0x08   // відновлено з RTC після рестарту, ще не підтверджено
#define NF_SEEN         0x10   // застосунок оновив подію після старту
#define NF_PENDING      0x20   // лише в RAM: чекає обробки в поточному проході
#define NF_REMOVE       0x40   // лише в RAM: повернулась у норму, видалити

// Стан сповіщень і черга TG переживають рестарт (RTC-пам'ять): уже надіслані
// тривоги не повторюються. Поки дані після старту не оновились, «норму» для
// відновлених тривог не приймаємо
#define NOTIFY_RTC_EVENTS  16
#define NOTIFY_GRACE_MS    120000
#define TG_RTC_TEXT_LEN    200
#define NOTIFY_RETRY_MS    60000   // повтор необробленої події (нічний фільтр, немає в apps.json)

// ============================================================
// EVENT STRUCTURE
// ============================================================

struct NotificationEvent
{
    uint32_t id;
    uint8_t flags;
    uint32_t retryAt = 0;   // millis(): не раніше — наступна спроба обробки
};

#define TG_QUEUE_SIZE    5
#define TG_SEND_INTERVAL 3000  // мін. інтервал між повідомленнями (мс)

struct TgMessage {
  String text;
};

void initNotifications();
void updateNotification(uint32_t id, bool condition);
void dropNotification(uint32_t id);   // прибрати мовчки, без нормалізації
String urlEncode(const String& s);
bool tgEnqueue(const String& text);
void telegramProcess();
void processNotifications();
bool isTelegramBusy();
bool telegramCanSend();   // є черга і умови для відправки (Wi-Fi, heap)
