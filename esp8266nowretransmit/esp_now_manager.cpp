// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <espnow.h>
#include "ds.h"
#include "esp_now_manager.h"
#include "io.h"
#include "provision.h"
#include "EspNowCrypto.h"
#include "node_ota.h"
#include "version.h"
#include "keys.h"
#include "sniff.h"
#include "explore.h"
#include "config.h"
#ifdef SOLAR
#include "solar.h"
#endif

uint8_t broadcastMac[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
uint8_t lastSeq = 0;
uint8_t retransmitNodeId = 0;   // кому востаннє ретранслювали (0 = нікому)
uint32_t retransmitTs = 0;      // коли
uint8_t action = 0;

// nonce останнього пакета в ефірі — прийнятого або власного. Власний пакет
// може повернутись від ретранслятора; за nonce його відкидаємо.
static uint32_t lastNonce = 0;

bool eventDone = false;
static uint8_t eventSeq = 0;              // seq події, контролер повертає його в MSG_EVENT_ACK
static volatile bool eventAcked = false;

// Результат OTA, який ще треба донести контролеру разом з відповіддю на опитування:
// пакети одразу після старту губляться, а відповідь на POLL доходить завжди
#define OTA_REPORT_POLLS 3
static uint8_t otaReportLeft = 0;
static uint8_t otaReportCode = 0;

// Шифрує payload ключем цього вузла, рахує CRC і відправляє
void sendPacketV3(uint8_t *mac, EspNowPacketV3 &pkt)
{
    pkt.version = 3;
    pkt.nonce = generateNonce();
    pkt.signature = 0xBEEF;
    encryptPayload(
        (uint8_t*)&pkt.sourceId,
        sizeof(pkt) - offsetof(EspNowPacketV3, sourceId) - sizeof(pkt.crc),
        cfg.lmk,
        pkt.nonce
    );

    pkt.crc = 0;
    pkt.crc = crc16((uint8_t*)&pkt, sizeof(pkt));
    lastNonce = pkt.nonce;
    esp_now_send(mac, (uint8_t*)&pkt, sizeof(pkt));
}

void esp_now_start()
{
    wifi_set_channel(ESPNOW_CHANNEL);
    esp_now_init();
    esp_now_set_self_role(ESP_NOW_ROLE_SLAVE);
    esp_now_register_recv_cb(onReceive);

    esp_now_add_peer(broadcastMac, ESP_NOW_ROLE_CONTROLLER, ESPNOW_CHANNEL, NULL, 0);
}

void sendACK()
{
    EspNowPacketV3 ack{};
    ack.type   = MSG_ACK;
    ack.nodeId = cfg.nodeId;
    ack.seq    = lastSeq;
    ack.value  = relayState;
    sendPacketV3(broadcastMac, ack);
}

// Маркер варіанту в образі: контролер шукає його в завантаженому .bin
static const char fwMarker[] __attribute__((used)) = "CLDLS-NODE:" NODE_FW_NAME ";";

// Відповідь на CMD_INFO і перший старт після OTA. result — код OtaResult
void sendInfo(uint8_t result)
{
    asm volatile("" :: "r"(fwMarker));   // не дати лінкеру викинути маркер

    EspNowPacketV3 pkt{};
    pkt.type = MSG_INFO;
    pkt.nodeId = cfg.nodeId;
    pkt.value = NODE_FW_VARIANT;
    pkt.cmd = result;
    pkt.fvalue[0] = NODE_FW_VERSION_CODE;
    pkt.fvalue[1] = ESP.getFlashChipRealSize() / 1024;
    pkt.fvalue[2] = ESP.getFreeSketchSpace() / 1024;

    sendPacketV3(broadcastMac, pkt);
}

void scheduleOtaReport(uint8_t result)
{
    otaReportCode = result;
    otaReportLeft = OTA_REPORT_POLLS;
}

void sendState()
{
    EspNowPacketV3 pkt{};
    pkt.type = MSG_STATE;
    pkt.nodeId = cfg.nodeId;
    pkt.value = relayState;
    pkt.fvalue[0] = temperature;
#ifdef SNIFF_DIAG
    // експеримент (sniff.h): замість температури й порожніх полів — результат прослуховування
    pkt.fvalue[0] = sniffLayoutOk();
    pkt.fvalue[1] = sniffCtrlRssi();
    pkt.fvalue[2] = sniffNodeRssi();
#endif
#ifdef VER3
    // ті самі поля, що й у події: стан контакту, батарея, температура J3
    pkt.value = getEventState();
    pkt.fvalue[0] = pkt.value;
    pkt.fvalue[1] = batteryVoltage();
    pkt.fvalue[2] = sensorTemperature();
#ifdef KEYS_DEFINED
    pkt.fvalue[2] = keysSlots();        // ключниця: val2 — зайняті слоти
#endif
#endif
#ifdef SOLAR
    // Ті самі поля, що й у старій прошивці esp8266solar: прив'язки val0..val2
    // у devices.json вузла лишаються чинними
    pkt.value = solarStatus();   // біти SOLAR_ST_* (solar.h)
    pkt.fvalue[1] = humidity;
    pkt.fvalue[2] = solarCurrent;
#endif

    sendPacketV3(broadcastMac, pkt);
}

// Датчик подій: шле стан одразу після старту й повторює з випадковою паузою, доки
// контролер не підтвердить (MSG_EVENT_ACK), але не довше EVENT_ACK_WINDOW
void sendEvent(uint8_t state)
{
    static uint32_t firstSend = 0;
    static uint32_t lastSend = 0;
    static uint32_t ackTs = 0;
    static uint16_t pause = 0;
    static uint8_t sent = 0;

    if (eventDone) return;

    uint32_t now = millis();

    // Без конфігурації слати нічого — лише дати час натиснути кнопку провізії
    if (noconfig)
    {
        if (now >= NOCONFIG_AWAKE) eventDone = true;
        return;
    }

    if (eventAcked)
    {
        if (ackTs == 0)
        {
            ackTs = now;
            Serial.printf("Event ACK: %u ms, packets %u\n", (unsigned)(now - firstSend), sent);
        }
#ifdef KEY_FREE_WAIT
        // ключниця з DS18B20: контролер слідом за ACK може надіслати CMD_KEY_FREE
        if (now - ackTs >= KEY_FREE_WAIT) eventDone = true;
#else
        if (now - ackTs >= EVENT_ACK_GRACE) eventDone = true;
#endif
        return;
    }

    if (sent == 0)
    {
        eventSeq = os_random() % 255 + 1;
        firstSend = now;
    }
    else
    {
        if (now - firstSend >= EVENT_ACK_WINDOW)
        {
            Serial.printf("Event: no ACK, packets %u\n", sent);
            eventDone = true;
            return;
        }
        if (now - lastSend < pause) return;
    }

    lastSend = now;
    pause = EVENT_RETRY_MIN + os_random() % (EVENT_RETRY_MAX - EVENT_RETRY_MIN + 1);

    EspNowPacketV3 pkt{};
    pkt.type = MSG_STATE;
    pkt.nodeId = cfg.nodeId;
    pkt.seq = eventSeq;
    pkt.cmd = STATE_ACK_REQ;
    pkt.value = state;
    pkt.fvalue[0] = (float)state;
#ifdef VER3
    pkt.fvalue[1] = batteryVoltage();   // напруга батареї, В (R24/R25 на ADC) → параметр val1
    pkt.fvalue[2] = sensorTemperature();   // виносний DS18B20 на J3, °C → val2; NAN — сенсора немає
#ifdef KEYS_DEFINED
    pkt.fvalue[2] = keysSlots();           // ключниця: val2 — біти зайнятих слотів (+256 — немає місця)
#endif
#endif

    sendPacketV3(broadcastMac, pkt);
    sent++;
    if (sent == 1)
    {
        Serial.print("Event sent:");
        Serial.println(state);
    }
}

#ifdef EVENT_FORWARD
// Пересилання подій і їх підтверджень (1.0.22), один перехід. Позначка — відкритий targetId: вузол шле STATE
// з targetId = 0, контролер MSG_EVENT_ACK — з targetId = nodeId; копія від ретранслятора — навпаки, і таку
// копію вже ніхто не пересилає. Старі вузли поле в цих пакетах не перевіряють, тож ACK-копію приймають;
// S3 з 2.1.6 підтверджує й переслану подію, дублікати відкидає за nonce. Payload не чіпаємо (він зашифрований
// ключем вузла), лише targetId і CRC
struct ForwardEntry
{
    EspNowPacketV3 pkt;
    uint32_t due;
};

static ForwardEntry fwdQueue[FORWARD_QUEUE];
static volatile uint8_t fwdHead = 0, fwdTail = 0;

static void markForwarded(EspNowPacketV3 &pkt, uint8_t targetId)
{
    pkt.targetId = targetId;
    pkt.crc = 0;
    pkt.crc = crc16((uint8_t*)&pkt, sizeof(pkt));
}

// З callback прийому: лише поставити копію в чергу, відправляє forwardLoop()
static void forwardLater(const EspNowPacketV3 &pkt, uint8_t targetId)
{
    uint8_t next = (fwdHead + 1) % FORWARD_QUEUE;
    if (next == fwdTail) return;

    ForwardEntry &e = fwdQueue[fwdHead];
    e.pkt = pkt;
    markForwarded(e.pkt, targetId);
    e.due = millis() + FORWARD_DELAY_MIN + os_random() % (FORWARD_DELAY_MAX - FORWARD_DELAY_MIN + 1);
    fwdHead = next;
}

void forwardLoop()
{
    while (fwdTail != fwdHead)
    {
        ForwardEntry &e = fwdQueue[fwdTail];
        if ((int32_t)(millis() - e.due) < 0) return;
#ifdef DEBUG_NOW
        Serial.printf("Forward: type %u node %u\n", e.pkt.type, e.pkt.nodeId);
#endif
        esp_now_send(broadcastMac, (uint8_t*)&e.pkt, sizeof(e.pkt));
        fwdTail = (fwdTail + 1) % FORWARD_QUEUE;
    }
}
#endif

// Пересилає чужий пакет далі: payload не чіпає (він зашифрований ключем
// кінцевого вузла), лише переставляє nodeId на адресата й перераховує CRC
void retransmit(EspNowPacketV3 &pktv3)
{
#ifdef DEBUG_NOW
    Serial.println("Retransmit:");
#endif
    pktv3.nodeId = pktv3.targetId;
    retransmitNodeId = pktv3.targetId;
    retransmitTs = millis();
    pktv3.crc = 0;
    pktv3.crc = crc16((uint8_t*)&pktv3, sizeof(pktv3));
    esp_now_send(broadcastMac, (uint8_t*)&pktv3, sizeof(pktv3));
}

void hangleAction()
{
    if (noconfig) return;

    switch (action)
    {
        case SEND_STATE:
#ifdef DEBUG_NOW
            Serial.println("Get poll:");
#endif
            sendState();
            action = 0;

            if (otaReportLeft)
            {
                otaReportLeft--;
                delay(20);
                sendInfo(otaReportCode);
            }
            break;

        case RUN_COMMAND:
            setRelay();
            sendACK();
            action = 0;
#ifdef DEBUG_NOW
            Serial.println("Sent ACK on command");
#endif
            break;

        case SEND_INFO:
            sendInfo(OTA_OK);
            action = 0;
            break;

        case RUN_OTA:
#ifdef DEBUG_NOW
            Serial.println("OTA start");
#endif
            otaRun();   // не повертається
            break;
    }
}

// ===== Receive =====
void onReceive(uint8_t *mac, uint8_t *data, uint8_t len)
{
    if (len < 1) return;
#ifdef SNIFF_DIAG
    sniffOnEspNowRx(mac, data, len);
#endif
#ifdef EXPLORE
    exploreRecord(mac, data, len);   // до перевірки nonce: копії від різних ретрансляторів — різні MAC
#endif

    uint8_t version = data[0];

    // Команда OTA — окремий розмір пакета, ретрансляції не підлягає
    if (version == 3 && len == sizeof(EspNowOtaPacket))
    {
        if (!noconfig && otaAccept(data, len, cfg.nodeId, cfg.lmk))
            action = RUN_OTA;
        return;
    }

    if (version == 3 && len == sizeof(EspNowPacketV3))
    {
        EspNowPacketV3 pkt;
        memcpy(&pkt, data, len);

        if (pkt.nonce == lastNonce) return;
        lastNonce = pkt.nonce;

        uint16_t crc = pkt.crc;
        pkt.crc = 0;
        if (crc != crc16((uint8_t*)&pkt, sizeof(pkt)))
        {
#ifdef DEBUG_NOW
            Serial.println("CRC Error");
#endif
            return;
        }

        if (pkt.nodeId != cfg.nodeId)
        {
            // Зворотний шлях: відповідь вузла, якому ми щойно ретранслювали,
            // пересилаємо далі без змін. Вона зашифрована ключем того вузла,
            // і контролер шукає ключ за його nodeId.
            if (retransmitNodeId != 0 &&
                pkt.nodeId == retransmitNodeId &&
                (pkt.type == MSG_STATE || pkt.type == MSG_ACK) &&
                millis() - retransmitTs < RETRANSMIT_REPLY_WINDOW)
            {
#ifdef DEBUG_NOW
                Serial.println("Retransmit reply:");
#endif
#ifdef EVENT_FORWARD
                markForwarded(pkt, pkt.nodeId);   // копію не пересилають інші ретранслятори
                esp_now_send(broadcastMac, (uint8_t*)&pkt, sizeof(pkt));
#else
                esp_now_send(broadcastMac, data, len);
#endif
                return;
            }
#ifdef EVENT_FORWARD
            // Подія датчика (і відповідь будь-якого вузла) — контролерові; його підтвердження — датчикові
            if ((pkt.type == MSG_STATE || pkt.type == MSG_EXPLORE) && pkt.targetId == 0)
                forwardLater(pkt, pkt.nodeId);
            else if (pkt.type == MSG_EVENT_ACK && pkt.targetId == pkt.nodeId)
                forwardLater(pkt, 0);
#endif
            return;
        }
        lastSeq = pkt.seq;

        // targetId == 0 — це пакет вузла (вузли targetId не заповнюють), не ретранслюємо
        if (pkt.targetId != 0 && pkt.targetId != pkt.nodeId)  // Retransmit
        {
            retransmit(pkt);
            return;
        }

        EspNowPacketV3 enc = pkt;   // зашифрована копія — для спроби новим ключем

        decryptPayload(
            (uint8_t*)&pkt.sourceId,
            sizeof(pkt) - offsetof(EspNowPacketV3, sourceId) - sizeof(pkt.crc),
            cfg.lmk,
            pkt.nonce
        );

        // Контролер уже прийняв новий ключ провізії — розшифрувати ним і закріпити
        if (pkt.signature != 0xBEEF && pendingKey)
        {
            pkt = enc;
            decryptPayload(
                (uint8_t*)&pkt.sourceId,
                sizeof(pkt) - offsetof(EspNowPacketV3, sourceId) - sizeof(pkt.crc),
                pendingLmk,
                pkt.nonce
            );
            if (pkt.signature == 0xBEEF) pendingKeyConfirmed = true;   // EEPROM — у loop()
        }

        if (pkt.signature != 0xBEEF)
        {
#ifdef DEBUG_NOW
            Serial.println("Decryption error");
#endif
            return;
        }

        switch (pkt.type)
        {
            case MSG_CMD:
                if (pkt.cmd == CMD_RELAY_SET)
                {
                    if (pkt.value == 1) relayState = true;
                    else relayState = false;
                    action = RUN_COMMAND;

                    return;
                }

                if (pkt.cmd == CMD_INFO)
                {
                    action = SEND_INFO;
                    return;
                }
#ifdef EXPLORE
                if (pkt.cmd == CMD_EXPLORE)
                {
                    exploreCommand(pkt.value);   // відповідь — з loop() (exploreLoop)
                    return;
                }
#endif
#if defined(KEYS_DEFINED) && KEYS_SOURCE == KEYS_DS18B20
                if (pkt.cmd == CMD_KEY_FREE)
                {
                    keysFreeRequest(pkt.value);   // EEPROM — у loop() (keysLoop)
                    return;
                }
#endif
                break;

            case MSG_POLL:
                action = SEND_STATE;
                return;

            case MSG_EVENT_ACK:
                if (eventSeq != 0 && pkt.seq == eventSeq) eventAcked = true;
                return;
        }
    }
}

void sendHello()
{
    HelloPacket pkt{};
    pkt.version = 3;
    pkt.type = MSG_HELLO;

    pkt.nonce = ((uint32_t)os_random() << 16) | os_random();
    pkt.nodeId = cfg.nodeId;
    pkt.device_type = DEVICE_TYPE;

    memcpy(pkt.lmk, helloKey(), 16);   // новий ключ, поки контролер його не прийняв

    esp_now_send(broadcastMac,
                 (uint8_t*)&pkt,
                 sizeof(pkt));

    yield();
}
