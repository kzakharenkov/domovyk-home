// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: AGPL-3.0-or-later
// Сповіщення в Telegram. Чатів може бути кілька: властивість telegram_chat — ID через кому
// (майстер «Налаштувати», крок «Telegram»; старий запис з одним ID працює як і раніше).
function telegramChatIds_() {
  return String(PropertiesService.getScriptProperties().getProperty("telegram_chat") || "")
    .split(",").map(s => s.trim()).filter(Boolean);
}

function sendTelegram(text)
{
  const token = PropertiesService
      .getScriptProperties()
      .getProperty("telegram_token");

  const chats = telegramChatIds_();

  if (!token || !chats.length)
    return;

  chats.forEach(chatId =>
    UrlFetchApp.fetch(
      "https://api.telegram.org/bot" +
      token +
      "/sendMessage",
      {
        method: "post",
        payload:
        {
          chat_id: chatId,
          text: text,
          parse_mode: "Markdown"
        },
        muteHttpExceptions: true
      }
    ));
}
