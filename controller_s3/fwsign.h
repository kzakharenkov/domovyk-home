// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef FWSIGN_H
#define FWSIGN_H

#include <Arduino.h>

// Підписаний образ прошивки для OTA (рішення 2026-12-14, docs/PUBLICATION-PLAN.md).
// Реліз = образ arduino-cli + трейлер FW_SIG_TRAILER байт: DER-підпис ECDSA-SHA256 ключем релізів над
// усіма байтами образу (доповнений нулями до 72) і 8 байт «DMVKSIG1». Підписує
// tools/publish/sign_release.py firmware. Завантажувач ESP32 читає образ за довжиною із заголовка,
// тож трейлер не заважає й прошивці через USB (ESP Web Tools шиє той самий файл).
//
// Прошивка пише в розділ OTA все, крім останніх FW_SIG_TRAILER байт (їх притримує), і лише в кінці
// вирішує: підпис правильний — Update.end; немає підпису — лише з дозволом «власна прошивка» (хвіст
// дописується як частина образу); неправильний — скасування.

#define FW_SIG_TRAILER 80

enum FwSigResult : uint8_t {
  FWSIG_OK,          // підписано ключем релізів
  FWSIG_UNSIGNED,    // без підпису, але власну прошивку дозволено
  FWSIG_MISSING,     // без підпису, власну прошивку не дозволено
  FWSIG_BAD,         // підпис є, але неправильний (пошкоджено або підроблено)
  FWSIG_WRITE_ERR    // Update.write не прийняв хвіст
};

void fwSignBegin();                                   // після Update.begin
bool fwSignWrite(const uint8_t* data, size_t len);    // замість Update.write; false — помилка запису
FwSigResult fwSignFinish(bool allowUnsigned);         // перед Update.end / Update.abort
const char* fwSignResultText(FwSigResult r);          // для відповіді «FAIL: …» і журналу

#endif
