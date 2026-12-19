// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "EspNowCrypto.h"

#ifdef ESP32
  #include "esp_system.h"
  #include "mbedtls/aes.h"
#endif

#ifdef ESP8266
  extern "C" {
    #include "user_interface.h"
  }
  #include <bearssl/bearssl_block.h>
#endif

// ==========================
// NONCE
// ==========================
uint32_t generateNonce()
{
#ifdef ESP32
  return esp_random();
#else
  return os_random();
#endif
}

// ==========================
// XOR encryption
// ==========================
void encryptPayload(uint8_t* data, size_t len,
                    const uint8_t* key,
                    uint32_t nonce)
{
  for (size_t i = 0; i < len; i++) {
    uint8_t n = (nonce >> ((i % 4) * 8)) & 0xFF;
    data[i] ^= key[i % 16] ^ n;
  }
}

void decryptPayload(uint8_t* data, size_t len,
                    const uint8_t* key,
                    uint32_t nonce)
{
  // XOR symmetric
  encryptPayload(data, len, key, nonce);
}

// ==========================
// CRC16 (простий і швидкий)
// ==========================
uint16_t crc16(const uint8_t* data, size_t len)
{
  uint16_t crc = 0xFFFF;

  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (uint8_t j = 0; j < 8; j++) {
      if (crc & 1)
        crc = (crc >> 1) ^ 0xA001;
      else
        crc >>= 1;
    }
  }

  return crc;
}

// ==========================
// AES-128-CTR
// ==========================
// Лічильний блок: nonce (4 байти, little-endian) + 8 нулів + 32-бітний
// лічильник big-endian від 0. mbedtls і BearSSL дають однаковий потік.
void aesCtrCrypt(uint8_t* data, size_t len,
                 const uint8_t* key,
                 uint32_t nonce)
{
  uint8_t iv[16] = {0};
  memcpy(iv, &nonce, 4);

#ifdef ESP32
  mbedtls_aes_context ctx;
  mbedtls_aes_init(&ctx);
  mbedtls_aes_setkey_enc(&ctx, key, 128);

  uint8_t stream[16];
  size_t off = 0;
  mbedtls_aes_crypt_ctr(&ctx, len, &off, iv, stream, data, data);

  mbedtls_aes_free(&ctx);
#else
  br_aes_ct_ctr_keys ctx;
  br_aes_ct_ctr_init(&ctx, key, 16);
  br_aes_ct_ctr_run(&ctx, iv, 0, data, len);
#endif
}
