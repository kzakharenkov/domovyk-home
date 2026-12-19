// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef SDFILL_H
#define SDFILL_H

#include <Print.h>

// Автонаповнення й відновлення файлів з релізу (O8, docs/ONBOARDING-DESIGN.md).
// Джерело — реліз версії поточної прошивки: manifest.json (шлях, розмір, SHA-256 кожного файлу)
// + manifest.sig (ECDSA P-256, публічний ключ — у прошивці). Файл приймається, лише якщо підпис
// правильний, хеш збігається, а шлях дозволений списком у прошивці. Конфіги користувача — лише
// створюються з шаблону, коли файлу немає; ніколи не перезаписуються.

void sdFillInit();                 // після старту веб-сервера: вирішити, чи потрібна перевірка
void sdFillTick();                 // з NORMAL_MODE: один файл за прохід
void sdFillStart(bool full);       // кнопка «Перевірити й відновити файли» (full — хеші всіх файлів)
bool sdFillWebMissing();           // немає сторінок UI — віддавати вбудовану сторінку
bool sdFillSetupMode();            // файлів немає на старті: лише наповнення, без BLE/хмари/застосунків
void sdFillStatusJson(Print& out); // стан для /api/sdfill/status
extern const char SDFILL_PAGE[];   // вбудована сторінка (поки файлів немає)

// Підпис ключем релізів (DER, ECDSA P-256) над SHA-256 — спільна перевірка маніфесту й образу прошивки
bool releaseSignatureOk(const uint8_t hash[32], const uint8_t* sig, size_t len);

#endif
