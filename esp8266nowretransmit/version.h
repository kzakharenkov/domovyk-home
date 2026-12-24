// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NODE_VERSION
#define NODE_VERSION
#include "config.h"

// звичайна версія — першою: tools/publish/build_flash_nodes.py бере перший NODE_FW_VERSION з цього файлу
#if !defined(DS_DIAG) && !defined(SNIFF_DIAG)
#define NODE_FW_VERSION      "1.0.24"
#define NODE_FW_VERSION_CODE 10024   // major*10000 + minor*100 + patch
#elif defined(SNIFF_DIAG)  // експеримент: RSSI на реле (sniff.h) — окрема версія; 1.0.98 — promiscuous, не вийшло
#define NODE_FW_VERSION      "1.0.96"
#define NODE_FW_VERSION_CODE 10096
#else            // діагностична збірка DS18B20 — окрема версія, щоб на сторінці «Оновлення» було видно, що стоїть
#define NODE_FW_VERSION      "1.0.99"
#define NODE_FW_VERSION_CODE 10099
#endif

// Варіант прошивки: іде в MSG_INFO.value і в маркер образу "CLDLS-NODE:<name>;",
// за яким контролер не дасть залити чужий .bin (main/node_ota.h)
#ifdef VER1
  #define NODE_FW_VARIANT 1
  #define NODE_FW_NAME    "thermostat"
#endif

#ifdef VER3
  #if SENSOR_KIND == SENSOR_LEAK   // та сама плата, інший датчик: свій маркер — образ дверей сюди не заллється
    #define NODE_FW_VARIANT 5
    #define NODE_FW_NAME    "leak"
  #elif SENSOR_KIND == SENSOR_KEYS  // ключниця (плата рев. G)
    #define NODE_FW_VARIANT 6
    #define NODE_FW_NAME    "keys"
  #else
    #define NODE_FW_VARIANT 3
    #define NODE_FW_NAME    "door"
  #endif
#endif

#ifdef SOLAR
  #define NODE_FW_VARIANT 4
  #define NODE_FW_NAME    "solar"
#endif

#endif
