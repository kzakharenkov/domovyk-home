// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <Arduino.h>

#define AUDIO_QUEUE_SIZE 3
#define AUDIO_PATH_LEN 64
#define AUDIO_DMA_BUFS 4               // DMA-буфери I2S: кількість
#define AUDIO_DMA_BYTES 1024           // і розмір кожного (кратний 4)
#define AUDIO_MIN_HEAP_BLOCK 10000   // мін. суцільний блок heap для старту WAV
#define AUDIO_PIN_BCLK 3
#define AUDIO_PIN_LRC  8
#define AUDIO_PIN_DOUT 1

// Хто зараз тримає I2S: сповіщення (WAV з loop()) чи голос Клавдії (voice_out.cpp, своя задача)
#define AUDIO_OWNER_WAV   1
#define AUDIO_OWNER_VOICE 2
bool audioClaimI2s(uint8_t who);     // true — I2S вільний і тепер наш
void audioReleaseI2s(uint8_t who);

typedef struct
{
    char path[AUDIO_PATH_LEN];
    int8_t vol;                        // гучність, %; -1 — з налаштувань (день / ніч)
} AudioNotifyItem;

bool audioEnqueue(const char* path, int vol = -1);
void audioRequestPlay(const char* name, int vol = -1);   // з веб-обробника: файл з /audio, грає loop()


void initAudioNotify();
void audioNotifyLoop();
bool isAudioRunning();
