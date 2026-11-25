// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#include <Arduino.h>
#include <ModbusMaster.h>
#ifndef KWS
#define KWS

void initKwsBus();
void readKws();
bool scanKwsCandidates(uint8_t addr);
bool switchKws(int addr, uint8_t state);
bool kwsOffline(int addr);

#endif
