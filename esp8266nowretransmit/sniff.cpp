// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// Експеримент: RSSI прийнятих пакетів ESP-NOW без promiscuous (див. sniff.h). Лише для збірки з -DSNIFF_DIAG
#include "sniff.h"

#ifdef SNIFF_DIAG
#include "esp_now_manager.h"

#define FRAME_PAYLOAD   39      // payload ESP-NOW — з цього байта кадру 802.11
#define RXCTRL_LEN      12      // RxControl перед кадром; перший байт — RSSI

struct NodeSeen
{
    uint8_t nodeId;
    uint16_t count;
    int8_t last;
    int8_t best;
};

static NodeSeen seen[16];
static uint8_t seenCount = 0;
static uint32_t layoutOk = 0, layoutBad = 0;
static int8_t ctrlRssi = 0;     // 0 — ще не було
static int8_t nodeRssi = 0;
static uint32_t printTs = 0;

// 1.0.96: сирі байти перед кадром — шукаємо, де насправді лежить RSSI (байт data[-51] дав 10…43, не RSSI)
#define DUMP_LEN 48
struct RawDump { uint8_t type, nodeId; uint8_t b[DUMP_LEN]; };
static RawDump dumps[4];
static volatile uint8_t dumpHead = 0, dumpTail = 0;

void sniffOnEspNowRx(const uint8_t* mac, const uint8_t* data, uint8_t len)
{
    if (len < 3) return;
    const uint8_t* f = data - FRAME_PAYLOAD;
    if (f[0] != 0xD0 || f[24] != 0x7F || f[25] != 0x18 || f[26] != 0xFE || f[27] != 0x34) {
        layoutBad++;
        return;
    }
    layoutOk++;

    uint8_t next = (dumpHead + 1) & 3;
    if (next != dumpTail) {
        dumps[dumpHead].type = data[1];
        dumps[dumpHead].nodeId = data[2];
        memcpy(dumps[dumpHead].b, f - DUMP_LEN, DUMP_LEN);
        dumpHead = next;
    }

    int8_t rssi = (int8_t)f[-RXCTRL_LEN];
    uint8_t type = data[1], nodeId = data[2];
    if (type == MSG_POLL) { ctrlRssi = rssi; return; }   // опитування шле лише контролер
    if (type != MSG_STATE || nodeId == 0) return;         // STATE шле сам вузол

    if (nodeId == SNIFF_NODE) nodeRssi = rssi;
    for (uint8_t i = 0; i < seenCount; i++)
        if (seen[i].nodeId == nodeId) {
            seen[i].count++;
            seen[i].last = rssi;
            if (rssi > seen[i].best) seen[i].best = rssi;
            return;
        }
    if (seenCount < sizeof(seen) / sizeof(seen[0]))
        seen[seenCount++] = { nodeId, 1, rssi, rssi };
}

void sniffLoop()
{
    while (dumpTail != dumpHead) {
        const RawDump& d = dumps[dumpTail];
        Serial.printf("RAW t%u n%u:", d.type, d.nodeId);
        for (uint8_t i = 0; i < DUMP_LEN; i++) Serial.printf(" %d", (int8_t)d.b[i]);   // b[47] — байт перед кадром
        Serial.println();
        dumpTail = (dumpTail + 1) & 3;
    }
    if (millis() - printTs < 30000) return;
    printTs = millis();
    Serial.printf("RSSI probe: layout ok %u, bad %u, controller %d dBm\n",
                  (unsigned)layoutOk, (unsigned)layoutBad, ctrlRssi);
    for (uint8_t i = 0; i < seenCount; i++)
        Serial.printf("  node %u: %u STATE, last %d, best %d dBm\n",
                      seen[i].nodeId, seen[i].count, seen[i].last, seen[i].best);
}

// розкладка не та (жоден пакет не пройшов перевірку) — від'ємна кількість відхилених
float sniffLayoutOk() { return layoutOk ? (float)layoutOk : -(float)layoutBad; }
float sniffCtrlRssi() { return ctrlRssi ? (float)ctrlRssi : NAN; }
float sniffNodeRssi() { return nodeRssi ? (float)nodeRssi : NAN; }
#endif
