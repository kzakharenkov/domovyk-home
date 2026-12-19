// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

// Розпізнавання фрази в хмарі (API, сумісний з OpenAI /v1/audio/transcriptions; типово Groq
// whisper-large-v3). Після WAKE розпізнавач пише фразу (вихід AFE) через sttRecFrame(), кінець —
// за детектором мовлення; запис іде окремій задачі, яка друкує «STT "…"».

#define STT_MAX_SEC        15     // найдовша фраза (8 с обривало повільну мову)
#define STT_SKIP_MS        100    // після WAKE — ще хвіст слова активації, мовою не вважаємо
#define STT_MIN_RUN_MS     250    // мова — лише відрізок, довший за це поспіль
#define STT_MIN_SPEECH_MS  400    // менше мови за фразу — не надсилаємо (Whisper вигадує текст на тиші)
#define STT_END_SILENCE_MS 2000   // тиша після мови — кінець фрази (0,8 і 1,3 с обривали на паузі «подумати»)
#define STT_NO_SPEECH_MS   7000   // мова так і не почалась — кінець без запиту
#define STT_FOLLOW_MS      6000   // продовження без слова активації: чекати мову стільки
#define STT_PREROLL_MS     1200   // звук до WAKE, що йде у фразу (команда без паузи після «Клавдія»)
#define STT_PRE_JOIN_MS    400    // мова почалась у цей час після WAKE — фраза з передзаписом
#define STT_WAKE_TAIL_MS   700    // така мова, що скінчилась до цього часу після WAKE, — хвіст «Клавдії»
#define STT_TAIL_GAP_MS    300    // …якщо після неї стільки тиші (пауза після слова — ще не кінець фрази)
#define STT_TAIL_WAIT_MS   2500   // після такого «хвоста» кінець фрази — лише після стількох тиші (а не 2 с)
#define STT_TEXT_MAX       256    // розпізнана фраза
#define STT_REPLY_MAX      1536   // відповідь ШІ (бріф, стан кількох застосунків; 768 обрізало)

esp_err_t sttInit(void);

// Текст одразу до ШІ (консоль «ask»), без запису й Whisper; false — зайнято
bool sttAsk(const char *text);

// Лише озвучити текст (консоль «say»); false — зайнято
bool sttSay(const char *text);

// Озвучити нагадування (сигнал + фраза гучністю будильника, remind.c); false — зайнято
bool sttRemind(const char *text);

// Озвучити окремою TTS-моделлю (консоль «say -r»: повний звук для tools/tts_wav.py); false — зайнято
bool sttSayRest(const char *text);

// Почати запис фрази (після WAKE); false — STT вимкнено або попередній запит ще йде
bool sttRecStart(void);

// Продовження: Клавдія не почула команду (тиша, вигадка Whisper) або сама попросила договорити —
// один раз слухає ще STT_FOLLOW_MS без слова активації. Розпізнавач забирає запит, коли динамік
// замовк; true — запит був (і його знято), тоді запис починає sttRecStartFollowUp()
bool sttTakeFollowUp(void);
bool sttRecStartFollowUp(void);

// Передзапис: звук перед WAKE (останні STT_PREROLL_MS) — одразу після sttRecStart(). Слово активації
// спрацьовує з запізненням, і початок команди, сказаної без паузи, був уже позаду («Година» замість
// «Котра година»). Якщо мова почалась до STT_PRE_JOIN_MS — фраза надсилається разом із ним
// (Whisper чує «Клавдія, котра година»), інакше передзапис відкидається.
void sttRecPreroll(const int16_t *pcm, size_t samples);

// Кадр виходу AFE; vadCache — обрізаний початок мови (лише на першому кадрі мови).
// Повертає true, поки фраза триває; false — фразу завершено (надіслано або відкинуто).
bool sttRecFrame(const int16_t *pcm, size_t samples, bool speech,
                 const int16_t *vadCache, size_t cacheSamples);

bool sttRecording(void);
bool sttBusy(void);       // фраза записується або ще надсилається
