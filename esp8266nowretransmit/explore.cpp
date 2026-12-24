// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
// Режим explore: хто кого чує (див. explore.h)
#include "explore.h"

#ifdef EXPLORE
#include "esp_now_manager.h"
#include "provision.h"

#define FRAME_PAYLOAD 39      // payload ESP-NOW — з цього байта кадру 802.11
#define RXCTRL_LEN    12      // RxControl перед кадром; перший байт — RSSI + 100

struct Source
{
    uint8_t mac[3];
    uint8_t n;
    int16_t sum;
    int8_t  best;
};

bool exploreActive = false;

static Source sources[EXPLORE_SOURCES];
static uint8_t sourceCount = 0;
static uint32_t exploreTs = 0;            // остання команда explore
static volatile bool joinPending = false;
static volatile bool reportPending = false;
static volatile uint16_t resendMask = 0;  // окремі пакети звіту, які контролер перепитав

void exploreRecord(const uint8_t* mac, const uint8_t* data, uint8_t len)
{
    if (!exploreActive || len < 3) return;

    const uint8_t* f = data - FRAME_PAYLOAD;
    if (f[0] != 0xD0 || f[24] != 0x7F || f[25] != 0x18 || f[26] != 0xFE || f[27] != 0x34) return;

    int rssi = (int)f[-RXCTRL_LEN] - 100;
    if (rssi > -10 || rssi < -110) return;

    for (uint8_t i = 0; i < sourceCount; i++)
    {
        Source& s = sources[i];
        if (memcmp(s.mac, mac + 3, 3) != 0) continue;
        if (s.n < 255)
        {
            s.n++;
            s.sum += rssi;
        }
        if (rssi > s.best) s.best = rssi;
        return;
    }

    if (sourceCount >= EXPLORE_SOURCES) return;
    Source& s = sources[sourceCount++];
    memcpy(s.mac, mac + 3, 3);
    s.n = 1;
    s.sum = rssi;
    s.best = rssi;
}

void exploreCommand(uint8_t value)
{
    exploreTs = millis();

    if (value == EXPLORE_OFF)
    {
        exploreActive = false;
        return;
    }

    if (!exploreActive)
    {
        exploreActive = true;
        sourceCount = 0;      // новий сеанс — з чистої таблиці
    }

    if (value & EXPLORE_ONE) resendMask |= (uint16_t)(1u << ((value & 0x7F) & 15));
    else if (value == EXPLORE_REPORT) reportPending = true;
    else joinPending = true;
}

static void sendExplore(uint8_t seq, uint8_t total, const ExploreEntry* e, uint8_t count)
{
    EspNowPacketV3 pkt{};
    pkt.type = MSG_EXPLORE;
    pkt.nodeId = cfg.nodeId;
    pkt.seq = seq;
    pkt.cmd = total;
    pkt.value = count;
    if (count) memcpy(pkt.fvalue, e, count * sizeof(ExploreEntry));
    sendPacketV3(broadcastMac, pkt);
}

// Пакет звіту p: записи p*EXPLORE_PER_PKT… таблиці
static void sendReportPacket(uint8_t p, uint8_t total)
{
    ExploreEntry e[EXPLORE_PER_PKT];
    uint8_t count = 0;
    for (uint8_t k = 0; k < EXPLORE_PER_PKT; k++)
    {
        uint8_t i = p * EXPLORE_PER_PKT + k;
        if (i >= total) break;
        const Source& s = sources[i];
        memcpy(e[count].mac, s.mac, 3);
        e[count].avg = (int8_t)(s.sum / (int)s.n);
        e[count].best = s.best;
        e[count].n = s.n;
        count++;
    }
    sendExplore(p, total, e, count);
}

// Пауза між пакетами звіту — випадкова, як між повторами подій: контролер на S3 сканує BLE вікнами,
// і пачка пакетів через рівні 20 мс щоразу частково губилась (2026-12-21)
static void reportPause()
{
    delay(25 + os_random() % 21);
}

void exploreLoop()
{
    if (exploreActive && millis() - exploreTs >= EXPLORE_TIMEOUT)
    {
        Serial.println("Explore: timeout");
        exploreActive = false;
    }

    if (joinPending)
    {
        joinPending = false;
        Serial.println("Explore: on");
        sendExplore(EXPLORE_JOINED, sourceCount, nullptr, 0);
    }

    if (reportPending)
    {
        reportPending = false;
        uint8_t total = sourceCount;
        uint8_t packets = (total + EXPLORE_PER_PKT - 1) / EXPLORE_PER_PKT;
        Serial.printf("Explore: report %u sources\n", total);
        if (packets == 0) sendExplore(0, 0, nullptr, 0);   // нікого не чули — однаково відповісти

        for (uint8_t p = 0; p < packets; p++)
        {
            sendReportPacket(p, total);
            reportPause();
        }
    }

    uint16_t again = resendMask;
    if (again)
    {
        resendMask = 0;
        uint8_t total = sourceCount;
        for (uint8_t p = 0; p < 16; p++)
        {
            if (!(again & (1u << p))) continue;
            if (p * EXPLORE_PER_PKT >= total && !(p == 0 && total == 0)) continue;
            sendReportPacket(p, total);
            reportPause();
        }
    }
}
#endif
