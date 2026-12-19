// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "wifi_manager.h"
#include "sd_manager.h"
#include "opermodes.h"
#include "debug_log.h"
#include <WiFi.h>
#include "securityApi.h"

int Get_networks()
{
    String home_ssid = securityCfg.wifiSSID;

    int n = WiFi.scanNetworks();
    if (n == 0) {
        debugLog(LOG_CORE, "No wifi networks found");
    }
    else {
        debugLog(LOG_CORE, "Found wifi networks: %u", n);
        for (int i = 0; i < n; ++i) {
            if (home_ssid == WiFi.SSID(i)) return 1;
        }
    }

    return 0;
}

// ------------------------------------------------------------------ перевірка мережі (ping роутера)
#include "lwip/sockets.h"
#include "lwip/icmp.h"
#include "lwip/inet_chksum.h"
#include <esp_heap_caps.h>
#include "node_ota.h"   // nodeOtaBusy — не перезапускати посеред OTA вузла

#define NET_PROBE_INTERVAL  30000UL   // мс між перевірками
#define NET_PROBE_TIMEOUT   3000UL    // мс чекаємо відповіді
#define NET_FAILS_ACTION    6         // невдач поспіль до дії (~3 хв)
#define NET_PING_ID         0xD0E1

static int      netSock      = -1;
static uint16_t netSeq       = 0;
static uint32_t netSentAt    = 0;
static uint32_t netLastProbe = 0;
static uint8_t  netFails     = 0;
static bool     netSeenReply = false;   // роутер хоч раз відповів — перевірці можна вірити
static bool     netReconnected = false; // перепідключення вже було — наступний крок рестарт

static void netProbeClose()
{
    if (netSock >= 0) lwip_close(netSock);
    netSock = -1;
}

// Надіслати ping; false — не вдалося навіть надіслати (нестача пам'яті теж рахується як невдача)
static bool netProbeSend()
{
    IPAddress gw = WiFi.gatewayIP();
    if (gw == IPAddress(0, 0, 0, 0)) return false;

    netSock = lwip_socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    if (netSock < 0) return false;
    lwip_fcntl(netSock, F_SETFL, O_NONBLOCK);

    struct { struct icmp_echo_hdr h; uint8_t data[8]; } pkt = {};
    ICMPH_TYPE_SET(&pkt.h, ICMP_ECHO);
    ICMPH_CODE_SET(&pkt.h, 0);
    pkt.h.id    = lwip_htons(NET_PING_ID);
    pkt.h.seqno = lwip_htons(++netSeq);
    memcpy(pkt.data, "domovyk", 7);
    pkt.h.chksum = inet_chksum(&pkt, sizeof(pkt));

    struct sockaddr_in to = {};
    to.sin_family      = AF_INET;
    to.sin_addr.s_addr = (uint32_t)gw;
    if (lwip_sendto(netSock, &pkt, sizeof(pkt), 0, (struct sockaddr*)&to, sizeof(to)) < 0) {
        netProbeClose();
        return false;
    }
    netSentAt = millis();
    return true;
}

// Відповідь прийшла? Сирий сокет віддає пакет разом із заголовком IP
static bool netProbeReply()
{
    uint8_t buf[64];
    for (;;) {
        int n = lwip_recvfrom(netSock, buf, sizeof(buf), MSG_DONTWAIT, nullptr, nullptr);
        if (n <= 0) return false;
        int ihl = (buf[0] & 0x0F) * 4;
        if (n < ihl + (int)sizeof(struct icmp_echo_hdr)) continue;
        struct icmp_echo_hdr* h = (struct icmp_echo_hdr*)(buf + ihl);
        if (ICMPH_TYPE(h) == ICMP_ER && h->id == lwip_htons(NET_PING_ID) && h->seqno == lwip_htons(netSeq))
            return true;
    }
}

static void netProbeResult(bool ok)
{
    netProbeClose();

    if (ok) {
        if (netFails >= 2)
            debugLog(LOG_CORE, "[NET] роутер знову відповідає (після %u невдач)", netFails);
        netFails = 0;
        netSeenReply = true;
        netReconnected = false;
        return;
    }

    if (netFails < 255) netFails++;
    if (!netSeenReply) return;                    // ping роутера, мабуть, заборонено — не судимо
    if (netFails == 2)
        debugLog(LOG_CORE, "[NET] роутер не відповідає на ping (free=%u largest=%u)",
                 ESP.getFreeHeap(), heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    if (netFails < NET_FAILS_ACTION) return;

    if (!netReconnected) {
        debugLog(LOG_CORE, "[NET] мережа мертва %u перевірок поспіль при WL_CONNECTED — перепідключаю Wi-Fi",
                 netFails);
        netReconnected = true;
        netFails = 0;
        WiFi.disconnect();    // цикл побачить «Connection lost» і підключиться звичним шляхом
        return;
    }
    if (nodeOtaBusy()) return;                    // дочекаємось кінця OTA вузла
    debugLog(LOG_CORE, "[NET] мережа мертва й після перепідключення — рестарт (free=%u largest=%u)",
             ESP.getFreeHeap(), heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    delay(200);                                   // дати логу дописатися
    ESP.restart();
}

void netCheckTick()
{
    if (WiFi.status() != WL_CONNECTED) {          // підключенням займається цикл — перевірку скидаємо
        netProbeClose();
        netFails = 0;
        return;
    }

    if (netSock >= 0) {                           // чекаємо відповідь
        if (netProbeReply())                              netProbeResult(true);
        else if (millis() - netSentAt >= NET_PROBE_TIMEOUT) netProbeResult(false);
        return;
    }

    if (millis() - netLastProbe < NET_PROBE_INTERVAL) return;
    netLastProbe = millis();
    if (!netProbeSend()) netProbeResult(false);
}
