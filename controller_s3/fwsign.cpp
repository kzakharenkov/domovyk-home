// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <Update.h>
#include "mbedtls/sha256.h"
#include "fwsign.h"
#include "sdfill.h"   // releaseSignatureOk — той самий ключ, що й для маніфесту файлів

#define SIG_MAX 72
static const char kMagic[8] = { 'D', 'M', 'V', 'K', 'S', 'I', 'G', '1' };

// Одна заливка за раз (обробник /update) — стан статичний, без купи
static mbedtls_sha256_context sha;
static bool shaActive = false;
static uint8_t tail[FW_SIG_TRAILER];   // останні байти, які ще можуть виявитись трейлером
static size_t tailLen = 0;

static bool emit(const uint8_t* p, size_t n, bool hash) {
  if (!n) return true;
  if (hash) mbedtls_sha256_update(&sha, p, n);
  return Update.write((uint8_t*)p, n) == n;
}

void fwSignBegin() {
  if (shaActive) mbedtls_sha256_free(&sha);
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0);
  shaActive = true;
  tailLen = 0;
}

bool fwSignWrite(const uint8_t* data, size_t len) {
  if (tailLen + len <= FW_SIG_TRAILER) {
    memcpy(tail + tailLen, data, len);
    tailLen += len;
    return true;
  }
  // Віддаємо все, крім останніх FW_SIG_TRAILER байт (спершу — притримане з попереднього шматка)
  size_t out = tailLen + len - FW_SIG_TRAILER;
  size_t fromTail = out < tailLen ? out : tailLen;
  if (!emit(tail, fromTail, true)) return false;
  memmove(tail, tail + fromTail, tailLen - fromTail);
  tailLen -= fromTail;
  size_t fromData = out - fromTail;
  if (!emit(data, fromData, true)) return false;
  memcpy(tail + tailLen, data + fromData, len - fromData);
  tailLen += len - fromData;
  return true;
}

FwSigResult fwSignFinish(bool allowUnsigned) {
  uint8_t hash[32];
  mbedtls_sha256_finish(&sha, hash);
  mbedtls_sha256_free(&sha);
  shaActive = false;

  bool hasTrailer = tailLen == FW_SIG_TRAILER && !memcmp(tail + SIG_MAX, kMagic, sizeof(kMagic));
  if (hasTrailer) {
    // DER: 0x30, довжина решти — повна довжина = tail[1] + 2
    size_t sl = tail[0] == 0x30 ? (size_t)tail[1] + 2 : 0;
    return releaseSignatureOk(hash, tail, sl) ? FWSIG_OK : FWSIG_BAD;
  }
  if (!allowUnsigned) return FWSIG_MISSING;
  // Власна прошивка без трейлера: притримані байти — кінець самого образу
  return emit(tail, tailLen, false) ? FWSIG_UNSIGNED : FWSIG_WRITE_ERR;
}

const char* fwSignResultText(FwSigResult r) {
  switch (r) {
    case FWSIG_OK:        return "підпис релізу правильний";
    case FWSIG_UNSIGNED:  return "власна прошивка без підпису (дозволено в налаштуваннях)";
    case FWSIG_MISSING:   return "образ не підписаний ключем релізів. Власну прошивку можна дозволити: "
                                 "Налаштування → «Дозволити власну прошивку», або прошити через USB";
    case FWSIG_BAD:       return "підпис образу неправильний — файл пошкоджено або підроблено";
    default:              return "помилка запису образу";
  }
}
