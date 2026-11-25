// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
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
