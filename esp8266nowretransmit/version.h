// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NODE_VERSION
#define NODE_VERSION
#include "config.h"

// звичайна версія — першою: tools/publish/build_flash_nodes.py бере перший NODE_FW_VERSION з цього файлу
#ifndef DS_DIAG
#define NODE_FW_VERSION      "1.0.19"
#define NODE_FW_VERSION_CODE 10019   // major*10000 + minor*100 + patch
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
  #define NODE_FW_VARIANT 3
  #define NODE_FW_NAME    "door"
#endif

#ifdef SOLAR
  #define NODE_FW_VARIANT 4
  #define NODE_FW_NAME    "solar"
#endif

#endif
