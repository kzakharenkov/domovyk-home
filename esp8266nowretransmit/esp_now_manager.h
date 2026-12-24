// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef ESP_NOW
#define ESP_NOW
#include <Arduino.h>

#define ESPNOW_CHANNEL 1
#define CMD_RELAY_SET 1
#define CMD_INFO      2
#define CMD_KEY_FREE  4   // ключниця: value — біти слотів, які вузол має забути (контролер S3 2.1.0)
#define CMD_EXPLORE   5   // режим explore (1.0.23): value — EXPLORE_ON / EXPLORE_REPORT / EXPLORE_OFF (explore.h)

// Скільки після ретрансляції пакета чекаємо відповідь адресата, щоб переслати її назад
#define RETRANSMIT_REPLY_WINDOW 3000

// Відкладена дія: callback прийому лише виставляє її, виконує loop()
enum ActionType : uint8_t {
    SEND_STATE  = 1,
    RUN_COMMAND = 3,
    SEND_INFO   = 4,
    RUN_OTA     = 5
};

enum MsgType : uint8_t {
    MSG_CMD   = 1,
    MSG_ACK   = 2,
    MSG_POLL  = 3,
    MSG_STATE = 4,
    MSG_HELLO = 5,
    MSG_INFO  = 7,   // варіант, версія, flash — лише на CMD_INFO і після OTA
    MSG_OTA   = 8,   // EspNowOtaPacket (node_ota.h)
    MSG_EVENT_ACK = 9,  // контролер прийняв подію (STATE з cmd = STATE_ACK_REQ), seq — її
    MSG_EXPLORE   = 10  // звіт explore (1.0.23): seq — номер пакета (0xFF — «увійшов»), cmd — записів усього,
                        // value — записів у пакеті, fvalue — ExploreEntry (explore.h)
};

// MSG_STATE.cmd: чекаємо MSG_EVENT_ACK. Старий контролер поле не читає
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
    uint8_t  sourceId;   // від цього поля і до crc — шифрується
    uint8_t  seq;
    uint8_t  cmd;
    uint8_t  value;
    uint16_t signature;
    float    fvalue[3];

    uint16_t crc;
};

extern uint8_t broadcastMac[];
extern bool eventDone;   // подію підтверджено або вікно EVENT_ACK_WINDOW минуло

void sendPacketV3(uint8_t *mac, EspNowPacketV3 &pkt);
void onReceive(uint8_t *mac, uint8_t *data, uint8_t len);
void esp_now_start();
void sendACK();
void retransmit(EspNowPacketV3 &pkt);
void sendState();
void hangleAction();
void sendHello();
void sendEvent(uint8_t state);
void sendInfo(uint8_t result);
void scheduleOtaReport(uint8_t result);
#ifdef EVENT_FORWARD
void forwardLoop();
#endif
#endif
