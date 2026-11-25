// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#pragma once
#include <Arduino.h>

#define AUDIO_QUEUE_SIZE 3
#define AUDIO_PATH_LEN 64
#define AUDIO_DMA_BUFS 4               // DMA-буфери I2S: кількість
#define AUDIO_DMA_BYTES 1024           // і розмір кожного (кратний 4)
#define AUDIO_MIN_HEAP_BLOCK 10000   // мін. суцільний блок heap для старту WAV

typedef struct
{
    char path[AUDIO_PATH_LEN];
} AudioNotifyItem;

bool audioEnqueue(const char* path);
void audioRequestPlay(const char* name);   // з веб-обробника: файл з /audio, грає loop()


void initAudioNotify();
void audioNotifyLoop();
bool isAudioRunning();
