// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Налаштування вузла — /cfg/config.json у LittleFS (розділ storage). Якщо файлу немає, береться
// старий /cfg/commands.json (лише налаштування, без списку команд), інакше стартовий
// data/config.json, вшитий у прошивку. Секрети (Wi-Fi, API-ключ, PIN) — не тут, а в NVS (net.c).

#define CFG_URL_MAX        128
#define CFG_MODEL_MAX      48
#define NEWS_URLS_MAX      3
#define NEWS_URLS_LEN      (NEWS_URLS_MAX * CFG_URL_MAX + 8)
#define NEWS_TOPICS_DEF    "безпека й війна, енергетика й відключення світла, економіка й ціни, важливі рішення влади; " \
                           "без кримінальної хроніки, спорту й світських новин"

typedef enum {
    WAKE_WAKENET = 0,   // WakeNet9 «Hi ESP»
    WAKE_MICROWW        // microWakeWord «Клавдія»
} WakeEngine;

#define ALARM_MAX          5

// Будильник: час і дні тижня (біт 0 — неділя, як tm_wday); days == 0 — разовий (після спрацювання
// видаляється). last — коли востаннє дзвонив (UTC): після перезавантаження не дзвонити вдруге
typedef struct {
    bool         used;
    bool         off;          // вимкнено на сторінці (лишається в переліку, не дзвонить)
    uint8_t      hour, min;
    uint8_t      days;
    int64_t      last;
} AlarmCfg;

typedef struct {
    WakeEngine   wakeEngine;
    float        wakeThr;              // поріг WakeNet; 0 — типовий моделі
    float        microThr;             // поріг «Клавдії» (microWakeWord), 0..1
    int          wakeMode;             // режим WakeNet: 90 — звичайний, 95 — агресивний (після restart)
    int          micShift;             // зсув 32-бітного відліку INMP441 до 16 біт
    int          ledPin;               // WS2812 на платі (DevKitC-1: 48, v1.1 — 38); -1 — немає
    bool         stt;                  // фразу після WAKE — у хмарне розпізнавання
    char         sttUrl[CFG_URL_MAX];  // API, сумісний з OpenAI /v1/audio/transcriptions
    char         sttModel[CFG_MODEL_MAX];
    char         llmUrl[CFG_URL_MAX];  // API, сумісний з OpenAI /v1/chat/completions
    char         llmModel[CFG_MODEL_MAX];
    char         llmFallback[CFG_MODEL_MAX]; // запасна модель, коли основна вичерпала ліміт; "" — немає
    char         ctrlUrl[CFG_URL_MAX]; // головний контролер (http://IP)
    bool         ctrlActions;          // виконувати дії на контролері (false — лише показати)
    bool         replyEn;              // відповідати англійською (розпізнавання й інструкції ШІ — українською)
    bool         tts;                  // озвучувати відповіді (Gemini Live, динамік MAX98357A)
    char         ttsModel[CFG_MODEL_MAX];
    char         ttsVoice[24];         // голос Gemini (Kore, Aoede, Leda…)
    int          volume;               // гучність динаміка 0–100
    uint8_t      styleFreq;            // як часто характер: 0 — рідко (~1/3), 1 — через раз, 2 — щоразу (1.2.21)
    uint8_t      style;                // характер: 0 — звичайна, 1 — з гумором, 2 — турботлива (1.2.20)
    bool         alertsOwn;            // промовляти тривоги застосунків самій (опитування /api/apps/status); 1.2.19
    bool         fwKeep;               // зберігати хибні спрацювання у /cfg/fw для дотренування (1.2.22; типово ні)
    bool         spkRemote;            // мова й будильник — через динамік контролера (1.2.15, speaker.c); сигнали — свої
    char         spkHost[64];          // куди слати звук, "host[:port]"; "" — хост із ctrlUrl, порт 8125
    int          brightDay;            // яскравість дисплея вдень 0–100
    int          brightNight;          // яскравість дисплея вночі 0–100 (0 — ледь світиться)
    AlarmCfg     alarms[ALARM_MAX];
    int          alarmVolume;          // гучність будильника наприкінці наростання, 0–100
    bool         alarmBrief;           // після «досить» — ранкове зведення (false — лише «Добре»)
    bool         unsureBeep;           // сигнал «не почула» після слова без фрази (хибні спрацювання дзенькали)
    char         newsUrls[NEWS_URLS_LEN];  // RSS/Atom, до NEWS_URLS_MAX адрес через пробіл чи новий рядок; "" — без новин
    int          newsMin;              // як часто забирати стрічки, хв
    char         newsTopics[512];      // що вважати важливим (для ШІ); кирилиця — 2 байти на літеру
    bool         newsBrief;            // 2–3 головні новини в ранковому зведенні
} VoiceConfig;

// Монтує LittleFS і читає файл (або стартовий). Помилка ФС — працюємо на стартовому.
esp_err_t configInit(void);

// Доступ до конфігурації — лише під блокуванням
VoiceConfig *configLock(void);
bool cfgReplyEn(void);            // коротко: відповіді англійською?
void configUnlock(bool changed);   // changed — збільшити версію (хто кешує — перечитає)
uint32_t configVersion(void);

#define CFG_BASE  "/cfg"           // LittleFS (розділ storage): config.json, fw/ (wakelog.c)
int configFsInfo(size_t *total, size_t *used);   // 0 — гаразд

esp_err_t configSave(void);
// Зберегти у фоні — для задач зі стеком у PSRAM (вони не можуть писати flash самі)
void configSaveLater(void);
esp_err_t configReload(void);      // з файлу
esp_err_t configResetDefaults(void);

// JSON поточної конфігурації (malloc, звільняти free)
char *configToJson(void);

const char *wakeEngineName(WakeEngine e);
bool wakeEngineParse(const char *s, WakeEngine *out);
