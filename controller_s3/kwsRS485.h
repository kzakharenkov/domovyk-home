// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <ModbusMaster.h>
#ifndef KWS
#define KWS

void initKwsBus();
void readKws();
bool scanKwsCandidates(uint8_t addr);
bool switchKws(int addr, uint8_t state);
bool kwsOffline(int addr);
// Майстер «Додати пристрій»: перебір адрес 1–247 у вікні провізії, одна адреса за виклик readKws()
void kwsScanAllStart();
bool kwsScanActive();
uint8_t kwsScanCheckedCount();
uint8_t kwsScanFoundCount();

#endif
