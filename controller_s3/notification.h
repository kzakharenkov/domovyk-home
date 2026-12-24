// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Черга Telegram бота з налаштувань (повідомлення Клавдії, POST /api/tg/send) і «Знайти чат».
// Сповіщення застосунків і системні — notify.h (з 2.2.0); updateNotification / dropNotification /
// notificationAlertActive оголошено тут, щоб застосунки не міняти, реалізація — у notify.cpp

#define TG_RTC_TEXT_LEN    200   // черга TG переживає рестарт (RTC-пам'ять)

#define TG_QUEUE_SIZE    5
#define TG_SEND_INTERVAL 3000  // мін. інтервал між повідомленнями (мс)

struct TgMessage {
  String text;
};

void initNotifications();
void updateNotification(uint32_t id, bool condition);
void dropNotification(uint32_t id);   // прибрати мовчки, без нормалізації
bool notificationAlertActive(uint32_t id);   // тривога висить (зокрема відновлена після рестарту)
String urlEncode(const String& s);
bool tgEnqueue(const String& text);

// Повідомлення ззовні (POST /api/tg/send — Клавдія): обробник веб-сервера віддає буфер (malloc) головному
// циклу, той ставить його в чергу. false — попередній ще не забрано (буфер лишається у того, хто викликав)
#define TG_EXT_TEXT_MAX  1000   // символів (не байтів) в одному повідомленні
#define TG_EXT_PER_HOUR  10     // не частіше за годину
bool tgSubmitExternal(char* text);
bool tgQueueFull();
bool telegramConfigured();
void telegramProcess();
void telegramFindStart(const String& token);   // «Знайти чат»: getUpdates на вимогу (порожній — збережений токен)
void telegramFindStatus(String& out);          // {"state":"idle|wait|done|error","error"?,"chats":[{id,name}]}
bool isTelegramBusy();
bool telegramCanSend();   // є черга і умови для відправки (Wi-Fi, heap)
