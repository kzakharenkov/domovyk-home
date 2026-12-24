// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// Explore: хто кого чує (див. explore.h)
#include <Arduino.h>
#include <ArduinoJson.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <esp_wifi.h>
#include "core.h"
#include "drivers.h"
#include "explore.h"

extern AsyncWebServer server;

#define EXP_NODES        32
#define EXP_RELAYS       16
#define EXP_ENTRIES      24     // записів у звіті реле (EXPLORE_SOURCES у вузлі)
#define EXP_CTL_SOURCES  40
#define EXP_STEP_MS      100    // пауза між командами реле
#define EXP_PING_MS      200    // пауза між опитуваннями одного реле
#define EXP_PINGS        5
#define EXP_JOIN_WAIT    2000   // після останньої команди «увійти»
#define EXP_KEEPALIVE    60000  // реле виходить саме за 2 хв без команди
#define EXP_REPORT_WAIT  1500   // на весь звіт
#define EXP_RESEND_WAIT  800    // на один перепитаний пакет
#define EXP_REPORT_TRIES 8      // скільки разів перепитувати, далі — що встигли зібрати
#define EXP_IDLE_ABORT   300000 // сторінку закрили посеред майстра — за 5 хв без запитів стану перервати
#define EXP_MIN_FW       10023  // з цієї версії вузол уміє explore

enum ExpPhase : uint8_t { EXP_IDLE, EXP_JOIN, EXP_PING, EXP_LISTEN, EXP_COLLECT, EXP_STOP, EXP_DONE };
static const char* const phaseNames[] = { "idle", "join", "ping", "listen", "collect", "stop", "done" };

struct __attribute__((packed)) ExpEntry   // як ExploreEntry у вузлі
{
    uint8_t mac[3];
    int8_t  avg;
    int8_t  best;
    uint8_t n;
};

struct ExpNode
{
    uint8_t nodeId;
    uint8_t mac[6];
    uint8_t lmk[16];
    uint8_t viaId;
    bool    relay;
    uint16_t ver;          // major*10000 + minor*100 + patch, 0 — невідомо
    char    name[48];
    // сплячий датчик: чи почули в цьому сеансі, напряму (rssi) і чиї копії прийшли (біти реле)
    volatile bool heard;
    volatile int8_t rssi;  // 0 — напряму не чули
    volatile uint16_t viaMask;
};

struct ExpRelay
{
    uint8_t node;          // індекс у nodes
    bool    joined;
    uint8_t total;         // записів у звіті
    uint16_t gotMask;      // які пакети звіту прийшли
    bool    reported;
    bool    partial;       // частина пакетів так і не дійшла
    ExpEntry e[EXP_ENTRIES];
};

struct CtlSource
{
    uint8_t mac[6];
    uint8_t n;
    int16_t sum;
    int8_t  best;
};

static ExpNode nodes[EXP_NODES];
static uint8_t nodeCount = 0;
static ExpRelay relays[EXP_RELAYS];
static uint8_t relayCount = 0;
static CtlSource ctl[EXP_CTL_SOURCES];
static uint8_t ctlCount = 0;
static portMUX_TYPE expMux = portMUX_INITIALIZER_UNLOCKED;

static volatile ExpPhase phase = EXP_IDLE;
static volatile uint8_t request = 0;    // з обробника API: 1 — почати, 2 — зібрати звіти, 3 — перервати
static uint8_t stepRelay = 0, stepCount = 0, stepRound = 0;
static uint32_t stepTs = 0, keepaliveTs = 0;
static volatile uint32_t stateReadTs = 0;
static ExpPhase afterStop = EXP_IDLE;   // після виходу реле з режиму: DONE — звіти зібрано, IDLE — перервано

static uint16_t parseVer(const char* v)
{
    int a = 0, b = 0, c = 0;
    if (sscanf(v ? v : "", "%d.%d.%d", &a, &b, &c) != 3) return 0;
    return (uint16_t)(a * 10000 + b * 100 + c);
}

static int findNodeById(uint8_t id)
{
    for (uint8_t i = 0; i < nodeCount; i++) if (nodes[i].nodeId == id) return i;
    return -1;
}

static int findRelayByMac(const uint8_t* mac)
{
    for (uint8_t r = 0; r < relayCount; r++) if (memcmp(nodes[relays[r].node].mac, mac, 6) == 0) return r;
    return -1;
}

// Вузли ESP-NOW з devices.json. Реле — ті, що не сплять: тип 3 «ESP Relay», прошивка реле або «сонце»
static void loadNodes()
{
    nodeCount = 0;
    relayCount = 0;
    parseJsonArrayFromFile("/devices.json", "devices", [&](const String& objJson)
    {
        if (nodeCount >= EXP_NODES) return;

        StaticJsonDocument<256> filter;
        filter["interface"] = true; filter["nodeid"] = true; filter["addr"] = true; filter["lmk"] = true;
        filter["viaId"] = true; filter["name"] = true; filter["devicetype"] = true;
        filter["fw"]["variant"] = true; filter["fw"]["ver"] = true;
        StaticJsonDocument<768> doc;
        if (deserializeJson(doc, objJson, DeserializationOption::Filter(filter))) return;
        if (strcmp(doc["interface"] | "", "ESP") != 0) return;

        ExpNode& n = nodes[nodeCount];
        memset(&n, 0, sizeof(n));
        n.nodeId = doc["nodeid"] | 0;
        if (!n.nodeId || !parseMac(doc["addr"] | "", n.mac) || !hexToBytes(doc["lmk"] | "", n.lmk, 16)) return;
        n.viaId = doc["viaId"] | 0;
        strlcpy(n.name, doc["name"] | "", sizeof(n.name));
        n.ver = parseVer(doc["fw"]["ver"]);
        const char* variant = doc["fw"]["variant"] | "";
        n.relay = (doc["devicetype"] | -1) == 3 || strcmp(variant, "thermostat") == 0 || strcmp(variant, "solar") == 0;

        if (n.relay && relayCount < EXP_RELAYS) {
            memset(&relays[relayCount], 0, sizeof(ExpRelay));
            relays[relayCount++].node = nodeCount;
        }
        nodeCount++;
    });
}

static void sendExploreCmd(uint8_t r, uint8_t value)
{
    ExpNode& n = nodes[relays[r].node];
    sendENCPacket(n.mac, n.lmk, MSG_CMD, CMD_EXPLORE, value, n.viaId, n.nodeId);
}

static void startPhase(ExpPhase p)
{
    phase = p;
    stepRelay = 0;
    stepCount = 0;
    stepRound = 0;
    stepTs = millis();
    debugLog(LOG_ESPNOW, "Explore: %s", phaseNames[p]);
}

void exploreRx(const uint8_t* mac, int rssi, const uint8_t* data)
{
    ExpPhase p = phase;
    if (p == EXP_IDLE || p == EXP_DONE || rssi >= 0 || rssi < -127) return;

    portENTER_CRITICAL(&expMux);
    int i = 0;
    for (; i < ctlCount; i++) if (memcmp(ctl[i].mac, mac, 6) == 0) break;
    if (i < ctlCount || ctlCount < EXP_CTL_SOURCES) {
        CtlSource& s = ctl[i];
        if (i == ctlCount) { memcpy(s.mac, mac, 6); s.n = 0; s.sum = 0; s.best = -127; ctlCount++; }
        if (s.n < 255) { s.n++; s.sum += rssi; }
        if (rssi > s.best) s.best = rssi;
    }

    // сплячий датчик прокинувся: STATE від нього самого (targetId 0) або копія від реле (targetId = nodeId)
    uint8_t type = data[1], nodeId = data[2], targetId = data[7];
    if (type == 4 /* MSG_STATE */ && (targetId == 0 || targetId == nodeId)) {
        int k = findNodeById(nodeId);
        if (k >= 0 && !nodes[k].relay) {
            ExpNode& n = nodes[k];
            n.heard = true;
            if (memcmp(n.mac, mac, 6) == 0) n.rssi = (int8_t)rssi;
            else {
                int r = findRelayByMac(mac);
                if (r >= 0) n.viaMask |= (uint16_t)(1u << r);
            }
        }
    }
    portEXIT_CRITICAL(&expMux);
}

void exploreOnPacket(const EspNowPacketV3& pkt)
{
    int k = findNodeById(pkt.nodeId);
    if (k < 0) return;
    for (uint8_t r = 0; r < relayCount; r++) {
        if (relays[r].node != k) continue;
        ExpRelay& rel = relays[r];
        rel.joined = true;
        if (pkt.seq == EXPLORE_JOINED) return;

        rel.total = pkt.cmd > EXP_ENTRIES ? EXP_ENTRIES : pkt.cmd;
        uint8_t count = pkt.value > 2 ? 2 : pkt.value;
        for (uint8_t j = 0; j < count; j++) {
            uint8_t idx = pkt.seq * 2 + j;
            if (idx < EXP_ENTRIES) memcpy(&rel.e[idx], (const uint8_t*)pkt.fvalue + j * sizeof(ExpEntry), sizeof(ExpEntry));
        }
        if (pkt.seq < 16) rel.gotMask |= (uint16_t)(1u << pkt.seq);
        uint8_t packets = (rel.total + 1) / 2;
        uint16_t want = packets ? (uint16_t)((1u << packets) - 1) : 1;
        if ((rel.gotMask & want) == want) rel.reported = true;
        return;
    }
}

void exploreLoop()
{
    uint8_t req = request;
    if (req) {
        request = 0;
        if (req == 1 && (phase == EXP_IDLE || phase == EXP_DONE)) {
            portENTER_CRITICAL(&expMux);
            ctlCount = 0;
            portEXIT_CRITICAL(&expMux);
            loadNodes();
            startPhase(EXP_JOIN);
        }
        else if (req == 2 && phase == EXP_LISTEN) startPhase(EXP_COLLECT);
        else if (req == 3 && phase != EXP_IDLE && phase != EXP_DONE) { afterStop = EXP_IDLE; startPhase(EXP_STOP); }
        else if (req == 3 && phase == EXP_DONE) phase = EXP_IDLE;
        stateReadTs = millis();
    }

    ExpPhase p = phase;
    if (p == EXP_IDLE || p == EXP_DONE) return;
    uint32_t now = millis();

    if (p != EXP_STOP && now - stateReadTs > EXP_IDLE_ABORT) {
        debugLog(LOG_ESPNOW, "Explore: сторінка не питає стан — перериваю");
        afterStop = EXP_IDLE;
        startPhase(EXP_STOP);
        return;
    }

    switch (p) {
    case EXP_JOIN:   // «увійти» кожному реле, два кола
        if (now - stepTs < EXP_STEP_MS) return;
        if (stepRound < 2 && stepRelay < relayCount) {
            sendExploreCmd(stepRelay++, EXPLORE_ON);
            stepTs = now;
            if (stepRelay >= relayCount) { stepRelay = 0; stepRound++; }
            return;
        }
        if (now - stepTs >= EXP_JOIN_WAIT) startPhase(EXP_PING);
        return;

    case EXP_PING:   // контролер опитує кожне реле — його відповідь чують усі слухачі
        if (now - stepTs < EXP_PING_MS) return;
        if (stepRelay >= relayCount) { startPhase(EXP_LISTEN); keepaliveTs = now; return; }
        {
            ExpNode& n = nodes[relays[stepRelay].node];
            sendENCPacket(n.mac, n.lmk, MSG_POLL, 0, 0, n.viaId, n.nodeId);
            stepTs = now;
            if (++stepCount >= EXP_PINGS) { stepCount = 0; stepRelay++; }
        }
        return;

    case EXP_LISTEN: // майстер будить сплячі датчики; реле не дати вийти з режиму
        if (now - keepaliveTs < EXP_KEEPALIVE) return;
        if (now - stepTs < EXP_STEP_MS) return;
        if (stepRelay < relayCount) {
            if (relays[stepRelay].joined) sendExploreCmd(stepRelay, EXPLORE_ON);
            stepRelay++;
            stepTs = now;
            return;
        }
        stepRelay = 0;
        keepaliveTs = now;
        return;

    case EXP_COLLECT: // звіти — по одному реле. Частина пакетів губиться (BLE-вікна S3) — перепитати
        if (stepRelay >= relayCount) { afterStop = EXP_DONE; startPhase(EXP_STOP); return; }
        {
            ExpRelay& rel = relays[stepRelay];
            if (!rel.joined || rel.reported) { stepRelay++; stepRound = 0; return; }
            if (stepRound == 0) {
                rel.gotMask = 0;
                sendExploreCmd(stepRelay, EXPLORE_REPORT);
                stepTs = now;
                stepRound = 1;
                return;
            }
            if (now - stepTs < (stepRound == 1 ? EXP_REPORT_WAIT : EXP_RESEND_WAIT)) return;
            if (stepRound > EXP_REPORT_TRIES) {
                // що встигли — те й беремо; зовсім нічого — реле без звіту
                if (rel.gotMask) { rel.reported = true; rel.partial = true; }
                stepRelay++;
                stepRound = 0;
                return;
            }
            uint8_t value = EXPLORE_REPORT;   // жодного пакета — весь звіт ще раз
            if (rel.gotMask) {
                uint8_t packets = (rel.total + 1) / 2;
                for (uint8_t p = 0; p < packets && p < 16; p++)
                    if (!(rel.gotMask & (1u << p))) { value = EXPLORE_ONE | p; break; }
            }
            sendExploreCmd(stepRelay, value);
            stepTs = now;
            stepRound++;
        }
        return;

    case EXP_STOP:   // вийти з режиму всім реле
        if (now - stepTs < EXP_STEP_MS) return;
        if (stepRelay < relayCount) { sendExploreCmd(stepRelay++, EXPLORE_OFF); stepTs = now; return; }
        startPhase(afterStop);
        return;

    default:
        return;
    }
}

// ===== API =====

static int macToNodeId(const uint8_t* mac3, const uint8_t* selfSta, const uint8_t* selfAp)
{
    if (memcmp(mac3, selfSta + 3, 3) == 0 || memcmp(mac3, selfAp + 3, 3) == 0) return 0;   // контролер
    for (uint8_t i = 0; i < nodeCount; i++) if (memcmp(nodes[i].mac + 3, mac3, 3) == 0) return nodes[i].nodeId;
    return -1;
}

static void printJsonString(Print& out, const char* s)
{
    out.print('"');
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') { out.print('\\'); out.print(*s); }
        else if ((uint8_t)*s < 0x20) out.print(' ');
        else out.print(*s);
    }
    out.print('"');
}

static void printState(Print& out)
{
    uint8_t sta[6], ap[6];
    esp_wifi_get_mac(WIFI_IF_STA, sta);
    esp_wifi_get_mac(WIFI_IF_AP, ap);

    out.printf("{\"phase\":\"%s\",\"ping\":%u,\"relays\":[", phaseNames[phase],
               phase == EXP_PING && relayCount ? (unsigned)(stepRelay * 100 / relayCount) : (phase > EXP_PING ? 100u : 0u));
    for (uint8_t r = 0; r < relayCount; r++) {
        const ExpNode& n = nodes[relays[r].node];
        out.printf("%s{\"id\":%u,\"name\":", r ? "," : "", n.nodeId);
        printJsonString(out, n.name);
        out.printf(",\"via\":%u,\"ver\":%u,\"old\":%s,\"joined\":%s,\"reported\":%s,\"partial\":%s,"
                   "\"total\":%u,\"got\":%u,\"pinged\":%s,\"hear\":[",
                   n.viaId, n.ver, n.ver && n.ver < EXP_MIN_FW ? "true" : "false",
                   relays[r].joined ? "true" : "false", relays[r].reported ? "true" : "false",
                   relays[r].partial ? "true" : "false", relays[r].total, relays[r].gotMask,
                   phase > EXP_PING || (phase == EXP_PING && r < stepRelay) ? "true" : "false");
        bool first = true;
        if (relays[r].reported)
            for (uint8_t j = 0; j < relays[r].total; j++) {
                const ExpEntry& e = relays[r].e[j];
                int id = macToNodeId(e.mac, sta, ap);
                if (id < 0) continue;
                out.printf("%s{\"id\":%d,\"avg\":%d,\"best\":%d,\"n\":%u}", first ? "" : ",", id, e.avg, e.best, e.n);
                first = false;
            }
        out.print("]}");
    }
    out.print("],\"sensors\":[");
    bool first = true;
    for (uint8_t i = 0; i < nodeCount; i++) {
        const ExpNode& n = nodes[i];
        if (n.relay) continue;
        out.printf("%s{\"id\":%u,\"name\":", first ? "" : ",", n.nodeId);
        printJsonString(out, n.name);
        out.printf(",\"via\":%u,\"heard\":%s,\"rssi\":", n.viaId, n.heard ? "true" : "false");
        if (n.rssi) out.print((int)n.rssi); else out.print("null");
        out.print(",\"copies\":[");
        bool f2 = true;
        for (uint8_t r = 0; r < relayCount; r++)
            if (n.viaMask & (1u << r)) { out.printf("%s%u", f2 ? "" : ",", nodes[relays[r].node].nodeId); f2 = false; }
        out.print("]}");
        first = false;
    }
    // кого чує сам контролер (id 0 не буває: власні пакети він не приймає)
    out.print("],\"ctl\":[");
    first = true;
    CtlSource copy[EXP_CTL_SOURCES];
    portENTER_CRITICAL(&expMux);
    uint8_t cnt = ctlCount;
    memcpy(copy, ctl, sizeof(CtlSource) * cnt);
    portEXIT_CRITICAL(&expMux);
    for (uint8_t i = 0; i < cnt; i++) {
        int id = macToNodeId(copy[i].mac + 3, sta, ap);
        if (id <= 0 || !copy[i].n) continue;
        out.printf("%s{\"id\":%d,\"avg\":%d,\"best\":%d,\"n\":%u}", first ? "" : ",", id,
                   copy[i].sum / (int)copy[i].n, copy[i].best, copy[i].n);
        first = false;
    }
    out.print("]}");
}

static void exploreRequest(AsyncWebServerRequest* req, uint8_t what)
{
    request = what;
    stateReadTs = millis();
    req->send(200, "application/json", "{\"status\":\"ok\"}");
}

void setupExploreApi()
{
    // Стан explore і зібрана таблиця «хто кого чує» (сторінка майстра питає раз на секунду)
    server.on("/api/explore/state", HTTP_GET, [](AsyncWebServerRequest* req) {
        stateReadTs = millis();
        AsyncResponseStream* res = req->beginResponseStream("application/json");
        printState(*res);
        req->send(res);
    });
    server.on("/api/explore/start", HTTP_POST, [](AsyncWebServerRequest* req) { exploreRequest(req, 1); });
    server.on("/api/explore/finish", HTTP_POST, [](AsyncWebServerRequest* req) { exploreRequest(req, 2); });
    server.on("/api/explore/abort", HTTP_POST, [](AsyncWebServerRequest* req) { exploreRequest(req, 3); });
}
