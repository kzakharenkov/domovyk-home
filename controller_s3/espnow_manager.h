// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <stdint.h>

struct PollState {
    uint8_t nodeId;
    uint32_t lastPoll;
};

enum MsgType : uint8_t {
  MSG_CMD   = 1,
  MSG_ACK   = 2,
  MSG_POLL  = 3,
  MSG_STATE = 4,
  MSG_HELLO = 5,
  MSG_HELLO_ACK = 6,
  MSG_INFO  = 7,   // вузол → контролер: варіант, версія, flash (лише на CMD_INFO і після OTA)
  MSG_OTA   = 8,   // контролер → вузол: EspNowOtaPacket
  MSG_EVENT_ACK = 9   // контролер → вузол: подію (MSG_STATE з cmd = STATE_ACK_REQ) прийнято, seq — її
};

#define CMD_RELAY_SET 1
#define CMD_INFO      2
#define CMD_OTA       3
#define CMD_KEY_FREE  4   // ключниця (2.1.0): value — біти слотів, які вузол має забути

// Ключниця (тип пристрою 5, 2.1.0): val0 — біти «ключ на гачку», val2 — біти зайнятих слотів
// (+256 — новий гачок не вмістився). Контролер розкладає val0 на параметри key1…key8
#define DEVTYPE_KEY_HOLDER 5
#define KEY_SLOTS          8
#define KEY_NO_ROOM        256

// MSG_STATE.cmd: вузол чекає MSG_EVENT_ACK і повторює подію, доки його немає.
// Старий контролер поле cmd у STATE не читає — для нього це звичайний STATE
#define STATE_ACK_REQ 1

struct __attribute__((packed)) HelloPacket {
  uint8_t  version;
  uint8_t  type;      // MSG_HELLO
  uint8_t  nodeId;
  uint32_t nonce;
  uint8_t  lmk[16];
  uint8_t  device_type;
};

struct __attribute__((packed)) EspNowPacketV3 {
  uint8_t  version;
  uint8_t  type;
  uint8_t  nodeId;

  uint32_t nonce;

  uint8_t  targetId;
  uint8_t  sourceId;
  uint8_t  seq;
  uint8_t  cmd;
  uint8_t  value;
  uint16_t signature;
  float    fvalue[3];

  uint16_t crc;
};

// Команда OTA: облікові дані Wi-Fi й одноразовий токен. Шифрується AES-128-CTR
// (aesCtrCrypt) від ssid до crc. Структура продубльована у вузлах (node_ota.h)
struct __attribute__((packed)) EspNowOtaPacket {
  uint8_t  version;   // 3
  uint8_t  type;      // MSG_OTA
  uint8_t  nodeId;
  uint32_t nonce;

  char     ssid[33];  // від цього поля і до crc — шифрується
  char     pass[65];
  uint32_t ip;        // IP контролера
  uint16_t port;
  uint32_t token;
  uint32_t size;      // розмір .bin
  uint8_t  md5[16];
  uint16_t signature;

  uint16_t crc;
};

struct RxPacketEntry {
    EspNowPacketV3 pkt;
};

extern uint8_t seqCounter;
extern uint8_t wifi_channel;

// ===== CRC =====
uint16_t crc16(const uint8_t* data, size_t len);

// ===== API =====
void espnowInit();
bool parseMac(const char* str, uint8_t* mac);
void handlePolling();
bool setPollingPeer(const uint8_t* mac);
void bytesToHex(const uint8_t* in, size_t len, char* out);
bool hexToBytes(const char* hex, uint8_t* out, size_t len);
uint8_t hexCharToByte(char c);
bool enqueueRxPacket(const uint8_t* data);
void sendENCPacket(uint8_t* mac, uint8_t* lmk, uint8_t pkt_type,
                   uint8_t cmd, uint8_t value, uint8_t viaId, uint8_t targetId);
// Ротація ключа відомого вузла: новий ключ — у кеш RAM і одразу опитування вузлу цим ключем (вузол
// записує новий ключ, лише отримавши пакет контролера ним). З loop task (provision.cpp, tryUpdateLmk)
void espnowConfirmRekey(uint8_t nodeId, const uint8_t* mac, const uint8_t* lmk);
void buildENCPacket(EspNowPacketV3& pkt, const uint8_t* lmk, uint8_t pkt_type,
                    uint8_t cmd, uint8_t value, uint8_t nodeId);
void sendBroadcast(const uint8_t* data, size_t len);
PollState* getPollState(uint8_t nodeId);
void processEspNowPacket(const uint8_t* data, int len);
void processEspNowPackets();
