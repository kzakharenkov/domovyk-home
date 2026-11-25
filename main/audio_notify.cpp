// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#include "sd_manager.h"
#include "audio_notify.h"
#include "notification.h"
#include "debug_log.h"
#include "data.h"   // uiLang
#include "esp_heap_caps.h"

#include "AudioFileSourceSD.h"
#include "AudioGeneratorWAV.h"
#include "AudioOutputI2S.h"

/* ==== AUDIO ==== */
static AudioGeneratorWAV* wav = nullptr;
static AudioFileSourceSD* file = nullptr;
static AudioOutputI2S* out = nullptr;

/* ==== QUEUE ==== */
static AudioNotifyItem queue[AUDIO_QUEUE_SIZE];
static uint8_t qHead = 0;
static uint8_t qTail = 0;
static uint8_t qCount = 0;
static bool audioBusy = false;

void initAudioNotify()
{
  out = new AudioOutputI2S();
  out->SetPinout(26, 25, 22);  // BCLK, LRC, DOUT
  out->SetGain(0.8);
  // DMA-буфери I2S виділяються на кожен звук і звільняються після нього. Типово бібліотека бере
  // 5 × 2304 Б (~11,5 КБ суцільними блоками) — саме на старті звуку heap падав до ~6 КБ.
  // 4 × 1024 Б = 4 КБ: 64 мс запасу при 16 кГц, loop() встигає підкидати дані.
  out->SetBuffers(AUDIO_DMA_BUFS, AUDIO_DMA_BYTES);
}

// Звільнити програвач (і після нормального кінця, і коли WAV не стартував)
static void releasePlayer()
{
  if (wav) { wav->stop(); delete wav; wav = nullptr; }
  if (file) { delete file; file = nullptr; }
  audioBusy = false;
}

/* ==== QUEUE ==== */

bool audioEnqueue(const char* path)
{
  if (!path || !path[0])
    return false;

  if (qCount >= AUDIO_QUEUE_SIZE)
  {
    debugLog(LOG_AUDIO, "[AUDIO] Queue full, drop");
    return false;
  }

  // Звуки лежать у /audio; у конфігах шлях може бути й старим ("/X.wav"),
  // тому беремо лише ім'я файлу.
  const char* name = strrchr(path, '/');
  name = name ? name + 1 : path;
  if (!name[0])
    return false;

  snprintf(queue[qTail].path, AUDIO_PATH_LEN, SD_DIR_AUDIO "/%s", name);

  debugLog(LOG_AUDIO, "Enqueued: %s", queue[qTail].path);

  qTail = (qTail + 1) % AUDIO_QUEUE_SIZE;
  qCount++;

  return true;
}

// Програвання з веб-сторінки (кнопка ▶ на картці): обробник AsyncTCP лише лишає ім'я в слоті,
// у чергу його ставить loop() — черга не захищена від двох задач
static char playReq[AUDIO_PATH_LEN];
static volatile bool playReqSet = false;

void audioRequestPlay(const char* name)
{
  if (playReqSet || !name || !name[0]) return;
  strlcpy(playReq, name, sizeof(playReq));
  playReqSet = true;   // останнім: слот готовий
}

/* ==== PLAYBACK ==== */

static void startNext()
{
  if (audioBusy || qCount == 0)
    return;

  AudioNotifyItem& it = queue[qHead];

  const char* path = it.path;

  qHead = (qHead + 1) % AUDIO_QUEUE_SIZE;
  qCount--;

  // Мова звуків: /audio/<мова>/<файл>, якщо є; інакше — основний (український) з /audio
  static char langPath[AUDIO_PATH_LEN + 4];
  if (path[0] && strcmp(uiLang, "uk")) {
    const char* name = strrchr(path, '/');
    snprintf(langPath, sizeof(langPath), SD_DIR_AUDIO "/%s/%s", uiLang, name ? name + 1 : path);
    if (SD.exists(langPath)) path = langPath;
  }

  if (!path[0] || !SD.exists(path))
  {
    debugLog(LOG_AUDIO, "Missing file: %s", path);
    return;
  }

  file = new AudioFileSourceSD(path);
  wav = new AudioGeneratorWAV();
  audioBusy = true;
  if (!wav->begin(file, out)) {
    // раніше тут лишались file/wav у пам'яті, а audioBusy — назавжди true: звук «німів» до рестарту
    debugLog(LOG_AUDIO, "Не вдалося почати: %s", path);
    releasePlayer();
    return;
  }

  debugLog(LOG_AUDIO, "Play: %s", path);
}

bool isAudioRunning()
{
  return audioBusy;
}

void audioNotifyLoop()
{
  if (playReqSet) {
    audioEnqueue(playReq);
    playReqSet = false;
  }

  if (wav) {
    if (!wav->isRunning() || !wav->loop()) {
      releasePlayer();
      debugLog(LOG_AUDIO, "Done");
    }
  }

  // --- Далі логіка старту нового звуку ---
  if (audioBusy || qCount == 0) return;
  if (telegramCanSend()) return;   // TG і I2S не одночасно, але TG без пам'яті звук не блокує

  // WAV із SD потребує кількох КБ, не 32 КБ як TLS
  if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < AUDIO_MIN_HEAP_BLOCK) {
    static uint32_t lastWarn = 0;
    if (lastWarn == 0 || millis() - lastWarn >= 60000) {
      lastWarn = millis();
      debugLog(LOG_AUDIO, "Аудіо чекає пам'ять: largest=%u",
               heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    }
    return;
  }

  if (!audioBusy) {
    startNext();
  }
}
