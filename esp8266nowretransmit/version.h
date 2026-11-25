// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#ifndef NODE_VERSION
#define NODE_VERSION
#include "config.h"

#define NODE_FW_VERSION      "1.0.12"
#define NODE_FW_VERSION_CODE 10012   // major*10000 + minor*100 + patch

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
