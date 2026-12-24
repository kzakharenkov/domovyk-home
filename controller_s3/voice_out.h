// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <Arduino.h>

// Голос Клавдії через динамік контролера (2.1.3). Клавдія відкриває TCP-з'єднання на VOICE_OUT_PORT,
// шле заголовок "DVP1" + частота (u16 LE) + 2 байти запасу, далі PCM 16 біт моно з уже застосованою
// гучністю; кінець фрази — закриття з'єднання. Приймає лише з адреси, з якої Клавдія питає
// /api/voice/fw/info (voice_ota.cpp). Дві власні задачі: мережа → кільце в PSRAM → I2S. loop() і
// задача AsyncTCP у прийомі не беруть участі — цикл, що стоїть на TLS хмари, мову не рве.
#define VOICE_OUT_PORT     8125
#define VOICE_OUT_RING     (1024UL * 1024)   // ~21 с при 24 кГц — Клавдія шле швидше, ніж грається
#define VOICE_OUT_PREBUF   (24000 * 2 * 300 / 1000)   // накопичити ~300 мс перед стартом

void initVoiceOut();          // після Wi-Fi: слухати порт
bool voiceOutActive();        // з'єднання відкрите або ще дограє — сповіщенням чекати
