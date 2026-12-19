// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <Arduino.h>

// Звук сповіщення на іншому контролері (з 1.1.109): контролер у господарському приміщенні бачить
// подію, а озвучує її контролер у житлових кімнатах. Надсилається лише ім'я файлу —
// POST http://<ip>/api/audio/play?file=NAME.wav, той контролер грає власну копію з /audio зі своєю
// гучністю. Неблокуюче (AsyncClient), до REMOTE_AUDIO_TRIES спроб, далі — рядок у журналі.

#define REMOTE_AUDIO_SLOTS     4
#define REMOTE_AUDIO_TRIES     3
#define REMOTE_AUDIO_RETRY_MS  20000UL

void remoteAudioSend(const char* host, const char* path);   // лише з loop()
void remoteAudioLoop();
