// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "sd_manager.h"
#include "audio_notify.h"
#include "notification.h"
#include "debug_log.h"
#include "data.h"   // uiLang, soundVolDay/Night
#include "time_manager.h"   // isNightHours
#include "esp_heap_caps.h"
#include "voice_out.h"

#include "AudioFileSourceLittleFS.h"
#include "AudioGeneratorWAV.h"
#include "AudioOutputI2S.h"

/* ==== AUDIO ==== */
static AudioGeneratorWAV* wav = nullptr;
static AudioFileSourceLittleFS* file = nullptr;
static AudioOutputI2S* out = nullptr;

/* ==== QUEUE ==== */
static AudioNotifyItem queue[AUDIO_QUEUE_SIZE];
static uint8_t qHead = 0;
static uint8_t qTail = 0;
static uint8_t qCount = 0;
static bool audioBusy = false;

static portMUX_TYPE i2sMux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t i2sOwner = 0;

bool audioClaimI2s(uint8_t who)
{
  portENTER_CRITICAL(&i2sMux);
  bool ok = i2sOwner == 0 || i2sOwner == who;
  if (ok) i2sOwner = who;
  portEXIT_CRITICAL(&i2sMux);
  return ok;
}

void audioReleaseI2s(uint8_t who)
{
  portENTER_CRITICAL(&i2sMux);
  if (i2sOwner == who) i2sOwner = 0;
  portEXIT_CRITICAL(&i2sMux);
}

void initAudioNotify()
{
  out = new AudioOutputI2S();
  out->SetPinout(AUDIO_PIN_BCLK, AUDIO_PIN_LRC, AUDIO_PIN_DOUT);  // DevKit-30: 26 / 25 / 22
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
  audioReleaseI2s(AUDIO_OWNER_WAV);
}

/* ==== QUEUE ==== */

bool audioEnqueue(const char* path, int vol)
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
  queue[qTail].vol = (vol < 0) ? -1 : (int8_t)constrain(vol, 0, 100);

  debugLog(LOG_AUDIO, "Enqueued: %s", queue[qTail].path);

  qTail = (qTail + 1) % AUDIO_QUEUE_SIZE;
  qCount++;

  return true;
}

// Програвання з веб-сторінки (кнопка ▶ на картці): обробник AsyncTCP лише лишає ім'я в слоті,
// у чергу його ставить loop() — черга не захищена від двох задач
static char playReq[AUDIO_PATH_LEN];
static int8_t playReqVol = -1;
static volatile bool playReqSet = false;

void audioRequestPlay(const char* name, int vol)
{
  if (playReqSet || !name || !name[0]) return;
  strlcpy(playReq, name, sizeof(playReq));
  playReqVol = (vol < 0) ? -1 : (int8_t)constrain(vol, 0, 100);
  playReqSet = true;   // останнім: слот готовий
}

// Відсотки → підсилення I2S. Квадрат — щоб половина шкали й на слух була «удвічі тихіше»
// (лінійна шкала майже вся звучить однаково гучно); 80 % = 0.8, як було зашито до 1.1.109.
static float volToGain(int pct)
{
  float x = pct / 100.0f;
  return 1.25f * x * x;
}

/* ==== PLAYBACK ==== */

static void startNext()
{
  if (audioBusy || qCount == 0)
    return;
  // I2S тримає голос Клавдії — сповіщення лишається в черзі
  if (!audioClaimI2s(AUDIO_OWNER_WAV))
    return;

  AudioNotifyItem& it = queue[qHead];

  const char* path = it.path;
  int vol = it.vol >= 0 ? it.vol : (isNightHours() ? soundVolNight : soundVolDay);

  qHead = (qHead + 1) % AUDIO_QUEUE_SIZE;
  qCount--;

  // Мова звуків: /audio/<мова>/<файл>, якщо є; інакше — основний (український) з /audio
  static char langPath[AUDIO_PATH_LEN + 4];
  if (path[0] && strcmp(uiLang, "uk")) {
    const char* name = strrchr(path, '/');
    snprintf(langPath, sizeof(langPath), SD_DIR_AUDIO "/%s/%s", uiLang, name ? name + 1 : path);
    if (LittleFS.exists(langPath)) path = langPath;
  }

  if (!path[0] || !LittleFS.exists(path))
  {
    debugLog(LOG_AUDIO, "Missing file: %s", path);
    audioReleaseI2s(AUDIO_OWNER_WAV);
    return;
  }

  if (vol <= 0)
  {
    debugLog(LOG_AUDIO, "Гучність 0 — без звуку: %s", path);
    audioReleaseI2s(AUDIO_OWNER_WAV);
    return;
  }
  out->SetGain(volToGain(vol));

  file = new AudioFileSourceLittleFS(path);
  wav = new AudioGeneratorWAV();
  audioBusy = true;
  if (!wav->begin(file, out)) {
    // раніше тут лишались file/wav у пам'яті, а audioBusy — назавжди true: звук «німів» до рестарту
    debugLog(LOG_AUDIO, "Не вдалося почати: %s", path);
    releasePlayer();
    return;
  }

  debugLog(LOG_AUDIO, "Play: %s (%d%%)", path, vol);
}

bool isAudioRunning()
{
  return audioBusy;
}

void audioNotifyLoop()
{
  if (playReqSet) {
    audioEnqueue(playReq, playReqVol);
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
  if (voiceOutActive()) return;    // говорить Клавдія — сповіщення після неї
  if (telegramCanSend()) return;   // TG і I2S не одночасно, але TG без пам'яті звук не блокує

  // WAV із флешу потребує кількох КБ, не 32 КБ як TLS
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
