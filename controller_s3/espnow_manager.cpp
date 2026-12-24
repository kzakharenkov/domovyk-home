// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <ArduinoJson.h>
#include "espnow_manager.h"
#include "EspNowCrypto.h"
#include "core.h"
#include "drivers.h"
#include "data.h"
#include "labels.h"

uint8_t seqCounter = 0;
uint8_t wifi_channel;

esp_now_peer_info_t pollingPeer;
bool pollingPeerActive = false;

static PollState pollStates[32];
static uint8_t pollStatesCount = 0;

// 16 × 25 Б. Поки loop() стоїть на HTTPS до Google чи на звуку, пакети лише накопичуються
constexpr uint8_t RX_PACKET_QUEUE_SIZE = 16;

static RxPacketEntry rxQueue[RX_PACKET_QUEUE_SIZE];

static volatile uint8_t rxHead = 0;
static volatile uint8_t rxTail = 0;

// Відкинуто через повну чергу: пише callback, у debug-лог виводить loop()
static volatile uint32_t rxDropped = 0;

// LMK вузлів у RAM: підтвердження події треба відправити з callback прийому (задача
// Wi-Fi), поки вузол ще живий, а читати devices.json звідти не можна. Заповнюється
// з devices.json один раз і оновлюється на кожному розібраному пакеті.
struct NodeKeyEntry {
    uint8_t nodeId;
    uint8_t lmk[16];
};

static NodeKeyEntry nodeKeys[32];
static uint8_t nodeKeyCount = 0;
static bool nodeKeysLoaded = false;
static portMUX_TYPE nodeKeyMux = portMUX_INITIALIZER_UNLOCKED;

static void rememberNodeKey(uint8_t nodeId, const uint8_t* lmk)
{
    portENTER_CRITICAL(&nodeKeyMux);

    uint8_t i = 0;
    while (i < nodeKeyCount && nodeKeys[i].nodeId != nodeId) i++;

    if (i < 32) {
        nodeKeys[i].nodeId = nodeId;
        memcpy(nodeKeys[i].lmk, lmk, 16);
        if (i == nodeKeyCount) nodeKeyCount++;
    }

    portEXIT_CRITICAL(&nodeKeyMux);
}

static bool lookupNodeKey(uint8_t nodeId, uint8_t* lmk)
{
    bool found = false;

    portENTER_CRITICAL(&nodeKeyMux);
    for (uint8_t i = 0; i < nodeKeyCount; i++) {
        if (nodeKeys[i].nodeId == nodeId) {
            memcpy(lmk, nodeKeys[i].lmk, 16);
            found = true;
            break;
        }
    }
    portEXIT_CRITICAL(&nodeKeyMux);

    return found;
}

static void loadNodeKeys()
{
    nodeKeysLoaded = true;

    parseJsonArrayFromFile("/devices.json", "devices",
        [&](const String& objJson)
        {
            StaticJsonDocument<64> filter;
            filter["interface"] = true;
            filter["nodeid"] = true;
            filter["lmk"] = true;

            StaticJsonDocument<192> doc;
            if (deserializeJson(doc, objJson,
                                DeserializationOption::Filter(filter))) return;

            if (strcmp(doc["interface"] | "", "ESP") != 0) return;

            uint8_t nodeId = doc["nodeid"] | 0;
            uint8_t lmk[16];
            if (nodeId == 0 || !hexToBytes(doc["lmk"] | "", lmk, 16)) return;

            rememberNodeKey(nodeId, lmk);
        });

    debugLog(LOG_ESPNOW, "LMK у RAM: вузлів %u", nodeKeyCount);
}

// nonce недавніх пакетів в ефірі (прийнятих і власних). Ретранслятор повторює пакет з тим самим nonce, а з
// вузлів 1.0.22 подію й ACK пересилає кожен ретранслятор, тож копії йдуть не підряд — пам'ятаємо кілька
// останніх і відкидаємо дублікати ще в callback, щоб не читати devices.json на кожну копію.
// Пишуть callback ESP-NOW і loop() (sendENCPacket) — під spinlock
#define SEEN_NONCES 16
static uint32_t seenNonces[SEEN_NONCES];
static uint8_t seenNext = 0;
static portMUX_TYPE seenMux = portMUX_INITIALIZER_UNLOCKED;

// true — такий nonce уже був (дублікат); інакше запам'ятати його
static bool nonceSeen(uint32_t nonce)
{
    bool seen = false;
    portENTER_CRITICAL(&seenMux);
    for (uint8_t i = 0; i < SEEN_NONCES; i++)
        if (seenNonces[i] == nonce) { seen = true; break; }
    if (!seen) {
        seenNonces[seenNext] = nonce;
        seenNext = (seenNext + 1) % SEEN_NONCES;
    }
    portEXIT_CRITICAL(&seenMux);
    return seen;
}

// Подія вузла, що чекає підтвердження: відповісти одразу з callback. Викликається
// лише для пакета, який став у чергу, — інакше вузол повторить подію сам.
static void ackEventIfRequested(const uint8_t* data)
{
    EspNowPacketV3 pkt;
    memcpy(&pkt, data, sizeof(pkt));

    if (pkt.type != MSG_STATE) return;
    // вузол targetId не заповнює; копія від ретранслятора (вузли 1.0.22) — з targetId = nodeId
    if (pkt.targetId != 0 && pkt.targetId != pkt.nodeId) return;

    uint8_t lmk[16];
    if (!lookupNodeKey(pkt.nodeId, lmk)) return;

    uint16_t crc = pkt.crc;
    pkt.crc = 0;
    if (crc != crc16((uint8_t*)&pkt, sizeof(pkt))) return;

    decryptPayload(
        (uint8_t*)&pkt.sourceId,
        sizeof(EspNowPacketV3) - offsetof(EspNowPacketV3, sourceId) - sizeof(pkt.crc),
        lmk,
        pkt.nonce
    );

    if (pkt.signature != 0xBEEF || pkt.cmd != STATE_ACK_REQ) return;

    // Не buildENCPacket: той бере seqCounter, з яким працює loop(). Тут seq — події
    EspNowPacketV3 ack{};
    ack.version = 3;
    ack.type = MSG_EVENT_ACK;
    ack.nodeId = pkt.nodeId;
    ack.targetId = pkt.nodeId;
    ack.seq = pkt.seq;
    ack.nonce = generateNonce();
    ack.signature = 0xBEEF;
    encryptPayload(
        (uint8_t*)&ack.sourceId,
        sizeof(ack) - offsetof(EspNowPacketV3, sourceId) - sizeof(ack.crc),
        lmk,
        ack.nonce
    );

    ack.crc = 0;
    ack.crc = crc16((uint8_t*)&ack, sizeof(ack));

    nonceSeen(ack.nonce);   // ретранслятори перешлють ACK датчикові — свою копію не обробляти
    sendBroadcast((const uint8_t*)&ack, sizeof(ack));
}

// MAC ретрансляторів за nodeId. Заповнюється з devices.json за потреби й живе
// до перезавантаження, щоб не перечитувати файл на кожну відправку.
struct RelayMacEntry {
    uint8_t nodeId;
    uint8_t mac[6];
};

static RelayMacEntry relayMacCache[4];
static uint8_t relayMacCount = 0;

static bool findRelayMac(uint8_t nodeId, uint8_t* mac)
{
    for (uint8_t i = 0; i < relayMacCount; i++) {
        if (relayMacCache[i].nodeId == nodeId) {
            memcpy(mac, relayMacCache[i].mac, 6);
            return true;
        }
    }

    bool found = false;

    // Викликається зсередини іншого обходу devices.json, тому документ
    // мінімальний: фільтр лишає тільки два потрібні поля.
    parseJsonArrayFromFile("/devices.json", "devices",
        [&](const String& objJson)
        {
            if (found) return;

            StaticJsonDocument<48> filter;
            filter["nodeid"] = true;
            filter["addr"] = true;

            StaticJsonDocument<128> doc;
            if (deserializeJson(doc, objJson,
                                DeserializationOption::Filter(filter))) return;

            if ((uint8_t)(doc["nodeid"] | 0) != nodeId) return;
            if (!parseMac(doc["addr"] | "", mac)) return;

            found = true;
        });

    if (found && relayMacCount < 4) {
        relayMacCache[relayMacCount].nodeId = nodeId;
        memcpy(relayMacCache[relayMacCount].mac, mac, 6);
        relayMacCount++;
    }

    return found;
}

void processEspNowPackets()
{
    if (!nodeKeysLoaded) loadNodeKeys();

    static uint32_t reportedDropped = 0;
    uint32_t dropped = rxDropped;
    if (dropped != reportedDropped) {
        debugLog(LOG_ESPNOW, "Черга прийому повна: відкинуто %u (усього %u)",
                 (unsigned)(dropped - reportedDropped), (unsigned)dropped);
        reportedDropped = dropped;
    }

    while (rxTail != rxHead)
    {
        RxPacketEntry& e = rxQueue[rxTail];

   processEspNowPacket(
            (const uint8_t*)&e.pkt,
            sizeof(EspNowPacketV3)
        );

        rxTail =
            (rxTail + 1) %
            RX_PACKET_QUEUE_SIZE;
    }
}

// ===== Ключниця (2.1.0) =====

// Слоти звільнено (вузол їх більше не займає): зняти позначку keyFree і назви цих ключів.
// З циклу, після обходу devices.json — переписуємо файл під замком (CLAUDE.md §9.5)
static void keyFreeDone(uint8_t nodeId, uint8_t done, const uint32_t* keyParam)
{
    SdLock sdGuard;
    if (!sdGuard) return;

    File out = LittleFS.open("/devices_tmp.json", FILE_WRITE);
    if (!out) return;

    out.print("{\"devices\":[");
    bool first = true;

    bool readOk = parseJsonArrayFromFile("/devices.json", "devices",
        [&](const String& objJson)
        {
            StaticJsonDocument<1536> doc;
            if (deserializeJson(doc, objJson)) { sdCopyRawObject(out, objJson, first); return; }

            if ((doc["nodeid"] | 0) == nodeId && (doc["devicetype"] | -1) == DEVTYPE_KEY_HOLDER)
            {
                uint8_t f = (doc["keyFree"] | 0u) & ~done;
                if (f) doc["keyFree"] = f;
                else doc.remove("keyFree");
            }

            if (!first) out.print(",");
            first = false;
            serializeJson(doc, out);
        });

    out.print("]}");
    out.close();

    if (!sdReplaceFile("/devices_tmp.json", "/devices.json", readOk)) return;

    uint32_t keys[KEY_SLOTS];
    uint8_t n = 0;
    for (uint8_t i = 0; i < KEY_SLOTS; i++)
        if ((done & (1 << i)) && keyParam[i]) keys[n++] = keyParam[i];
    if (n) labelsRemove(keys, n);

    debugLog(LOG_ESPNOW, "Ключниця node=%u: слоти 0x%02X звільнено", nodeId, done);
}

// mask — ключі на гачках, slots — зайняті слоти (+KEY_NO_ROOM). Значення ключа — 1 (на місці) / 0;
// слот, який вузол не займає, не оновлюємо: параметр згасне сам, як у датчика, що мовчить
static void keyHolderState(uint8_t nodeId, uint32_t mask, uint32_t slots, const uint32_t* keyParam,
                           uint8_t keyFree, const uint8_t* mac, const uint8_t* lmk, uint8_t viaId)
{
    uint8_t used = slots & 0xFF;

    for (uint8_t i = 0; i < KEY_SLOTS; i++)
        if (keyParam[i] && (used & (1 << i)))
            setValue(keyParam[i], (mask >> i) & 1 ? 1.0f : 0.0f);

    if (!keyFree) return;

    // ще зайняті — вузол чекає команду кілька сотень мс після STATE; не встигли — на наступному пробудженні
    uint8_t pending = keyFree & used;
    if (pending && mac)
    {
        uint8_t m[6], k[16];
        memcpy(m, mac, 6);
        memcpy(k, lmk, 16);
        sendENCPacket(m, k, MSG_CMD, CMD_KEY_FREE, pending, viaId, nodeId);
        debugLog(LOG_ESPNOW, "Ключниця node=%u: звільнити слоти 0x%02X", nodeId, pending);
    }

    uint8_t done = keyFree & ~used;
    if (done) keyFreeDone(nodeId, done, keyParam);
}

void processEspNowPacket(const uint8_t* data, int len)
{
    if (len != sizeof(EspNowPacketV3)) return;

    EspNowPacketV3 pkt;
    memcpy(&pkt, data, sizeof(pkt));

    // =====================================================
    // CRC check
    // =====================================================
    uint16_t crc = pkt.crc;
    pkt.crc = 0;

    if (crc != crc16((uint8_t*)&pkt, sizeof(pkt))) 
    {
      debugLog(LOG_ESPNOW,"CRC error node=%u", pkt.nodeId);
      return;
    }

    // =====================================================
    // find LMK by nodeId (from devices.json)
    // =====================================================
    uint8_t lmk[16];
    bool found = false;
    uint32_t key0 =0;
    uint32_t key1 =0;
    uint32_t key2 =0;
    uint32_t keyecontrol=0;
    uint8_t nodeMac[6];         // для статистики зв'язку (linkstat)
    bool haveMac = false;
    bool isRelay = false;       // вузол-реле: його стан (pkt.value) звіряємо із заданим
    bool isKeys = false;        // ключниця: val0 — біти гачків, розкладаємо на key1…key8
    uint32_t keyParam[KEY_SLOTS] = { 0 };
    uint8_t keyFree = 0;        // слоти, які вузол має забути (позначка зі сторінки пристроїв)
    uint8_t viaId = 0;
    parseJsonArrayFromFile("/devices.json", "devices",
        [&](const String& objJson)
        {
            if (found) return;

            // 1536: запис вузла з fw, батареєю тощо в 1024 на межі (див. tryUpdateLmk у provision.cpp)
            StaticJsonDocument<1536> doc;
            if (deserializeJson(doc, objJson))return;
     
            if ((uint8_t)doc["nodeid"] != pkt.nodeId)  return;
            if (!hexToBytes(doc["lmk"] | "", lmk, 16)) return;
            JsonObject params = doc["params"];
            if (params) {
          key0 = params["val0"].as<uint32_t>() | 0;
          key1 = params["val1"].as<uint32_t>() | 0;
          key2 = params["val2"].as<uint32_t>() | 0;
          
            }
            keyecontrol = doc["controls"]["pswitch"].as<uint32_t>() | 0;
            haveMac = parseMac(doc["addr"] | "", nodeMac);
            // реле: тип 3 «ESP Relay» або (старі записи з типом 0) прошивка реле «thermostat»
            isRelay = (doc["devicetype"] | -1) == 3 ||
                      strcmp(doc["fw"]["variant"] | "", "thermostat") == 0;
            isKeys = (doc["devicetype"] | -1) == DEVTYPE_KEY_HOLDER;
            if (isKeys && params)
                for (uint8_t i = 0; i < KEY_SLOTS; i++) {
                    char nm[6];
                    snprintf(nm, sizeof(nm), "key%u", i + 1);
                    keyParam[i] = params[nm] | 0u;
                }
            keyFree = doc["keyFree"] | 0u;
            viaId = doc["viaId"] | 0;
            found = true;
        });

    if (!found) return;

    rememberNodeKey(pkt.nodeId, lmk);   // новий вузол або змінений ключ — для ACK з callback

    // =====================================================
    // decrypt
    // =====================================================
    decryptPayload(
        (uint8_t*)&pkt.sourceId,
        sizeof(EspNowPacketV3) - offsetof(EspNowPacketV3, sourceId) - sizeof(pkt.crc),
        lmk,
        pkt.nonce
    );

    // =====================================================
    // signature check
    // =====================================================
    if (pkt.signature != 0xBEEF)  
    {
      debugLog(LOG_ESPNOW,"Encryption error node=%u", pkt.nodeId);
      return;
    }

    // =====================================================
    // route message
    // =====================================================
    if (pkt.type == MSG_STATE)
    {
        // st — pkt.value: реле термостата, у вуличного датчика — біти стану датчиків
        debugLog(LOG_ESPNOW,"STATE node=%u value=%f v1=%.2f v2=%.2f st=%u",
                 pkt.nodeId, pkt.fvalue[0], pkt.fvalue[1], pkt.fvalue[2], pkt.value);

        // NAN — «немає значення» (датчик подій без сенсора на J3): не записуємо, параметр лишається порожнім
        if(key0!=0 && !isnan(pkt.fvalue[0])) setValue(key0,pkt.fvalue[0]);
        if(key1!=0 && !isnan(pkt.fvalue[1])) setValue(key1,pkt.fvalue[1]);
        if(key2!=0 && !isnan(pkt.fvalue[2])) setValue(key2,pkt.fvalue[2]);

        if (isKeys && !isnan(pkt.fvalue[0]) && !isnan(pkt.fvalue[2]))
            keyHolderState(pkt.nodeId, (uint32_t)pkt.fvalue[0], (uint32_t)pkt.fvalue[2],
                           keyParam, keyFree, haveMac ? nodeMac : nullptr, lmk, viaId);

        controlNodeAlive(keyecontrol);   // непідтверджена команда реле — дослати одразу

        // Звірка стану реле. Після перезапуску живлення реле стартує вимкненим, а підтверджену раніше
        // команду контролер вважав виконаною й більше не слав — застосунок показував «увімкнено», реле
        // було вимкнене (2026-12-08). Стан не той, що задано, а команду вже підтверджено — повторити.
        // pkt.value у реле — стан по дроту: 0 = ВКЛ, 1 = ВИКЛ (інверсія, BUG-9; див. HandleControlsCache)
        if (isRelay && keyecontrol != 0) {
            ControlEntry ce;
            if (loadControl(keyecontrol, ce) && ce.failCount == 0) {
                uint8_t want = ce.value ? 0 : 1;
                if (pkt.value != want) {
                    debugLog(LOG_CTRL, "Реле node=%u: стан %s, а задано %s — повторюю команду",
                             pkt.nodeId, pkt.value ? "ВИКЛ" : "ВКЛ", ce.value ? "ВКЛ" : "ВИКЛ");
                    controlResend(keyecontrol);
                }
            }
        }

        if (haveMac) linkAnswered(nodeMac);
        
    }
    else if (pkt.type == MSG_ACK)
    {
        debugLog(LOG_ESPNOW, "ACK node=%u seq=%u", pkt.nodeId, pkt.seq);

        if (keyecontrol != 0) acknowledgeControl(keyecontrol);

        if (haveMac) linkAlive(nodeMac);
    }
    else if (pkt.type == MSG_EXPLORE)
    {
        debugLog(LOG_ESPNOW, "EXPLORE node=%u seq=%u total=%u", pkt.nodeId, pkt.seq, pkt.cmd);
        exploreOnPacket(pkt);
    }
    else if (pkt.type == MSG_INFO)
    {
        debugLog(LOG_ESPNOW, "INFO node=%u variant=%u ver=%.0f res=%u",
                 pkt.nodeId, pkt.value, pkt.fvalue[0], pkt.cmd);

        nodeOtaOnInfo(pkt);
    }
}

bool enqueueRxPacket(const uint8_t* data)
{
    uint8_t next =
        (rxHead + 1) %
        RX_PACKET_QUEUE_SIZE;

    if (next == rxTail) {
        rxDropped++;
        return false;
    }

    memcpy(
        &rxQueue[rxHead].pkt,
        data,
        sizeof(EspNowPacketV3)
    );

    rxHead = next;

    return true;
}

PollState* getPollState(uint8_t nodeId)
{
    for (uint8_t i = 0; i < pollStatesCount; i++) {
        if (pollStates[i].nodeId == nodeId)
            return &pollStates[i];
    }

    if (pollStatesCount >= 32)
        return nullptr;

    pollStates[pollStatesCount].nodeId = nodeId;
    pollStates[pollStatesCount].lastPoll = 0;

    pollStatesCount++;

    return &pollStates[pollStatesCount - 1];
}

void handlePolling()
{
    static uint32_t lastSendTime = 0;

    const uint32_t SEND_TIMEOUT = 300;

    uint32_t now = millis();

    if ((uint32_t)(now - lastSendTime) < SEND_TIMEOUT)
        return;

    bool pollSent = false;

    parseJsonArrayFromFile("/devices.json", "devices",
    [&](const String& objJson)
    {
        if (pollSent)
            return;

        StaticJsonDocument<1024> doc;

        if (deserializeJson(doc, objJson))
            return;

        if (strcmp(doc["interface"] | "", "ESP") != 0)
            return;

        uint32_t pollInterval = doc["pollInterval"] | 0;

        if (pollInterval == 0)
            return;

        uint8_t nodeId = doc["nodeid"] | 0;

        if (nodeId == 0)
            return;

        PollState* st = getPollState(nodeId);

        if (!st)
            return;

        if ((uint32_t)(now - st->lastPoll) < pollInterval)
            return;

        uint8_t viaId = doc["viaId"] | 0;

        uint8_t mac[6];
        uint8_t lmk[16];

                if (!parseMac(doc["addr"] | "", mac)) {

                    debugLog(
                        LOG_ESPNOW,
                        "Invalid MAC node=%d",
                        nodeId
                    );

                    return;
                }

                if (!hexToBytes(doc["lmk"] | "", lmk, 16)) {

                    debugLog(
                        LOG_ESPNOW,
                        "Invalid LMK node=%d",
                        nodeId
                    );

                    return;
                }

        sendENCPacket(mac, lmk, MSG_POLL, 0, 0, viaId, nodeId);
        linkPollSent(mac);

        st->lastPoll = now;
        lastSendTime = now;

        pollSent = true;

        debugLog(LOG_ESPNOW, "poll nodeId=%d", nodeId);
    });
}
// Готує зашифрований пакет напряму вузлу (без ретранслятора), не відправляючи
void buildENCPacket(EspNowPacketV3& pkt, const uint8_t* lmk, uint8_t pkt_type,
                    uint8_t cmd, uint8_t value, uint8_t nodeId)
{
    pkt = EspNowPacketV3{};
    pkt.version = 3;
    pkt.type = pkt_type;
    pkt.nodeId = nodeId;
    pkt.targetId = nodeId;
    pkt.cmd = cmd;
    pkt.value = value;
    pkt.nonce = generateNonce();
    pkt.seq = ++seqCounter;
    pkt.signature = 0xBEEF;
    encryptPayload(
        (uint8_t*)&pkt.sourceId,
        sizeof(pkt) - offsetof(EspNowPacketV3, sourceId) - sizeof(pkt.crc),
        lmk,
        pkt.nonce
    );

    pkt.crc = 0;
    pkt.crc = crc16((uint8_t*)&pkt, sizeof(pkt));
}

static const uint8_t broadcastMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// Broadcast-peer додано в espnowInit() раз і назавжди: відправка не чіпає
// pollingPeer, тож безпечна і з callback прийому (задача Wi-Fi)
void sendBroadcast(const uint8_t* data, size_t len)
{
    esp_now_send(broadcastMac, data, len);
}

void sendENCPacket(uint8_t* mac,uint8_t* lmk, uint8_t pkt_type,uint8_t cmd, uint8_t value, uint8_t viaId,uint8_t targetId)
{
            EspNowPacketV3 pkt{};
  
            // Через ретранслятор: пакет фізично йде на MAC ретранслятора з його
            // nodeId, а payload лишається під ключем кінцевого вузла — ретранслятор
            // його не розшифровує, лише пересилає за targetId.
            uint8_t relayMac[6];

            if (viaId != 0 && viaId != targetId) {
                if (!findRelayMac(viaId, relayMac)) {
                    debugLog(LOG_ESPNOW,
                             "Relay node=%u not found (target=%u)",
                             viaId, targetId);
                    return;
                }
                mac = relayMac;
                pkt.nodeId = viaId;
                pkt.targetId = targetId;
            }
            else {
                pkt.nodeId = targetId;
                pkt.targetId = targetId;
            }
    pkt.version = 3;
    pkt.type=pkt_type;
    pkt.cmd=cmd;
    pkt.value=value;
    pkt.nonce = generateNonce();
    pkt.seq = ++seqCounter;
    pkt.signature = 0xBEEF;
    encryptPayload(
        (uint8_t*)&pkt.sourceId,
        sizeof(pkt) - offsetof(EspNowPacketV3, sourceId) - sizeof(pkt.crc),
        lmk,
        pkt.nonce
    );

    pkt.crc = 0;
    pkt.crc = crc16((uint8_t*)&pkt, sizeof(pkt));
    nonceSeen(pkt.nonce);   // власний пакет, повторений ретранслятором, не обробляти
    setPollingPeer(mac);
    esp_now_send(mac, (uint8_t*)&pkt, sizeof(pkt));
}

//New implementation
bool setPollingPeer(const uint8_t* mac)
{
    if (pollingPeerActive)
    {
        esp_now_del_peer(pollingPeer.peer_addr);
    }

    memset(&pollingPeer, 0, sizeof(pollingPeer));

    memcpy(pollingPeer.peer_addr, mac, 6);
    pollingPeer.channel = 0;
    pollingPeer.encrypt = false;
    int res = esp_now_add_peer(&pollingPeer);
    if (res != ESP_OK)
    {
      debugLog(LOG_ESPNOW,
         "Peer not added: %s (%d)",
         esp_err_to_name(res),
         res);
      return false;
    }

    pollingPeerActive = true;
    return true;
}

void bytesToHex(const uint8_t* in, size_t len, char* out)
{
    for (size_t i = 0; i < len; i++) {
        sprintf(out + i * 2, "%02X", in[i]);
    }
    out[len * 2] = '\0';
}
uint8_t hexCharToByte(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return 0xFF;
}

bool hexToBytes(const char* hex, uint8_t* out, size_t len)
{
    if (!hex) return false;

    for (size_t i = 0; i < len; i++) {
        uint8_t hi = hexCharToByte(hex[i * 2]);
        uint8_t lo = hexCharToByte(hex[i * 2 + 1]);

        if (hi == 0xFF || lo == 0xFF) return false;

        out[i] = (hi << 4) | lo;
    }

    return true;
}

void onEspNowRecv(const esp_now_recv_info_t *info,
                  const uint8_t *data,
                  int len)
{
    const uint8_t *mac = info->src_addr;

    uint8_t version = data[0];

    if (version == 3 && len == sizeof(HelloPacket)) {
        if (!isProvisioningActive()) return;

        HelloPacket hpkt;
        memcpy(&hpkt, data, len);

        int rssi = info->rx_ctrl->rssi;
        debugLog(LOG_ESPNOW, "Hello %d", (int)rssi);

        enqueueEspCandidate(mac, hpkt.lmk, hpkt.nodeId, hpkt.device_type, hpkt.version, rssi);
    }
    else if (version == 3 && len == sizeof(EspNowPacketV3)) {
        uint32_t nonce;
        memcpy(&nonce, data + offsetof(EspNowPacketV3, nonce), sizeof(nonce));

        exploreRx(mac, info->rx_ctrl->rssi, data);   // і копії: кожна — від іншого ретранслятора

        if (nonceSeen(nonce)) return;

        // рівень сигналу того, кого чули в ефірі: для вузла за ретранслятором — ретранслятора
        linkRssi(mac, info->rx_ctrl->rssi);

        // вузол щойно був в ефірі — віддати команду, що на нього чекає (catsensor слухає ~100 мс)
        nodeOtaOnRx(data[offsetof(EspNowPacketV3, nodeId)]);

        if (enqueueRxPacket(data)) ackEventIfRequested(data);
    }
}

void espnowInit()
{
    esp_now_init();
    esp_now_register_recv_cb(onEspNowRecv);

    esp_now_peer_info_t bcast = {};
    memcpy(bcast.peer_addr, broadcastMac, 6);
    bcast.channel = 0;
    bcast.encrypt = false;
    esp_now_add_peer(&bcast);
}

bool parseMac(const char* str, uint8_t* mac)
{
    return sscanf(str, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
        &mac[0], &mac[1], &mac[2],
        &mac[3], &mac[4], &mac[5]) == 6;
}

// Ротація ключа відомого вузла (провізія повторно): кеш RAM — одразу, бо пакети вузла далі йдуть новим
// ключем; опитування новим ключем — підтвердження для вузла (pendingKeyConfirmed), поки кнопку тримають.
// Напряму, без ретранслятора: HELLO контролер щойно почув сам. Лише з loop task (seqCounter, pollingPeer)
void espnowConfirmRekey(uint8_t nodeId, const uint8_t* mac, const uint8_t* lmk)
{
    rememberNodeKey(nodeId, lmk);
    uint8_t m[6], k[16];
    memcpy(m, mac, 6);
    memcpy(k, lmk, 16);
    sendENCPacket(m, k, MSG_POLL, 0, 0, 0, nodeId);
    debugLog(LOG_ESPNOW, "rekey: вузол %u — ключ оновлено, підтвердження надіслано", nodeId);
}
