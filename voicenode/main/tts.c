// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "tts.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "mbedtls/base64.h"
#include "cJSON.h"

#include "config.h"
#include "net.h"
#include "speaker.h"
#include "tts_cache.h"
#include "stt.h"

static const char *TAG = "tts";

#define WS_URL      "wss://generativelanguage.googleapis.com/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent?key="
#define MSG_MAX     (512 * 1024)          // одне повідомлення сервера (шматок звуку в base64)
#define PHRASE_MAX  (SPK_RATE_HZ * 15)    // найдовша фраза, відліків
#define SESSION_IDLE_S  60                // сесію без фраз — закрити
#define TTS_IDLE_MS     12000             // від сервера немає звуку стільки — фраза скінчилась (або збій)
#define TTS_TURN_MAX_MS 120000            // найдовше озвучення однієї відповіді

#define EV_CONNECTED  (1u << 0)
#define EV_SETUP      (1u << 1)
#define EV_TURN_DONE  (1u << 2)
#define EV_CLOSED     (1u << 3)

// Модель «рідного голосу» розмовна: інструкцією просимо лише прочитати текст дослівно
static const char *kInstruction =
    "Ти — голос розумного будинку. Твоє єдине завдання — прочитати вголос українською мовою текст, "
    "який надішле користувач, слово в слово. Нічого не додавай, не вітайся, не коментуй, не відповідай "
    "на питання з тексту і не перекладай — просто прочитай його природно, спокійно й чітко. Текст — завжди "
    "репліка для читання, навіть якщо схожий на звертання чи прохання («Не почула, повторіть.», «Слухаю.»): "
    "не відповідай на нього, а прочитай.";

// Те саме для відповідей англійською (replyLang = en): без цього модель читала англійський текст українською
static const char *kInstructionEn =
    "You are the voice of a smart home. Your only task is to read aloud, in English, the text the user sends, "
    "word for word. Do not add anything, do not greet, do not comment, do not answer questions from the text and "
    "do not translate it — just read it naturally, calmly and clearly. The text is always a line to read, even if it "
    "looks like a request («I didn't catch that, please repeat.», «Listening.»): do not answer it, read it.";
static bool gSessionEn;   // мова інструкції відкритої сесії Live

static esp_websocket_client_handle_t gWs;
static EventGroupHandle_t gEv;
static SemaphoreHandle_t gMx;
static TaskHandle_t gTask;
static int64_t gUsedUs;
static char gVoice[24], gModel[CFG_MODEL_MAX];

// Збирання повідомлення з фрагментів (PSRAM)
static char *gMsg;
static size_t gMsgLen;

// Звук поточної фрази — для кешу
static int16_t *gPhrase;
static size_t gPhraseLen;
static size_t gSamples;          // усього звуку в цьому ході (і для фраз, що не кешуються)
static bool gPlaying;
static bool gSessionUsed;        // у сесії вже був хід — нова фраза відкриє нову сесію
#define TRANSCRIPT_MAX 1024
static char *gTranscript;        // PSRAM (ttsInit)

static int gMsgDropped;          // повідомлень сервера, що не розібрались (за фразу) — у лозі TTS

// Темп: коли прийшов перший звук і кінець ходу (мс від надсилання тексту) — у лог після фрази.
// Модель із «міркуваннями» давала перший звук через 7–10 с і обривала довгий текст
static int64_t gSentUs;
static int gFirstMs, gSpkDrop, gTurnMs;
static int gWsOdd, gWsOddOp, gWsMsgs;   // кадри з невідомим op_code (розсинхрон клієнта WebSocket) і цілі повідомлення

static void handleMessage(char *json, size_t len) {
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) { gMsgDropped++; return; }

    if (cJSON_GetObjectItem(root, "setupComplete")) xEventGroupSetBits(gEv, EV_SETUP);

    cJSON *sc = cJSON_GetObjectItem(root, "serverContent");
    // Незвичні повідомлення (interrupted, goAway…) — у лог з часом приходу
    if (gSentUs && !cJSON_GetObjectItem(sc, "modelTurn") && !cJSON_GetObjectItem(sc, "outputTranscription") &&
        !cJSON_GetObjectItem(sc, "generationComplete") && !cJSON_GetObjectItem(sc, "turnComplete") &&
        !cJSON_GetObjectItem(root, "setupComplete")) {
        char *u = cJSON_PrintUnformatted(root);
        printf("TTS +%lld мс: %.300s\n", (esp_timer_get_time() - gSentUs) / 1000, u ? u : "?");
        free(u);
    }
    cJSON *part;
    cJSON_ArrayForEach(part, cJSON_GetObjectItem(cJSON_GetObjectItem(sc, "modelTurn"), "parts")) {
        cJSON *data = cJSON_GetObjectItem(cJSON_GetObjectItem(part, "inlineData"), "data");
        if (!cJSON_IsString(data)) continue;
        size_t b64 = strlen(data->valuestring), n = 0;
        uint8_t *pcm = heap_caps_malloc(b64 * 3 / 4 + 4, MALLOC_CAP_SPIRAM);
        if (!pcm) continue;
        if (mbedtls_base64_decode(pcm, b64 * 3 / 4 + 4, &n, (const uint8_t *)data->valuestring, b64) == 0 && n >= 2) {
            size_t samples = n / 2;
            if (gPlaying && !spkWrite((const int16_t *)pcm, samples)) gSpkDrop++;
            if (!gSamples) gFirstMs = (int)((esp_timer_get_time() - gSentUs) / 1000);
            gSamples += samples;
            if (gPhrase && gPhraseLen + samples <= PHRASE_MAX) {
                memcpy(gPhrase + gPhraseLen, pcm, samples * 2);
                gPhraseLen += samples;
            }
        }
        free(pcm);
    }
    cJSON *tr = cJSON_GetObjectItem(cJSON_GetObjectItem(sc, "outputTranscription"), "text");
    if (cJSON_IsString(tr)) strlcat(gTranscript, tr->valuestring, TRANSCRIPT_MAX);
    if (cJSON_IsTrue(cJSON_GetObjectItem(sc, "turnComplete"))) {
        gTurnMs = (int)((esp_timer_get_time() - gSentUs) / 1000);
        xEventGroupSetBits(gEv, EV_TURN_DONE);
    }

    cJSON *err = cJSON_GetObjectItem(root, "error");
    if (err) {
        char *s = cJSON_PrintUnformatted(err);
        printf("TTS помилка сервера: %.300s\n", s ? s : "?");
        free(s);
    }
    cJSON_Delete(root);
}

static void wsEvent(void *arg, esp_event_base_t base, int32_t id, void *ev) {
    esp_websocket_event_data_t *d = ev;
    switch (id) {
        case WEBSOCKET_EVENT_CONNECTED:
            xEventGroupSetBits(gEv, EV_CONNECTED);
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
            xEventGroupSetBits(gEv, EV_CLOSED);
            break;
        case WEBSOCKET_EVENT_DATA:
            // Сервер шле JSON текстовими або бінарними кадрами. Велике повідомлення буває розбите на
            // кілька кадрів (перший — op_code 1/2, далі продовження — op_code 0, останній — fin), а
            // кадр, більший за буфер клієнта, приходить кількома подіями (payload_offset). Раніше
            // буфер скидався на початку кожного кадру й розбір пробувався в кінці кожного кадру —
            // розбиті повідомлення пропадали цілком, і у фразі випадали слова («Нагадування… Михайлу»)
            if (d->op_code != 1 && d->op_code != 2 && d->op_code != 0 && d->op_code != 8 && d->op_code != 9 &&
                d->op_code != 10) { gWsOdd++; gWsOddOp = d->op_code; }
            if ((d->op_code != 1 && d->op_code != 2 && d->op_code != 0) || d->data_len <= 0) break;
            if (d->op_code != 0 && d->payload_offset == 0) gMsgLen = 0;   // нове повідомлення
            if (gMsgLen + d->data_len <= MSG_MAX) {
                memcpy(gMsg + gMsgLen, d->data_ptr, d->data_len);
                gMsgLen += d->data_len;
            } else {
                gMsgDropped++;
            }
            if (d->fin && d->payload_offset + d->data_len >= d->payload_len && gMsgLen) {
                gWsMsgs++;
                handleMessage(gMsg, gMsgLen);
                gMsgLen = 0;
            }
            break;
        case WEBSOCKET_EVENT_ERROR:
            printf("TTS помилка з'єднання (стан upgrade %d)\n", d ? d->error_handle.esp_ws_handshake_status_code : 0);
            break;
    }
}

static void closeSession(void) {
    if (!gWs) return;
    esp_websocket_client_close(gWs, pdMS_TO_TICKS(1000));
    esp_websocket_client_destroy(gWs);
    gWs = NULL;
}

// Під gMx. Відкрити сесію: WebSocket → setup → setupComplete
static bool openSession(void) {
    VoiceConfig *c = configLock();
    bool on = c->tts;
    strlcpy(gVoice, c->ttsVoice, sizeof(gVoice));
    strlcpy(gModel, c->ttsModel, sizeof(gModel));
    bool en = c->replyEn;
    configUnlock(false);
    if (!on) return false;

    if (gWs && !gSessionUsed && en == gSessionEn && esp_websocket_client_is_connected(gWs) &&
        esp_timer_get_time() - gUsedUs < (int64_t)SESSION_IDLE_S * 1000000) return true;
    closeSession();

    char key[NET_KEY_MAX];
    if (!netGetGoogleKey(key, sizeof(key))) {
        printf("TTS немає ключа Google AI Studio — задайте на веб-сторінці\n");
        return false;
    }
    char *url = malloc(sizeof(WS_URL) + strlen(key));
    if (!url) return false;
    strcpy(url, WS_URL);
    strcat(url, key);
    memset(key, 0, sizeof(key));

    esp_websocket_client_config_t cfg = {
        .uri = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 8192,
        .task_stack = 6 * 1024,
        .task_prio = 4,
        .network_timeout_ms = 8000,
        .disable_auto_reconnect = true,
    };
    xEventGroupClearBits(gEv, 0xFF);
    int64_t t0 = esp_timer_get_time();
    gWs = esp_websocket_client_init(&cfg);
    memset(url, 0, strlen(url));
    free(url);
    if (!gWs) return false;
    esp_websocket_register_events(gWs, WEBSOCKET_EVENT_ANY, wsEvent, NULL);
    if (esp_websocket_client_start(gWs) != ESP_OK) {
        printf("TTS не запустилось — внутрішньої пам'яті вільно %u Б, найбільший блок %u\n",
               (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
               (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        closeSession();
        return false;
    }

    EventBits_t b = xEventGroupWaitBits(gEv, EV_CONNECTED | EV_CLOSED, pdFALSE, pdFALSE, pdMS_TO_TICKS(10000));
    if (!(b & EV_CONNECTED)) {
        printf("TTS не з'єдналось з Gemini\n");
        closeSession();
        return false;
    }

    // Налаштування сесії: лише звук, голос, інструкція, текст озвученого (для перевірки)
    cJSON *root = cJSON_CreateObject();
    cJSON *setup = cJSON_AddObjectToObject(root, "setup");
    char model[CFG_MODEL_MAX + 8];
    snprintf(model, sizeof(model), "models/%s", gModel);
    cJSON_AddStringToObject(setup, "model", model);
    cJSON *gen = cJSON_AddObjectToObject(setup, "generationConfig");
    cJSON *mods = cJSON_AddArrayToObject(gen, "responseModalities");
    cJSON_AddItemToArray(mods, cJSON_CreateString("AUDIO"));
    cJSON *voice = cJSON_AddObjectToObject(cJSON_AddObjectToObject(cJSON_AddObjectToObject(gen, "speechConfig"),
                                                                   "voiceConfig"), "prebuiltVoiceConfig");
    cJSON_AddStringToObject(voice, "voiceName", gVoice);
    // Без «міркувань»: модель рідного голосу думала перед читанням (~110 токенів) — перший звук через 7–10 с,
    // а довгий текст обривався на півслові (сервер сам закінчував хід, «Післязавтра трохи хо…»)
    cJSON_AddNumberToObject(cJSON_AddObjectToObject(gen, "thinkingConfig"), "thinkingBudget", 0);
    // Без випадковості: модель інколи рано закінчувала хід («…трохи хо») і переказувала слова своїми
    cJSON_AddNumberToObject(gen, "temperature", 0);
    cJSON *si = cJSON_AddObjectToObject(setup, "systemInstruction");
    cJSON *parts = cJSON_AddArrayToObject(si, "parts");
    cJSON *p = cJSON_CreateObject();
    gSessionEn = en;
    cJSON_AddStringToObject(p, "text", en ? kInstructionEn : kInstruction);
    cJSON_AddItemToArray(parts, p);
    cJSON_AddObjectToObject(setup, "outputAudioTranscription");
    char *msg = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!msg) { closeSession(); return false; }
    esp_websocket_client_send_text(gWs, msg, strlen(msg), pdMS_TO_TICKS(3000));
    free(msg);

    b = xEventGroupWaitBits(gEv, EV_SETUP | EV_CLOSED, pdFALSE, pdFALSE, pdMS_TO_TICKS(8000));
    if (!(b & EV_SETUP)) {
        printf("TTS сесію не налаштовано (модель «%s»?)\n", gModel);
        closeSession();
        return false;
    }
    gUsedUs = esp_timer_get_time();
    gSessionUsed = false;
    ESP_LOGI(TAG, "сесія Gemini за %lld мс (%s, голос %s)", (esp_timer_get_time() - t0) / 1000, gModel, gVoice);
    return true;
}

static void ttsTask(void *arg) {
    for (;;) {
        // Сповіщення (WAKE) — відкрити сесію заздалегідь; тайм-аут — закрити ту, що простоює
        uint32_t wake = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10 * 1000));
        xSemaphoreTake(gMx, portMAX_DELAY);
        if (wake) openSession();
        else if (gWs && esp_timer_get_time() - gUsedUs >= (int64_t)SESSION_IDLE_S * 1000000) closeSession();
        xSemaphoreGive(gMx);
    }
}

void ttsPrepare(void) {
    if (gTask) xTaskNotifyGive(gTask);
}

void ttsReset(void) {
    xSemaphoreTake(gMx, portMAX_DELAY);
    closeSession();
    xSemaphoreGive(gMx);
}

static void playPcm(const int16_t *pcm, size_t samples) {
    spkBeginLong();
    spkWrite(pcm, samples);
    spkEnd();
}

static const char *plural(long n, const char *one, const char *few, const char *many);

// 1–999 словами в жіночому роді («одна», «дві» — година, хвилина, ціла, десята, тисяча)
static size_t words999(int n, char *b, size_t size) {
    static const char *const units[] = { "", "одна", "дві", "три", "чотири", "п'ять", "шість", "сім",
                                         "вісім", "дев'ять", "десять", "одинадцять", "дванадцять",
                                         "тринадцять", "чотирнадцять", "п'ятнадцять", "шістнадцять",
                                         "сімнадцять", "вісімнадцять", "дев'ятнадцять" };
    static const char *const tens[] = { "", "", "двадцять", "тридцять", "сорок", "п'ятдесят", "шістдесят",
                                        "сімдесят", "вісімдесят", "дев'яносто" };
    static const char *const hundreds[] = { "", "сто", "двісті", "триста", "чотириста", "п'ятсот", "шістсот",
                                            "сімсот", "вісімсот", "дев'ятсот" };
    const char *w[3];
    int k = 0;
    if (n / 100) w[k++] = hundreds[n / 100];
    n %= 100;
    if (n >= 20) {
        w[k++] = tens[n / 10];
        n %= 10;
    }
    if (n) w[k++] = units[n];
    size_t o = 0;
    for (int i = 0; i < k && o < size; i++) o += snprintf(b + o, size - o, i ? " %s" : "%s", w[i]);
    return o < size ? o : size - 1;
}

// Число 0–999 999 словами в жіночому роді
static const char *numWords(long n, char *buf, size_t size) {
    if (n <= 0 || n > 999999) {
        snprintf(buf, size, n == 0 ? "нуль" : "%ld", n);
        return buf;
    }
    size_t o = 0;
    buf[0] = 0;
    if (n >= 1000) {
        o += words999((int)(n / 1000), buf, size);
        if (o < size) o += snprintf(buf + o, size - o, " %s", plural(n / 1000, "тисяча", "тисячі", "тисяч"));
        if (n % 1000 && o < size) o += snprintf(buf + o, size - o, " ");
    }
    if (n % 1000 && o < size) words999((int)(n % 1000), buf + o, size - o);
    return buf;
}

static const char *plural(long n, const char *one, const char *few, const char *many) {
    if (n % 10 == 1 && n % 100 != 11) return one;
    if (n % 10 >= 2 && n % 10 <= 4 && (n % 100 < 12 || n % 100 > 14)) return few;
    return many;
}

// Час «08:15» → «вісім годин п'ятнадцять хвилин»: цифри з двокрапкою Gemini читав ненадійно —
// пропускав години («Зараз 08»), повторював хвилини
static void speakTimes(const char *in, char *out, size_t size) {
    if (cfgReplyEn()) { strlcpy(out, in, size); return; }   // англійською синтез сам читає «13:00»
    size_t n = 0;
    while (*in && n + 1 < size) {
        const char *p = in;
        int h = -1, m = -1;
        if (isdigit((unsigned char)p[0]) && (n == 0 || !isdigit((unsigned char)out[n - 1]))) {
            int len = isdigit((unsigned char)p[1]) ? 2 : 1;
            if (p[len] == ':' && isdigit((unsigned char)p[len + 1]) && isdigit((unsigned char)p[len + 2]) &&
                !isdigit((unsigned char)p[len + 3])) {
                h = atoi(p);
                m = (p[len + 1] - '0') * 10 + (p[len + 2] - '0');
                if (h > 23 || m > 59) h = -1;
                else in = p + len + 3;
            }
        }
        // Десяткові — словами: «21.1» → «двадцять одна ціла одна десята», «7.0» → «7». Крапку Gemini
        // читав як «сім точка», а «21,1 градуса» — як «двадцять одна ціла одна градуса»
        if (h < 0 && isdigit((unsigned char)p[0]) && (n == 0 || !isdigit((unsigned char)out[n - 1]))) {
            const char *q = p;
            long whole = 0;
            int intDigits = 0;
            while (isdigit((unsigned char)*q) && intDigits < 7) whole = whole * 10 + (*q++ - '0'), intDigits++;
            if ((*q == '.' || *q == ',') && isdigit((unsigned char)q[1]) && !isdigit((unsigned char)*q) &&
                intDigits < 7) {
                const char *f = q + 1;
                int frac = 0, fd = 0;
                while (isdigit((unsigned char)*f)) {
                    if (fd < 3) frac = frac * 10 + (*f - '0'), fd++;
                    f++;
                }
                // До сотих: третій знак — округлення
                if (fd == 3) frac = (frac + 5) / 10, fd = 2;
                if (frac == 100) whole++, frac = 0;
                while (fd > 0 && frac % 10 == 0) frac /= 10, fd--;   // 7.50 → 7.5, 7.0 → 7
                // Мінус перед числом: «-3.5» → «мінус три цілих п'ять десятих»
                if (n && out[n - 1] == '-' && (n == 1 || out[n - 2] == ' ' || out[n - 2] == '(')) {
                    n--;
                    n += snprintf(out + n, size - n, "мінус ");
                    if (n >= size) n = size - 1;
                }
                char iw[96], fw[64];
                if (fd == 0)
                    n += snprintf(out + n, size - n, "%ld", whole);
                else
                    n += snprintf(out + n, size - n, "%s %s %s %s", numWords(whole, iw, sizeof(iw)),
                                  plural(whole, "ціла", "цілих", "цілих"), numWords(frac, fw, sizeof(fw)),
                                  fd == 1 ? plural(frac, "десята", "десятих", "десятих")
                                          : plural(frac, "сота", "сотих", "сотих"));
                if (n >= size) n = size - 1;
                in = f;
                continue;
            }
        }
        if (h < 0) {
            out[n++] = *in++;
            continue;
        }
        char hw[32], mw[32];
        if (m == 0)
            n += snprintf(out + n, size - n, "%s %s рівно", numWords(h, hw, sizeof(hw)),
                          plural(h, "година", "години", "годин"));
        else
            n += snprintf(out + n, size - n, "%s %s %s %s", numWords(h, hw, sizeof(hw)),
                          plural(h, "година", "години", "годин"), numWords(m, mw, sizeof(mw)),
                          plural(m, "хвилина", "хвилини", "хвилин"));
        if (n >= size) n = size - 1;
    }
    out[n] = 0;
}

// Ключ кешу — голос + текст: після зміни голосу старі записи не знаходяться й поступово
// перезаписуються, а не звучать попереднім голосом. false — озвучення вимкнено
// rest — фраза окремої TTS-моделі (нагадування): свій ключ, щоб не знаходились старі записи Live,
// де бракувало слова
static bool cacheKeyOf(const char *text, char *key, size_t size, int *volume, bool rest) {
    VoiceConfig *c = configLock();
    bool on = c->tts;
    if (volume) *volume = c->volume;
    snprintf(key, size, rest ? "%s#tts|%s" : "%s|%s", c->ttsVoice, text);
    configUnlock(false);
    return on;
}

bool ttsInCache(const char *text) {
    char key[24 + STT_REPLY_MAX];
    const int16_t *pcm;
    size_t samples;
    return cacheKeyOf(text, key, sizeof(key), NULL, true) && ttsCacheFind(key, &pcm, &samples);
}

// ---------------------------------------------------------------- окрема TTS-модель (REST)

// Gemini Live віддає першу пачку звуку лише 0,96 с: що модель встигла згенерувати понад це, пропадає
// («Нагадування: Подзвонити Михайлу» звучало «Нагадування… Михайлу»). Для нагадувань затримка не
// важлива, тож їх синтезує окрема TTS-модель звичайним запитом — увесь звук однією відповіддю.
// Ключ — заголовком, не в URL (URL не має потрапити в лог із ключем)
#define REST_TTS_URL  "https://generativelanguage.googleapis.com/v1beta/models/" REST_TTS_MODEL ":generateContent"
#define REST_TTS_MODEL "gemini-2.5-flash-preview-tts"
#define REST_RESP_MAX  (1536 * 1024)   // base64 звуку до ~15 с

// PCM 24 кГц (PSRAM, звільняти free); NULL — не вдалося (причина в лозі)
static int16_t *restSynth(const char *text, size_t *samplesOut) {
    *samplesOut = 0;
    char key[96], voice[24];
    if (!netGetGoogleKey(key, sizeof(key))) { printf("TTS REST: немає ключа Google\n"); return NULL; }
    VoiceConfig *c = configLock();
    strlcpy(voice, c->ttsVoice, sizeof(voice));
    configUnlock(false);

    char *spoken = malloc(STT_REPLY_MAX * 2);
    if (!spoken) return NULL;
    speakTimes(text, spoken, STT_REPLY_MAX * 2);   // «13:00» — словами, як і в Live
    cJSON *root = cJSON_CreateObject();
    cJSON *contents = cJSON_AddArrayToObject(root, "contents");
    cJSON *ct = cJSON_CreateObject();
    cJSON *parts = cJSON_AddArrayToObject(ct, "parts");
    cJSON *p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "text", spoken);
    cJSON_AddItemToArray(parts, p);
    cJSON_AddItemToArray(contents, ct);
    cJSON *gc = cJSON_AddObjectToObject(root, "generationConfig");
    cJSON *mod = cJSON_AddArrayToObject(gc, "responseModalities");
    cJSON_AddItemToArray(mod, cJSON_CreateString("AUDIO"));
    cJSON *pv = cJSON_AddObjectToObject(cJSON_AddObjectToObject(cJSON_AddObjectToObject(gc, "speechConfig"),
                                                                "voiceConfig"), "prebuiltVoiceConfig");
    cJSON_AddStringToObject(pv, "voiceName", voice);
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    free(spoken);
    if (!body) return NULL;

    int64_t t0 = esp_timer_get_time();
    esp_http_client_config_t cfg = { .url = REST_TTS_URL, .method = HTTP_METHOD_POST, .timeout_ms = 30000,
                                     .crt_bundle_attach = esp_crt_bundle_attach, .buffer_size = 4096 };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    char *resp = NULL;
    int code = 0;
    size_t n = 0;
    if (h) {
        esp_http_client_set_header(h, "Content-Type", "application/json");
        esp_http_client_set_header(h, "x-goog-api-key", key);
        size_t bl = strlen(body);
        if (esp_http_client_open(h, bl) == ESP_OK && esp_http_client_write(h, body, bl) == (int)bl &&
            esp_http_client_fetch_headers(h) >= 0) {
            code = esp_http_client_get_status_code(h);
            size_t cap = 64 * 1024;
            resp = heap_caps_malloc(cap + 1, MALLOC_CAP_SPIRAM);
            for (int r; resp; n += r) {
                if (n == cap) {
                    if (cap >= REST_RESP_MAX) break;
                    char *bigger = heap_caps_realloc(resp, cap * 2 + 1, MALLOC_CAP_SPIRAM);
                    if (!bigger) break;
                    resp = bigger;
                    cap *= 2;
                }
                r = esp_http_client_read(h, resp + n, cap - n);
                if (r <= 0) break;
            }
            if (resp) resp[n] = 0;
        }
        esp_http_client_cleanup(h);
    }
    memset(key, 0, sizeof(key));
    free(body);

    int16_t *pcm = NULL;
    cJSON *rj = resp && code == 200 ? cJSON_ParseWithLength(resp, n) : NULL;
    cJSON *part;
    cJSON *rparts = cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(rj, "candidates"), 0),
                                                            "content"), "parts");
    cJSON_ArrayForEach(part, rparts) {
        cJSON *inl = cJSON_GetObjectItem(part, "inlineData");
        cJSON *data = cJSON_GetObjectItem(inl, "data");
        const char *mime = cJSON_GetStringValue(cJSON_GetObjectItem(inl, "mimeType"));
        if (!cJSON_IsString(data)) continue;
        if (mime && !strstr(mime, "rate=24000")) printf("TTS REST: інший формат звуку «%s»\n", mime);
        size_t b64 = strlen(data->valuestring), got = 0;
        pcm = heap_caps_malloc(b64 * 3 / 4 + 4, MALLOC_CAP_SPIRAM);
        if (pcm && mbedtls_base64_decode((uint8_t *)pcm, b64 * 3 / 4 + 4, &got, (const uint8_t *)data->valuestring, b64) == 0 &&
            got >= 2) {
            *samplesOut = got / 2;
        } else {
            free(pcm);
            pcm = NULL;
        }
        break;
    }
    if (!pcm) {
        // 200 без звуку буває на дуже коротких фразах — у лог причину (finishReason), не початок JSON
        cJSON *cand = cJSON_GetArrayItem(cJSON_GetObjectItem(rj, "candidates"), 0);
        const char *why = cJSON_GetStringValue(cJSON_GetObjectItem(cand, "finishReason"));
        if (code == 200) printf("TTS REST: відповідь без звуку (finishReason %s)\n", why ? why : "?");
        else printf("TTS REST: помилка %d: %.200s\n", code, resp ? resp : "");
    }
    else printf("TTS REST %.1f с звуку за %.1f с\n", *samplesOut / (float)SPK_RATE_HZ, (esp_timer_get_time() - t0) / 1e6f);
    cJSON_Delete(rj);
    free(resp);
    return pcm;
}

// Слова тексту (мала літера, лише літери й цифри) — для звірки з розшифровкою озвученого
static int words(const char *in, char w[][40], int max) {
    int n = 0, l = 0;
    for (const unsigned char *p = (const unsigned char *)in; ; p++) {
        unsigned c = *p;
        bool letter = c >= 0x80 || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '\'';
        if (letter && l < 38) {
            // А–Я, Є, І, Ї → мала (двобайтова UTF-8)
            if (c == 0xD0 && p[1] >= 0x90 && p[1] <= 0x9F) { w[n][l++] = 0xD0; w[n][l++] = p[1] + 0x20; p++; continue; }
            if (c == 0xD0 && p[1] >= 0xA0 && p[1] <= 0xAF) { w[n][l++] = 0xD1; w[n][l++] = p[1] - 0x20; p++; continue; }
            if (c == 0xD0 && (p[1] == 0x84 || p[1] == 0x86 || p[1] == 0x87)) { w[n][l++] = 0xD1; w[n][l++] = p[1] + 0x10; p++; continue; }
            w[n][l++] = (c >= 'A' && c <= 'Z') ? c + 32 : c;
            continue;
        }
        if (l) { w[n][l] = 0; if (++n >= max) return n; l = 0; }
        if (!c) return n;
    }
}

// Чи сказала модель те, що в тексті: ≥60 % слів тексту є в розшифровці і розшифровка не набагато
// довша. Розшифровки немає — вважаємо, що ні (у кеш не пишемо: наступного разу озвучить заново)
static bool saidSame(const char *text, const char *said) {
    // ~2,9 КБ — у PSRAM (у .bss забрали б внутрішню пам'ять)
    char (*a)[40] = heap_caps_malloc(72 * 40, MALLOC_CAP_SPIRAM), (*b)[40] = a ? a + 24 : NULL;
    if (!a) return false;
    int na = words(text, a, 24), nb = words(said, b, 48);
    int hit = 0;
    for (int i = 0; i < na; i++)
        for (int j = 0; j < nb; j++) if (!strcmp(a[i], b[j])) { hit++; break; }
    free(a);
    return na && nb && hit * 10 >= na * 6 && nb <= na * 2 + 3;
}

// volume < 0 — гучність з налаштувань; play = false — лише синтезувати в кеш; any — кешувати й
// фразу з цифрами (нагадування: текст сталий)
static bool speak(const char *text, int volume, bool play, bool any) {
    while (*text == ' ') text++;
    if (!*text) return false;

    int vol;
    char cacheKey[24 + STT_REPLY_MAX];
    if (!cacheKeyOf(text, cacheKey, sizeof(cacheKey), &vol, any)) return false;
    if (volume >= 0) vol = volume;
    if (play) spkSetVolume(vol);
    bool worthy = any || ttsCacheWorthy(text);

    // Кеш: копія в PSRAM — запис у кеш у фоні може перезаписати ці сектори під час відтворення
    const int16_t *cached;
    size_t samples;
    if (worthy && ttsCacheFind(cacheKey, &cached, &samples)) {
        if (!play) return true;
        int16_t *copy = heap_caps_malloc(samples * 2, MALLOC_CAP_SPIRAM);
        if (copy) {
            memcpy(copy, cached, samples * 2);
            printf("TTS з кешу (%.1f с)\n", samples / (float)SPK_RATE_HZ);
            playPcm(copy, samples);
            free(copy);
            return true;
        }
    }

    // Нагадування — окремою TTS-моделлю (повний звук); не вдалося — для відтворення ще Live
    if (any) {
        size_t n;
        int16_t *pcm = restSynth(text, &n);
        if (!pcm) pcm = restSynth(text, &n);   // без звуку — ще раз (модель інколи відповідає порожньо)
        if (pcm) {
            ttsCachePut(cacheKey, pcm, n);
            if (play) playPcm(pcm, n);
            free(pcm);
            return true;
        }
        if (!play) return false;
        // Запасний шлях — Live: звук може бути обрізаний, тож у кеш під звичайним ключем, а не «#tts»
        // (інакше наступного разу знайшовся б як повний)
        cacheKeyOf(text, cacheKey, sizeof(cacheKey), NULL, false);
    }

    xSemaphoreTake(gMx, portMAX_DELAY);
    int64_t t0 = esp_timer_get_time();
    bool ok = openSession();
    if (ok) {
        gPhrase = worthy ? heap_caps_malloc(PHRASE_MAX * 2, MALLOC_CAP_SPIRAM) : NULL;
        gPhraseLen = 0;
        gSamples = 0;
        gMsgDropped = 0;
        gTranscript[0] = 0;
        xEventGroupClearBits(gEv, EV_TURN_DONE);
        if (play) spkBeginLong();
        gPlaying = play;

        cJSON *root = cJSON_CreateObject();
        cJSON *cc = cJSON_AddObjectToObject(root, "clientContent");
        cJSON *turns = cJSON_AddArrayToObject(cc, "turns");
        cJSON *turn = cJSON_CreateObject();
        cJSON_AddStringToObject(turn, "role", "user");
        cJSON *parts = cJSON_AddArrayToObject(turn, "parts");
        cJSON *p = cJSON_CreateObject();
        char *spoken = malloc(STT_REPLY_MAX * 2);
        if (spoken) {
            speakTimes(text, spoken, STT_REPLY_MAX * 2);
            // «Хвіст» після останнього слова: модель Live приблизно у 2 з 5 разів закінчувала хід, не дочитавши
            // останнє слово («Післязавтра трохи хо…» — і у звуку, і в розшифровці сервера); з « …» — 0 з 7
            strlcat(spoken, " \xE2\x80\xA6", STT_REPLY_MAX * 2);
        }
        cJSON_AddStringToObject(p, "text", spoken ? spoken : text);
        free(spoken);
        cJSON_AddItemToArray(parts, p);
        cJSON_AddItemToArray(turns, turn);
        cJSON_AddBoolToObject(cc, "turnComplete", true);
        char *msg = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        gFirstMs = gSpkDrop = gTurnMs = gWsOdd = gWsMsgs = 0;
        gSentUs = esp_timer_get_time();
        if (msg) {
            esp_websocket_client_send_text(gWs, msg, strlen(msg), pdMS_TO_TICKS(3000));
            free(msg);
        }

        // Звук грає в реальному часі, тож довгий стан (30+ с) не вкладався в загальні 20 с і обривався.
        // Чекаємо, поки звук іде; кінець — хід завершено, сесію закрито, TTS_IDLE_MS без нового звуку
        // або TTS_TURN_MAX_MS загалом
        EventBits_t b = 0;
        size_t seen = 0;
        int64_t lastAudio = esp_timer_get_time();
        for (;;) {
            b = xEventGroupWaitBits(gEv, EV_TURN_DONE | EV_CLOSED, pdFALSE, pdFALSE, pdMS_TO_TICKS(500));
            if (b & (EV_TURN_DONE | EV_CLOSED)) break;
            int64_t now = esp_timer_get_time();
            if (gSamples != seen) {
                seen = gSamples;
                lastAudio = now;
            }
            if (now - lastAudio > TTS_IDLE_MS * 1000LL || now - t0 > TTS_TURN_MAX_MS * 1000LL) {
                printf("TTS немає звуку %lld мс — кінець фрази\n", (now - lastAudio) / 1000);
                break;
            }
        }
        gPlaying = false;
        if (play) spkEnd();
        ok = (b & EV_TURN_DONE) && gSamples > 0;
        gUsedUs = esp_timer_get_time();
        // Розшифровка озвученого інколи приходить уже після кінця ходу
        if (b & EV_TURN_DONE) vTaskDelay(pdMS_TO_TICKS(400));

        printf("TTS %.1f с звуку за %.1f с, %s: «%s»\n", gSamples / (float)SPK_RATE_HZ,
               (esp_timer_get_time() - t0) / 1e6f, play ? "озвучено" : "у кеш наперед", gTranscript);
        if (gMsgDropped) printf("TTS не розібрано повідомлень сервера: %d — звук неповний\n", gMsgDropped);
        printf("TTS перший звук через %d мс, кінець ходу %d мс, повідомлень %d%s\n", gFirstMs, gTurnMs, gWsMsgs,
               gSpkDrop ? ", динамік відкинув частину звуку" : "");
        if (gWsOdd) printf("TTS кадрів з невідомим op_code: %d (останній %d) — розсинхрон WebSocket, звук губився\n",
                           gWsOdd, gWsOddOp);
        // У кеш — лише якщо сказане збігається з текстом: модель розмовна й інколи відповідає на фразу
        // («Не почула, повторіть.» → «Будь ласка, надішліть текст…»), і такий звук звучав би щоразу
        bool same = saidSame(text, gTranscript);
        if (!same) printf("TTS сказано не те, що в тексті — у кеш не пишу\n");
        if (ok && same && gPhrase && !gMsgDropped) ttsCachePut(cacheKey, gPhrase, gPhraseLen);
        free(gPhrase);
        gPhrase = NULL;
        // Одна фраза — одна сесія: наступну відкриє ttsPrepare на WAKE
        gSessionUsed = true;
        closeSession();
    }
    xSemaphoreGive(gMx);
    return ok;
}

bool ttsSay(const char *text) {
    return speak(text, -1, true, false);
}

bool ttsSayAt(const char *text, int volume) {
    return speak(text, volume, true, true);
}

bool ttsRender(const char *text) {
    return speak(text, -1, false, true);
}

esp_err_t ttsInit(void) {
    gEv = xEventGroupCreate();
    gMx = xSemaphoreCreateMutex();
    gMsg = heap_caps_malloc(MSG_MAX, MALLOC_CAP_SPIRAM);
    gTranscript = heap_caps_calloc(1, TRANSCRIPT_MAX, MALLOC_CAP_SPIRAM);
    if (!gEv || !gMx || !gMsg || !gTranscript) return ESP_ERR_NO_MEM;
    if (xTaskCreatePinnedToCoreWithCaps(ttsTask, "tts", 6 * 1024, NULL, 2, &gTask, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}
