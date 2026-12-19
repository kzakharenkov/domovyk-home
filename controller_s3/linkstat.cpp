// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "linkstat.h"

// Оновлення приходять із різних задач: колбек ESP-NOW (задача Wi-Fi), сканер і клієнт
// NimBLE, loop; читання — з async_tcp. Кожна операція коротка — спін-лок.
static portMUX_TYPE linkMux = portMUX_INITIALIZER_UNLOCKED;

struct LinkStat
{
    uint8_t  mac[6];
    int8_t   rssi[LINK_RSSI_N];
    uint8_t  rssiCount;
    uint8_t  rssiPos;
    uint32_t lastRssiMs;
    uint32_t lastAnswerMs;
    uint16_t hist;       // 1 — опитування з відповіддю, 0 — без (молодший біт — останнє)
    uint8_t  histLen;
    bool     pending;    // останнє опитування ще без відповіді
};

static LinkStat links[LINK_MAX];
static uint8_t  linkCount = 0;

// Викликати під linkMux
static LinkStat* findLink(const uint8_t* mac, bool create)
{
    for (uint8_t i = 0; i < linkCount; i++)
        if (memcmp(links[i].mac, mac, 6) == 0) return &links[i];

    if (!create || linkCount >= LINK_MAX) return nullptr;

    LinkStat& l = links[linkCount++];
    memset(&l, 0, sizeof(l));
    memcpy(l.mac, mac, 6);
    return &l;
}

static void recordPoll(LinkStat& l, bool ok)
{
    l.hist = (uint16_t)((l.hist << 1) | (ok ? 1 : 0));
    if (l.histLen < LINK_HIST_N) l.histLen++;
}

void linkRssi(const uint8_t* mac, int rssi)
{
    if (!mac || rssi >= 0 || rssi < -127) return;   // 0 — значення не отримано

    portENTER_CRITICAL(&linkMux);
    LinkStat* l = findLink(mac, true);
    if (l)
    {
        l->rssi[l->rssiPos] = (int8_t)rssi;
        l->rssiPos = (l->rssiPos + 1) % LINK_RSSI_N;
        if (l->rssiCount < LINK_RSSI_N) l->rssiCount++;
        l->lastRssiMs = millis();
        if (!l->lastRssiMs) l->lastRssiMs = 1;      // 0 означає «ще не було»
    }
    portEXIT_CRITICAL(&linkMux);
}

void linkPollSent(const uint8_t* mac)
{
    if (!mac) return;

    portENTER_CRITICAL(&linkMux);
    LinkStat* l = findLink(mac, true);
    if (l)
    {
        if (l->pending) recordPoll(*l, false);
        l->pending = true;
    }
    portEXIT_CRITICAL(&linkMux);
}

static void markAnswer(const uint8_t* mac, bool pollReply)
{
    if (!mac) return;

    portENTER_CRITICAL(&linkMux);
    LinkStat* l = findLink(mac, true);
    if (l)
    {
        l->lastAnswerMs = millis();
        if (!l->lastAnswerMs) l->lastAnswerMs = 1;
        if (pollReply && l->pending)
        {
            recordPoll(*l, true);
            l->pending = false;
        }
    }
    portEXIT_CRITICAL(&linkMux);
}

void linkAnswered(const uint8_t* mac) { markAnswer(mac, true); }
void linkAlive(const uint8_t* mac)    { markAnswer(mac, false); }

static void printAgo(Print& out, uint32_t ts, uint32_t now)
{
    if (ts) out.print((now - ts) / 1000);
    else    out.print("null");
}

void writeLinkStatsJson(Print& out)
{
    out.print("{\"links\":[");

    uint32_t now = millis();
    bool first = true;

    for (uint8_t i = 0; i < LINK_MAX; i++)
    {
        // копія одного запису під замком, друк — поза ним
        LinkStat l;
        bool have = false;

        portENTER_CRITICAL(&linkMux);
        if (i < linkCount) { l = links[i]; have = true; }
        portEXIT_CRITICAL(&linkMux);

        if (!have) break;

        if (!first) out.print(",");
        first = false;

        char addr[18];
        snprintf(addr, sizeof(addr), "%02X:%02X:%02X:%02X:%02X:%02X",
                 l.mac[0], l.mac[1], l.mac[2], l.mac[3], l.mac[4], l.mac[5]);

        out.printf("{\"addr\":\"%s\"", addr);

        if (l.rssiCount)
        {
            int last = l.rssi[(l.rssiPos + LINK_RSSI_N - 1) % LINK_RSSI_N];
            int mn = 0, sum = 0;
            for (uint8_t k = 0; k < l.rssiCount; k++)
            {
                if (k == 0 || l.rssi[k] < mn) mn = l.rssi[k];
                sum += l.rssi[k];
            }
            out.printf(",\"rssi\":%d,\"min\":%d,\"avg\":%d", last, mn, sum / (int)l.rssiCount);
        }

        out.print(",\"seen\":");
        printAgo(out, l.lastRssiMs, now);
        out.print(",\"answered\":");
        printAgo(out, l.lastAnswerMs, now);

        if (l.histLen)
        {
            uint8_t miss = 0;
            for (uint8_t k = 0; k < l.histLen; k++)
                if (!(l.hist & (1u << k))) miss++;
            out.printf(",\"polls\":%u,\"miss\":%u", l.histLen, miss);
        }

        out.print("}");
    }

    out.print("]}");
}
