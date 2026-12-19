// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "cJSON.h"
#include "esp_err.h"

// Пам'ятки: записи без часу — «Запам'ятай: дав англійський словник Олегу», «Поклала паспорт у верхню шухляду».
// Самі не звучать і не зникають. Клавдія перелічує їх («що я міг забути») і шукає в них («кому я дав
// словник?»). До NOTES_MAX у /cfg/notes.json, з датою запису. Сторінка — /notes (web.c), під PIN.

#define NOTES_MAX        50
#define NOTES_TEXT_MAX   128     // байти UTF-8
#define NOTES_CLEAR_S    30      // «очисти всі» — підтвердження «так» чекає стільки

esp_err_t notesInit(void);       // після configInit (LittleFS)

// Очевидна фраза про пам'ятки чи нагадування («нагадай», «запам'ятай», «запиши», «забудь», «позичив»…) —
// одразу окремий запит пам'яті до ШІ (assistant.c), без застосунків контролера
bool notesAbout(const char *text);

// Стан для ШІ: сьогоднішня дата й усі пам'ятки (mN, дата, текст)
void notesDescribe(char *out, size_t size);

// Дії ШІ: note_add, note_edit, note_off. *handled = false — не дія пам'яток. msg — що зроблено або чому ні.
// note_off «all» без підтвердження нічого не видаляє: *askClear = true, msg — запитання
bool notesAction(const cJSON *action, bool *handled, bool *askClear, char *msg, size_t msgSize);

// Відповідь на запитання «Видалити всі пам'ятки?» (протягом NOTES_CLEAR_S): true — фразу оброблено, reply готова
bool notesClearReply(const char *text, char *reply, size_t size);

// Сторінка й консоль
typedef void (*NotesRowFn)(void *ctx, uint32_t id, int64_t at, const char *text);
void notesList(NotesRowFn fn, void *ctx);         // новіші зверху
bool notesAdd(const char *text, uint32_t *id);
bool notesEdit(uint32_t id, const char *text);
int  notesDelete(const uint32_t *ids, int n);     // скільки видалено
void notesPrint(void);                            // консоль «notes»
