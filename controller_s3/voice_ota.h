// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// OTA голосового вузла «Клавдія» (voicenode): образ у флеші контролера, нода забирає сама
void setupVoiceOtaApi();
const char* voiceNodeIp();   // адреса, з якої Клавдія востаннє питала /api/voice/fw/info; "" — ще не питала
