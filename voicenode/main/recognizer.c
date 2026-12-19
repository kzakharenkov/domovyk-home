// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "recognizer.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"

#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "model_path.h"
#include "esp_partition.h"

#include "config.h"
#include "led.h"
#include "mic.h"
#include "microww.h"
#include "speaker.h"
#include "stt.h"
#include "wakelog.h"
#include "alarm.h"

static const char *TAG = "sr";

static srmodel_list_t *gModels;
static const esp_afe_sr_iface_t *gAfe;
static esp_afe_sr_data_t *gAfeData;
static WakeEngine gEngine;          // фактичний режим (microww без моделі — wakenet)
static char *gWnName;

// Діагностика конвеєра — рядок «AFE …» кожні AFE_STAT_MS (поки STAT_SEC після старту
// або доки детектор мовлення чує голос)
#define AFE_STAT_MS   2000
#define AFE_STAT_SEC  600
#define PRE_SAMPLES   (STT_PREROLL_MS * 16)   // 16 кГц
#define PHRASE_DROP_DB 26.0f  // тихіше за пік фрази на стільки — уже не мова (фон); 20 губило тихий кінець фрази
#define WAKE_VAD_MS   1500   // слово активації приймаємо, лише якщо стільки тому ще була мова
static volatile uint32_t gFeedCount;

// Самоперевірка: замість мікрофона в AFE подається еталонний запис з розділу testpcm
// (заголовок «VPCM» + uint32 кількість відліків + PCM 16 біт 16 кГц; пише
// tools/write_testpcm.py). Розділ відображається в пам'ять (mmap) при першому selftest.
static const int16_t *gSelfPcm;
static size_t gSelfTotal;
static volatile size_t gSelfPos;        // позиція у відліках + 1; 0 — вимкнено
static volatile float gSelfGain = 1.0f;

// ---------------------------------------------------------------- подача звуку

static void feedTask(void *arg) {
    int chunk = gAfe->get_feed_chunksize(gAfeData);
    int ch = gAfe->get_feed_channel_num(gAfeData);
    int16_t *buf = malloc(chunk * ch * sizeof(int16_t));
    assert(buf);

    for (;;) {
        VoiceConfig *c = configLock();
        int shift = c->micShift;
        configUnlock(false);

        // Мікрофон читаємо завжди — він задає темп реального часу
        if (micRead(buf, chunk * ch, shift) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }

        if (gSelfPos) {
            const int16_t *pcm = gSelfPcm;
            size_t total = gSelfTotal;
            size_t pos = gSelfPos - 1;

            for (int i = 0; i < chunk * ch; i++) {
                float v = pos < total ? pcm[pos++] * gSelfGain : 0;
                buf[i] = v > INT16_MAX ? INT16_MAX : (v < INT16_MIN ? INT16_MIN : (int16_t)v);
            }

            if (pos >= total) {
                gSelfPos = 0;
                printf("SELFTEST END\n");
            } else gSelfPos = pos + 1;
        }

        // Власне слово — на тому ж звуці, що йде в AFE (зокрема на еталоні selftest)
        if (gEngine == WAKE_MICROWW) microwwFeed(buf, chunk * ch);

        gAfe->feed(gAfeData, buf);
        gFeedCount++;
    }
}

// ---------------------------------------------------------------- розпізнавання

// Пороги слова активації (діють одразу; режим WakeNet — після перезавантаження)
static void applyConfig(void) {
    VoiceConfig *c = configLock();
    if (gEngine == WAKE_MICROWW) microwwSetCutoff(c->microThr);
    else if (c->wakeThr > 0) gAfe->set_wakenet_threshold(gAfeData, 1, c->wakeThr);
    else gAfe->reset_wakenet_threshold(gAfeData, 1);
    configUnlock(false);
}

static void detectTask(void *arg) {
    uint32_t seenVersion = configVersion();   // recognizerStart уже застосував поточну
    bool listening = false;                   // після WAKE пишемо фразу
    bool sttStarted = false;                  // фразу пише stt.c (він і веде світлодіод)

    // microww: WakeNet лишається в конвеєрі AFE (той самий сигнал), але виявлення вимкнено
    if (gEngine != WAKE_WAKENET) gAfe->disable_wakenet(gAfeData);
    printf("READY %s\n", gEngine == WAKE_MICROWW ? "(скажіть «Клавдія»)" : "(скажіть «Hi ESP»)");

    // Лічильники за вікно AFE_STAT_MS
    int64_t statStart = esp_timer_get_time();
    uint32_t stFetch = 0, stFail = 0, stSpeech = 0, stWake = 0, feedStart = gFeedCount;
    float stVolMax = -100.0f, stRingMin = 1.0f;
    int64_t lastSpeechUs = INT64_MIN / 2;     // коли детектор мови AFE востаннє чув голос

    // Кільце передзапису (звук до WAKE) і буфер, у який його розгортають по порядку — у PSRAM
    int16_t *pre = heap_caps_malloc(PRE_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int16_t *preTmp = heap_caps_malloc(PRE_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!pre || !preTmp) {
        printf("WARN немає пам'яті під передзапис — команду краще казати після паузи\n");
        free(pre);
        free(preTmp);
        pre = preTmp = NULL;
    }
    size_t prePos = 0, preLen = 0;
    float phrasePeak = -100.0f;               // найгучніша мова поточної фрази, dBFS
    int64_t listenStartUs = 0;                // коли почався запис фрази
    // Діагностика фрази (рядок «STT кадри» наприкінці): чому команду не почуто — VAD мовчав чи пік відсік
    int lnFrames = 0, lnVad = 0, lnCut = 0;
    float lnVolMax = -100.0f;
    // Покадровий слід фрази: «.» — VAD мовчить; A/B/C/D — мова гучністю >-20/-30/-40/нижче dBFS;
    // мала літера — VAD чує, але відсічено порогом піку фрази
    static char lnTrace[400];
    int lnTraceLen = 0;

    for (;;) {
        if (configVersion() != seenVersion) {
            seenVersion = configVersion();
            applyConfig();
        }

        afe_fetch_result_t *res = gAfe->fetch(gAfeData);

        int64_t now = esp_timer_get_time();
        if (now - statStart >= AFE_STAT_MS * 1000) {
            if (now < (int64_t)AFE_STAT_SEC * 1000000 || stSpeech > 0) {
                if (gEngine == WAKE_MICROWW) printf("MWW макс %.3f  ", microwwTakeMaxProb());
                printf("AFE fetch=%lu feed=%lu fail=%lu мова=%lu wn=%lu гучн=%.1f dBFS буфер вільний≥%.0f%%%s\n",
                       (unsigned long)stFetch, (unsigned long)(gFeedCount - feedStart), (unsigned long)stFail,
                       (unsigned long)stSpeech, (unsigned long)stWake,
                       stVolMax, stRingMin * 100, listening ? " [слухає фразу]" : "");
            }
            statStart = now;
            feedStart = gFeedCount;
            stFetch = stFail = stSpeech = stWake = 0;
            stVolMax = -100.0f;
            stRingMin = 1.0f;
        }

        if (!res || res->ret_value == ESP_FAIL) {
            stFail++;
            continue;
        }

        stFetch++;
        if (res->vad_state == VAD_SPEECH) stSpeech++;
        if (res->wakeup_state == WAKENET_DETECTED) stWake++;
        if (res->data_volume > stVolMax) stVolMax = res->data_volume;
        if (res->ringbuff_free_pct < stRingMin) stRingMin = res->ringbuff_free_pct;

        // Поки грає динамік — модель «Клавдії» не слухає (після — її стан скидається). Крім будильника:
        // у мелодії немає мови (власного голосу модель не почує), а «Клавдія, вимкни» треба почути й
        // під час дзвону — вкласти слово в паузу між фразами майже не вдавалось
        bool spkMuted = spkActive(300) && !alarmRinging();
        if (gEngine == WAKE_MICROWW) microwwMute(spkMuted);

        float wakeProb = 0;
        bool detected = gEngine == WAKE_MICROWW ? microwwTakeDetection(&wakeProb)
                                                : res->wakeup_state == WAKENET_DETECTED;
        // Поки грає динамік (і 0,3 с після) — мікрофон чує саму Клавдію, слово активації не приймаємо
        if (detected && spkMuted) {
            printf("WAKE проігноровано — грає динамік\n");
            detected = false;
        }
        // Слово активації — це мова: якщо детектор мови AFE за останні WAKE_VAD_MS не чув голосу,
        // спрацювання хибне (траплялось уночі в повній тиші)
        if (res->vad_state == VAD_SPEECH) lastSpeechUs = now;
        if (detected && now - lastSpeechUs > WAKE_VAD_MS * 1000) {
            printf("WAKE проігноровано — мови не було (p=%.3f)\n", wakeProb);
            detected = false;
        }
        bool woke = !listening && detected;
        // Продовження: Клавдія не почула або попросила договорити — слухаємо ще раз без слова
        // активації, коли динамік замовк (сигнал і відповідь уже дограли)
        bool follow = !woke && !listening && !spkActive(300) && sttTakeFollowUp();
        if (woke || follow) {
            // Після WAKE — лише світлодіод, без звуку: сигнал «слухаю» потрапляв у запис і
            // заважав команді, сказаній одразу після «Клавдія», без паузи
            if (woke) {
                if (gEngine == WAKE_MICROWW) printf("WAKE %s p=%.3f\n", MICROWW_NAME, wakeProb);
                else printf("WAKE %s\n", gWnName);
            }
            // На час фрази слово активації вимкнено — повторне спрацювання не перериває запис
            if (gEngine == WAKE_MICROWW) microwwPause(true);
            else gAfe->disable_wakenet(gAfeData);
            listening = true;
            ledSet(LED_LISTEN);
            sttStarted = woke ? sttRecStart() : sttRecStartFollowUp();
            if (sttStarted && woke && pre) {
                // Кільце → по порядку: від найстарішого відліку (preLen — скільки вже накопичено)
                size_t tail = PRE_SAMPLES - prePos;
                if (preLen == PRE_SAMPLES) {
                    memcpy(preTmp, pre + prePos, tail * sizeof(int16_t));
                    memcpy(preTmp + tail, pre, prePos * sizeof(int16_t));
                } else {
                    memcpy(preTmp, pre, preLen * sizeof(int16_t));
                }
                sttRecPreroll(preTmp, preLen);
                wakelogHold(preTmp, preLen, wakeProb);   // якщо команди не буде — збережеться
            }
            preLen = prePos = 0;
            phrasePeak = -100.0f;
            listenStartUs = now;
            lnFrames = lnVad = lnCut = 0;
            lnVolMax = -100.0f;
            lnTraceLen = 0;
            if (!sttStarted) printf("STT вимкнено або попередній запит ще йде\n");
        }

        if (!listening) {
            // Передзапис: останні STT_PREROLL_MS виходу AFE — у кільце
            size_t n = res->data_size / sizeof(int16_t);
            if (pre && n <= PRE_SAMPLES) {
                size_t first = n < PRE_SAMPLES - prePos ? n : PRE_SAMPLES - prePos;
                memcpy(pre + prePos, res->data, first * sizeof(int16_t));
                memcpy(pre, res->data + first, (n - first) * sizeof(int16_t));
                prePos = (prePos + n) % PRE_SAMPLES;
                preLen = preLen + n < PRE_SAMPLES ? preLen + n : PRE_SAMPLES;
            }
            continue;
        }

        // Мова для фрази — VAD і гучність не нижче піку цієї фрази на PHRASE_DROP_DB: VAD рахує мовою
        // й фонові голоси/телевізор (−35…−50 dBFS), і фраза тяглась до межі STT_MAX_SEC
        bool vad = res->vad_state == VAD_SPEECH;
        // Пік — без хвоста самої «Клавдії» (перші STT_WAKE_TAIL_MS): сказане близько й голосно слово
        // задирало пік, і команда після паузи, на 20 dB тихіша, мовою вже не вважалась
        if (vad && now - listenStartUs > STT_WAKE_TAIL_MS * 1000LL && res->data_volume > phrasePeak)
            phrasePeak = res->data_volume;
        bool speech = vad && res->data_volume > phrasePeak - PHRASE_DROP_DB;
        lnFrames++;
        if (vad) lnVad++;
        if (vad && !speech) lnCut++;
        if (res->data_volume > lnVolMax) lnVolMax = res->data_volume;
        if (lnTraceLen < (int)sizeof(lnTrace) - 1) {
            float v = res->data_volume;
            char ch = !vad ? '.' : v > -20 ? 'A' : v > -30 ? 'B' : v > -40 ? 'C' : 'D';
            if (vad && !speech) ch += 'a' - 'A';
            lnTrace[lnTraceLen++] = ch;
        }
        if (sttRecording())
            sttRecFrame(res->data, res->data_size / sizeof(int16_t), speech,
                        res->vad_cache_size > 0 ? res->vad_cache : NULL, res->vad_cache_size / sizeof(int16_t));

        if (!sttRecording()) {
            listening = false;
            int frameMs = (int)(res->data_size / sizeof(int16_t) * 1000 / 16000);
            printf("STT кадри: %d мс, VAD мова %d мс, відсік пік %d мс, гучн макс %.1f пік %.1f dBFS\n",
                   lnFrames * frameMs, lnVad * frameMs, lnCut * frameMs, lnVolMax, phrasePeak);
            lnTrace[lnTraceLen] = 0;
            printf("STT слід (%d мс/кадр): %s\n", frameMs, lnTrace);
            if (gEngine == WAKE_MICROWW) microwwPause(false);
            else gAfe->enable_wakenet(gAfeData);
            // зі STT колір далі веде stt.c (жовтий → зелений/червоний)
            if (!sttStarted) ledSet(LED_OFF);
        }
    }
}

// ---------------------------------------------------------------- запуск

esp_err_t recognizerStart(void) {
    gModels = esp_srmodel_init("model");
    if (!gModels || gModels->num == 0) {
        ESP_LOGE(TAG, "у розділі model немає моделей — прошийте повністю (idf.py flash)");
        return ESP_ERR_NOT_FOUND;
    }
    for (int i = 0; i < gModels->num; i++)
        ESP_LOGI(TAG, "модель: %s (%s)", gModels->model_name[i], gModels->model_info[i] ? gModels->model_info[i] : "");

    VoiceConfig *c = configLock();
    gEngine = c->wakeEngine;
    int wakeMode = c->wakeMode;
    float cutoff = c->microThr;
    configUnlock(false);

    if (gEngine == WAKE_MICROWW) {
        esp_err_t e = microwwInit(cutoff);
        if (e != ESP_OK) {
            printf("WARN власне слово не запустилось (%s) — працюю з WakeNet «Hi ESP»\n", esp_err_to_name(e));
            gEngine = WAKE_WAKENET;
        }
    }

    // Один мікрофон, без опорного каналу динаміка: формат «M»
    afe_config_t *ac = afe_config_init("M", gModels, AFE_TYPE_SR, AFE_MODE_LOW_COST);
    if (!ac) return ESP_FAIL;

    // WakeNet лишається в конвеєрі завжди: з ним AFE дає той самий сигнал (АРП від WakeNet),
    // на якому перевірено запис фрази; у режимі microww виявлення вимкнено в detectTask
    gWnName = ac->wakenet_model_name;
    if (!gWnName) {
        ESP_LOGE(TAG, "немає моделі WakeNet");
        afe_config_free(ac);
        return ESP_ERR_NOT_FOUND;
    }
    gWnName = strdup(gWnName);
    ac->wakenet_mode = (wakeMode == 95) ? DET_MODE_95 : DET_MODE_90;
    ac->aec_init = false;
    ac->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    ac->agc_init = true;
    ac->agc_mode = AFE_AGC_MODE_WEBRTC;
    ac->agc_compression_gain_db = 9;
    ac->agc_target_level_dbfs = 3;

    afe_config_print(ac);

    gAfe = esp_afe_handle_from_config(ac);
    gAfeData = gAfe->create_from_config(ac);
    afe_config_free(ac);
    if (!gAfeData) return ESP_FAIL;

    ESP_LOGI(TAG, "режим активації: %s", wakeEngineName(gEngine));
    applyConfig();

    // Результат перевіряємо: без внутрішньої пам'яті під стек задача мовчки не стартує,
    // а AFE лише скаржиться на переповнений буфер. Стек detect — у PSRAM
    if (xTaskCreatePinnedToCore(feedTask, "feed", 4 * 1024, NULL, 5, NULL, 0) != pdPASS ||
        xTaskCreatePinnedToCoreWithCaps(detectTask, "detect", 8 * 1024, NULL, 5, NULL, 1, MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "не вдалося створити задачі розпізнавання (вільно внутрішньої %u Б)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "вільно внутрішньої пам'яті: %u Б", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    return ESP_OK;
}

static bool mapSelfTest(void) {
    if (gSelfPcm) return true;

    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "testpcm");
    if (!part) {
        printf("SELFTEST немає розділу testpcm\n");
        return false;
    }

    const void *ptr;
    esp_partition_mmap_handle_t handle;
    if (esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &ptr, &handle) != ESP_OK) {
        printf("SELFTEST не вдалося відобразити testpcm\n");
        return false;
    }

    const uint8_t *b = ptr;
    uint32_t samples;
    memcpy(&samples, b + 4, sizeof(samples));
    if (memcmp(b, "VPCM", 4) != 0 || samples == 0 || samples > (part->size - 8) / 2) {
        printf("SELFTEST у testpcm немає запису (tools/write_testpcm.py)\n");
        esp_partition_munmap(handle);
        return false;
    }

    gSelfPcm = (const int16_t *)(b + 8);
    gSelfTotal = samples;
    return true;
}

void recognizerSelfTest(float gainDb) {
    if (gSelfPos) {
        printf("SELFTEST уже йде\n");
        return;
    }
    if (!mapSelfTest()) return;

    gSelfGain = powf(10.0f, gainDb / 20.0f);
    printf("SELFTEST %.1f с, підсилення %+.1f дБ\n", gSelfTotal / (float)MIC_RATE_HZ, gainDb);
    gSelfPos = 1;
}

void recognizerPrintStatus(void) {
    printf("слово активації: %s\n", gEngine == WAKE_MICROWW ? "«Клавдія» (microWakeWord)" : gWnName ? gWnName : "-");
    printf("мікрофон: rms %.1f dBFS, пік %.1f, DC %.1f, обрізано %.2f%%\n",
           micLevelDbfs(), micPeakDbfs(), micDcDbfs(), micClipRatio() * 100);
}
