// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "stt.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "cJSON.h"

#include "talk.h"
#include "assistant.h"
#include "alarm.h"
#include "config.h"
#include "ctrl.h"
#include "https.h"
#include "led.h"
#include "mic.h"
#include "speaker.h"
#include "tts.h"
#include "wakelog.h"

static const char *TAG = "stt";

#define STT_RATE_PER_MIN  10      // захист від циклів: не більше запитів на хвилину
#define STT_PROMPT_MAX    450     // байт підказки (Whisper бере до 224 токенів — кирилиця ~2 Б/токен)
#define STT_PAD_MS        250     // звуку до першої й після останньої мови
#define BOUNDARY          "----voicenodeBoundary7MA4YWxk"

// Біти сповіщення задачі
#define EV_PREPARE        (1u << 0)   // WAKE — заздалегідь відкрити TLS, поки людина говорить
#define EV_SEND           (1u << 1)   // фраза готова
#define EV_ASK            (1u << 2)   // текст з консолі — одразу до ШІ
#define EV_SAY            (1u << 3)   // текст з консолі — лише озвучити
#define EV_REMIND         (1u << 4)   // нагадування — сигнал і фраза гучністю будильника
#define EV_SAYREST        (1u << 5)   // текст з консолі — озвучити окремою TTS-моделлю (say -r)

static char gAsk[STT_TEXT_MAX];

static int16_t *gBuf;             // фраза, PSRAM
static size_t gLen;               // відліків
static size_t gFirst, gLast;      // межі мови у gBuf (відліки)
static volatile bool gRec;        // іде запис
static volatile bool gBusy;       // запис чекає на відправку / відправляється
static bool gSpeech;              // у фразі вже почалась мова (відрізок ≥ STT_MIN_RUN_MS)
static int gSilenceMs, gElapsedMs, gRunMs, gSpeechMs;
static int gSpeechEndMs;           // gElapsedMs останнього кадру мови
static bool gFollow;              // поточний запис — продовження (повторного вже не буде)
static bool gPre;                 // на початку gBuf — передзапис (звук до WAKE)
static bool gTail;                // мова скінчилась одразу після WAKE — чекаємо продовження довше
static volatile bool gFollowReq;  // після сигналу «не почула» — слухати ще раз без слова активації
static TaskHandle_t gTask;

static int64_t gSent[STT_RATE_PER_MIN];   // час останніх запитів (кільце)
static int gSentPos;

// ---------------------------------------------------------------- запис

bool sttRecording(void) {
    return gRec;
}

bool sttBusy(void) {
    return gBusy;
}

static bool recStart(bool followUp) {
    VoiceConfig *c = configLock();
    bool on = c->stt;
    configUnlock(false);

    if (!on || !gBuf) return false;
    if (gBusy) {
        printf("STT попередній запит ще йде — фразу не записую\n");
        return false;
    }

    gLen = gFirst = gLast = 0;
    gSpeech = false;
    gSilenceMs = gElapsedMs = gRunMs = gSpeechMs = gSpeechEndMs = 0;
    gFollow = followUp;
    gPre = gTail = false;
    gRec = true;
    gBusy = true;
    // TLS, стан контролера й сесію озвучення відкриває задача stt, поки людина говорить
    xTaskNotify(gTask, EV_PREPARE, eSetBits);
    if (followUp) printf("STT слухаю далі без слова активації (%d с)\n", STT_FOLLOW_MS / 1000);
    return true;
}

static char gFwWhy[STT_TEXT_MAX];   // чому перша спроба після WAKE не дала команди (для wakelog)

bool sttRecStart(void) {
    gFwWhy[0] = 0;
    gFollowReq = false;
    return recStart(false);
}

bool sttRecStartFollowUp(void) {
    return recStart(true);
}

static void append(const int16_t *pcm, size_t n);

void sttRecPreroll(const int16_t *pcm, size_t samples) {
    if (!gRec || gLen) return;
    append(pcm, samples);
    gPre = true;
}

bool sttTakeFollowUp(void) {
    if (!gFollowReq || gBusy) return false;
    gFollowReq = false;
    return true;
}

// Команди немає: після WAKE — ще одна спроба без слова активації; якщо й вона без команди —
// спрацювання підозріле, його звук іде в wakelog (для дотренування). Була команда — wakelogDrop
static void noCommand(const char *why, const char *text) {
    if (!gFollow) {
        snprintf(gFwWhy, sizeof(gFwWhy), "%s: %s", why, text ? text : "");
        gFollowReq = true;
    } else if (strstr(gFwWhy, "лавді") || strstr(gFwWhy, "ЛАВДІ") || strstr(gFwWhy, "laudi") || strstr(gFwWhy, "LAUDI")) {
        // Whisper чув саме «Клавдію» — спрацювання справжнє, лише команду не розібрано: це не
        // негатив для дотренування
        printf("FW не зберігаю — у фразі було слово активації\n");
        wakelogDrop();
    } else {
        wakelogCommit(gFwWhy[0] ? gFwWhy : why, text);
    }
}

// Не почула — сигнал і (лише після звичайного WAKE) ще одна спроба без слова активації.
// Здебільшого це хибне спрацювання на різкий звук: дзенькання дратувало, тож сигнал — лише за
// налаштуванням (unsureBeep, типово вимкнено); світлодіод і запис у wakelog лишаються завжди
static void notHeard(const char *why, const char *text) {
    ledSet(LED_ERR);
    bool beep = configLock()->unsureBeep;
    configUnlock(false);
    if (beep) spkBeep(SPK_BEEP_UNSURE);
    noCommand(why, text);
}

static void append(const int16_t *pcm, size_t n) {
    size_t room = STT_MAX_SEC * MIC_RATE_HZ - gLen;
    if (n > room) n = room;
    memcpy(gBuf + gLen, pcm, n * sizeof(int16_t));
    gLen += n;
}

bool sttRecFrame(const int16_t *pcm, size_t samples, bool speech,
                 const int16_t *vadCache, size_t cacheSamples) {
    if (!gRec) return false;

    int frameMs = (int)(samples * 1000 / MIC_RATE_HZ);
    gElapsedMs += frameMs;

    // Хвіст «Hi ESP» відразу після WAKE мовою не вважаємо
    if (gElapsedMs <= STT_SKIP_MS) speech = false;

    size_t before = gLen;
    // Мова одразу після WAKE — продовження передзапису: фраза від його початку (обрізаний VAD-ом
    // початок у передзаписі вже є)
    bool join = gPre && gElapsedMs <= STT_PRE_JOIN_MS;
    if (speech && !gSpeech && gRunMs == 0 && !join && vadCache && cacheSamples) append(vadCache, cacheSamples);
    append(pcm, samples);

    if (speech) {
        if (gRunMs == 0 && !gSpeech) gFirst = join ? 0 : before;   // можливий початок фрази
        gRunMs += frameMs;
        gSpeechMs += frameMs;
        gSilenceMs = 0;
        gLast = gLen;
        gSpeechEndMs = gElapsedMs;
        // Мова вже звучить у момент WAKE — фраза почалась (вона в передзаписі): при швидкій мові
        // «Клавдія котра година» слово спрацьовує наприкінці, після WAKE лишається 0,2–0,3 с — менше за
        // STT_MIN_RUN_MS, і передзапис з усією командою відкидався («мови не було»)
        if (gRunMs >= STT_MIN_RUN_MS || join) { gSpeech = true; gTail = false; }
    } else {
        gRunMs = 0;
        if (gSpeech) {
            gSilenceMs += frameMs;
            // Мова з передзапису, що скінчилась одразу після WAKE, — це хвіст самої «Клавдії», а не
            // команда: інакше природна пауза після слова завершувала фразу, Whisper чув лише
            // «Клавдія», і ШІ відповідало «Слухаю». Чекаємо команду далі (передзапис відкинеться)
            // Але при швидкій мові («Клавдія котра година» без паузи) слово активації спрацьовує вже
            // посеред фрази, і «хвіст» — це кінець самої команди: відкидати його не можна (команда
            // губилась, «мови не було»). Тому фразу не скидаємо, а лише чекаємо довше (STT_TAIL_WAIT_MS):
            // продовжили — одна фраза з паузою; ні — надсилаємо, що є (Whisper чує всю фразу з передзапису)
            if (gPre && !gTail && gSpeechEndMs <= STT_WAKE_TAIL_MS && gSilenceMs >= STT_TAIL_GAP_MS) gTail = true;
        }
        // До початку мови тиша не потрібна: лишаємо останні 0,5 с, інакше довге очікування
        // (до STT_NO_SPEECH_MS) з'їдало б буфер фрази (STT_MAX_SEC)
        else if (gLen > MIC_RATE_HZ && !join) {
            gPre = false;
            size_t keep = MIC_RATE_HZ / 2;
            memmove(gBuf, gBuf + gLen - keep, keep * sizeof(int16_t));
            gLen = keep;
        }
    }

    bool full = gLen >= STT_MAX_SEC * MIC_RATE_HZ;
    bool ended = gSpeech && gSilenceMs >= (gTail ? STT_TAIL_WAIT_MS : STT_END_SILENCE_MS);
    bool none = !gSpeech && gElapsedMs >= (gFollow ? STT_FOLLOW_MS : STT_NO_SPEECH_MS);

    if (!full && !ended && !none) return true;

    gRec = false;
    // З передзаписом мови більше, ніж пораховано після WAKE: у ньому вже «Клавдія» і початок команди
    if (none || (gSpeechMs < STT_MIN_SPEECH_MS && !gPre)) {
        printf("STT мови після активації не було (%d мс)\n", gSpeechMs);
        gBusy = false;
        notHeard("тиша", "");
    } else {
        ledSet(LED_THINK);
        xTaskNotify(gTask, EV_SEND, eSetBits);
    }
    return false;
}

// ---------------------------------------------------------------- запит

static bool rateAllowed(void) {
    int64_t now = esp_timer_get_time();
    int64_t oldest = gSent[gSentPos];   // найстаріший із STT_RATE_PER_MIN останніх
    if (oldest && now - oldest < 60LL * 1000000) return false;
    gSent[gSentPos] = now;
    gSentPos = (gSentPos + 1) % STT_RATE_PER_MIN;
    return true;
}

static void wavHeader(uint8_t *h, uint32_t samples) {
    uint32_t data = samples * 2, rate = MIC_RATE_HZ, byteRate = MIC_RATE_HZ * 2;
    memcpy(h, "RIFF", 4);
    uint32_t riff = 36 + data;            memcpy(h + 4, &riff, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    uint32_t fmtLen = 16;                 memcpy(h + 16, &fmtLen, 4);
    uint16_t pcm = 1, ch = 1;             memcpy(h + 20, &pcm, 2); memcpy(h + 22, &ch, 2);
    memcpy(h + 24, &rate, 4);             memcpy(h + 28, &byteRate, 4);
    uint16_t align = 2, bits = 16;        memcpy(h + 32, &align, 2); memcpy(h + 34, &bits, 2);
    memcpy(h + 36, "data", 4);            memcpy(h + 40, &data, 4);
}

static int formPart(char *out, size_t size, const char *name, const char *value) {
    return snprintf(out, size, "--" BOUNDARY "\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n%s\r\n",
                    name, value);
}

// Whisper на тиші й шумі «дописує» типові фрази із субтитрів відео
static bool isHallucination(const char *t) {
    static const char *const kBad[] = {
        "Дякую за перегляд", "Дякуємо за перегляд", "Субтитр", "Підписуйтесь", "Підписуйтеся",
        "Продовження далі", "Редактор субтитрів", "Спасибо за просмотр", "Thank you for watching",
    };
    // Короткі — лише як уся фраза: на шумі й клацанні Whisper найчастіше «чує» «Дякую!»
    static const char *const kShort[] = {
        "Дякую", "Дякую вам", "Дякую за увагу", "Спасибі", "Спасибо", "Будь ласка", "Ну", "Угу", "Ага",
        "Хм", "До побачення", "До зустрічі", "Thank you", "Bye",
    };
    if (!t[0]) return true;
    for (size_t i = 0; i < sizeof(kBad) / sizeof(kBad[0]); i++)
        if (strstr(t, kBad[i])) return true;
    char w[64];
    size_t n = 0;
    for (const char *p = t; *p && n + 1 < sizeof(w); p++)
        if (!strchr(" .,!?…", *p)) w[n++] = *p;
        else if (*p == ' ' && n && w[n - 1] != ' ') w[n++] = ' ';
    while (n && w[n - 1] == ' ') n--;
    w[n] = 0;
    for (size_t i = 0; i < sizeof(kShort) / sizeof(kShort[0]); i++) {
        char k[48];
        size_t m = 0;
        for (const char *p = kShort[i]; *p && m + 1 < sizeof(k); p++) k[m++] = *p;
        k[m] = 0;
        if (!strcasecmp(w, k)) return true;
    }
    return false;
}

// На нерозбірливому звуці Whisper інколи повертає саму підказку — перелік назв застосунків
// («Зарядка машини 2 кВт, Зарядка мітки, Дрова в котлі, …»), і ШІ виконувало це як команду.
// Ознака: щонайменше два відрізки фрази (між комами) дослівно є в підказці
static bool isPromptEcho(const char *t) {
    char *hint = malloc(STT_PROMPT_MAX);
    if (!hint) return false;
    ctrlWhisperHint(hint, STT_PROMPT_MAX);
    int hits = 0;
    const char *p = t;
    while (*p) {
        while (*p == ' ') p++;
        size_t len = strcspn(p, ",.?!");   // лише ASCII: байти «…» трапляються всередині кирилиці
        char seg[96];
        size_t n = len < sizeof(seg) - 1 ? len : sizeof(seg) - 1;
        memcpy(seg, p, n);
        while (n && seg[n - 1] == ' ') n--;
        seg[n] = 0;
        if (n >= 4 && strstr(hint, seg)) hits++;
        p += len;
        while (*p && strchr(",.?!", *p)) p++;
    }
    free(hint);
    return hits >= 2;
}

// Тіло multipart: поля, WAV-заголовок, звук шматками, кінцева межа
typedef struct {
    const char *head;
    size_t headLen;
    size_t from, samples;
} PhraseBody;

static bool writePhrase(void *ctx) {
    PhraseBody *b = ctx;
    static const char tail[] = "\r\n--" BOUNDARY "--\r\n";
    uint8_t wav[44];
    wavHeader(wav, b->samples);
    bool ok = httpsWrite(b->head, b->headLen) && httpsWrite(wav, sizeof(wav));
    for (size_t off = 0; ok && off < b->samples * 2; off += 4096) {
        size_t len = b->samples * 2 - off < 4096 ? b->samples * 2 - off : 4096;
        ok = httpsWrite((const uint8_t *)(gBuf + b->from) + off, len);
    }
    return ok && httpsWrite(tail, sizeof(tail) - 1);
}

// Надіслати фразу: 1 — text отримано, 0 — помилка (мережа, ліміт), -1 — відкинуто як вигадку Whisper
static int sendPhrase(char *text, size_t textSize) {
    char url[CFG_URL_MAX], model[CFG_MODEL_MAX];
    VoiceConfig *c = configLock();
    strlcpy(url, c->sttUrl, sizeof(url));
    strlcpy(model, c->sttModel, sizeof(model));
    configUnlock(false);

    if (!rateAllowed()) {
        printf("STT більше %d запитів за хвилину — фразу пропущено\n", STT_RATE_PER_MIN);
        return 0;
    }

    // Лише мова з невеликим запасом: тиша до й після — зайві байти й секунди
    size_t pad = STT_PAD_MS * MIC_RATE_HZ / 1000;
    size_t from = gFirst > pad ? gFirst - pad : 0;
    size_t to = gLast + pad < gLen ? gLast + pad : gLen;
    printf("STT буфер %u мс, надсилаю %u–%u мс (передзапис %s, хвіст %s)\n",
           (unsigned)(gLen * 1000 / MIC_RATE_HZ), (unsigned)(from * 1000 / MIC_RATE_HZ),
           (unsigned)(to * 1000 / MIC_RATE_HZ), gPre ? "так" : "ні", gTail ? "так" : "ні");

    // Підказка — назви застосунків контролера, щоб Whisper писав їх правильно
    // Службові частини multipart — ~600 Б; підказка — окремо (STT_PROMPT_MAX)
    const int cap = STT_PROMPT_MAX + 1024;
    char *prompt = malloc(STT_PROMPT_MAX);
    char *head = malloc(cap);
    if (!prompt || !head) { free(prompt); free(head); return 0; }
    ctrlWhisperHint(prompt, STT_PROMPT_MAX);

    // snprintf повертає потрібну, а не записану довжину — без перевірки n вийде за буфер
    int n = 0;
#define PART(...) do { if (n < cap) n += __VA_ARGS__; } while (0)
    PART(formPart(head + n, cap - n, "model", model));
    // Відповіді англійською — і розпізнавання англійською: з «uk» Whisper калічив англійські фрази, а українську
    // фразу з «en» він перекладає англійською — ШІ розуміє обидві
    PART(formPart(head + n, cap - n, "language", cfgReplyEn() ? "en" : "uk"));
    PART(formPart(head + n, cap - n, "response_format", "json"));
    PART(formPart(head + n, cap - n, "temperature", "0"));
    PART(formPart(head + n, cap - n, "prompt", prompt));
    PART(snprintf(head + n, cap - n,
                  "--" BOUNDARY "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"phrase.wav\"\r\n"
                  "Content-Type: audio/wav\r\n\r\n"));
#undef PART
    free(prompt);
    if (n >= cap) {
        printf("STT частини запиту не вмістились у %d Б\n", cap);
        free(head);
        return 0;
    }

    PhraseBody body = { head, (size_t)n, from, to - from };
    size_t total = n + 44 + body.samples * 2 + strlen("\r\n--" BOUNDARY "--\r\n");

    char *resp = NULL;
    HttpsMeta meta;
    bool conn = httpsPost(url, "multipart/form-data; boundary=" BOUNDARY, total, writePhrase, &body, 2048, &resp, &meta);
    free(head);

    if (!conn) {
        printf("STT немає з'єднання (ключ, мережа чи адреса %s)\n", url);
        return 0;
    }

    float audio = body.samples / (float)MIC_RATE_HZ;
    bool got = false, discarded = false;

    if (meta.status == 200) {
        cJSON *root = cJSON_Parse(resp);
        cJSON *t = root ? cJSON_GetObjectItem(root, "text") : NULL;
        const char *s = cJSON_IsString(t) ? t->valuestring : "";
        while (*s == ' ') s++;   // текст Whisper починається з пробілу
        if (isPromptEcho(s)) {
            printf("STT відкинуто — Whisper повторив підказку: \"%.120s\"\n", s);
            strlcpy(text, s, textSize);
            discarded = true;
        } else if (isHallucination(s)) {
            printf("STT відкинуто — схоже на вигадку Whisper на тиші: \"%s\"\n", s);
            strlcpy(text, s, textSize);
            discarded = true;
        } else {
            printf("STT \"%s\" (%.1f с звуку, відповідь %.1f с%s)\n", s, audio, meta.seconds,
                   meta.reused ? ", з'єднання вже було" : "");
            strlcpy(text, s, textSize);
            got = true;
        }
        cJSON_Delete(root);
    } else if (meta.status == 401) {
        printf("STT ключ не прийнято (401) — перевірте на веб-сторінці\n");
    } else if (meta.status == 429) {
        printf("STT ліміт вичерпано (429), повторити через %s с\n", meta.retryAfter[0] ? meta.retryAfter : "?");
    } else {
        printf("STT помилка %d: %.200s\n", meta.status, resp ? resp : "");
    }
    free(resp);
    return got ? 1 : discarded ? -1 : 0;
}

// Фраза → ШІ → дії → озвучена відповідь; світлодіод і сигнал — за результатом
static void respond(const char *text) {
    char reply[STT_REPLY_MAX];
    bool listen = false;
    bool ok = assistantHandle(text, reply, sizeof(reply), &listen);
    talkAdd(text, reply);
    bool spoken = reply[0] && ttsSay(reply);
    ledSet(ok ? LED_OK : LED_ERR);
    // Голосу немає (вимкнено, немає ключа чи мережі) — хоча б сигнал; увімкнений нічник — сам собі відповідь
    if (!spoken && !(ok && !reply[0] && ledNightOn())) spkBeep(ok ? SPK_BEEP_WAKE : SPK_BEEP_ERROR);
    // Фраза без команди («Клавдія… е-е») — ШІ просить договорити: слухаємо далі без слова активації
    if (ok && listen) noCommand("без команди", text);
    else if (ok) wakelogDrop();
}

static void sttTask(void *arg) {
    char text[STT_TEXT_MAX];
    for (;;) {
        uint32_t ev = 0;
        xTaskNotifyWait(0, UINT32_MAX, &ev, portMAX_DELAY);

        // Поки людина говорить — TLS-рукостискання (~1 с), щоб не чекати його після фрази
        if ((ev & EV_PREPARE) && !(ev & EV_SEND)) {
            ctrlRefresh();   // стан контролера — поки людина говорить
            ttsPrepare();    // і сесію озвучення
            char url[CFG_URL_MAX];
            VoiceConfig *c = configLock();
            strlcpy(url, c->sttUrl, sizeof(url));
            configUnlock(false);
            httpsPrepare(url);
        }

        if (ev & EV_SEND) {
            int r = sendPhrase(text, sizeof(text));
            if (r > 0) respond(text);
            else if (r < 0) notHeard("вигадка", text);   // вигадка Whisper — як тиша
            else {
                ledSet(LED_ERR);
                spkBeep(SPK_BEEP_ERROR);
            }
            gBusy = false;
        }

        if (ev & EV_ASK) {
            strlcpy(text, gAsk, sizeof(text));
            printf("ASK «%s»\n", text);
            ctrlRefresh();
            ttsPrepare();
            ledSet(LED_THINK);
            respond(text);
            gBusy = false;
        }

        if (ev & EV_SAY) {
            printf("SAY «%s»\n", gAsk);
            ledSet(LED_THINK);
            ledSet(ttsSay(gAsk) ? LED_OK : LED_ERR);
            gBusy = false;
        }

        if (ev & EV_REMIND) {
            printf("НАГАДУВАННЯ звучить «%s»\n", gAsk);
            int vol = alarmVolumeCfg();
            alarmChime(vol);
            if (!ttsSayAt(gAsk, vol)) printf("НАГАДУВАННЯ озвучити не вдалось — лише сигнал і дисплей\n");
            VoiceConfig *c = configLock();
            int v = c->volume;
            configUnlock(false);
            spkSetVolume(v);
            gBusy = false;
        }

        if (ev & EV_SAYREST) {
            printf("SAY -r «%s»\n", gAsk);
            VoiceConfig *c = configLock();
            int v = c->volume;
            configUnlock(false);
            ledSet(ttsSayAt(gAsk, v) ? LED_OK : LED_ERR);
            gBusy = false;
        }
    }
}

static bool post(const char *text, uint32_t ev) {
    if (!gTask || gBusy) return false;
    gBusy = true;
    strlcpy(gAsk, text, sizeof(gAsk));
    xTaskNotify(gTask, ev, eSetBits);
    return true;
}

bool sttAsk(const char *text) {
    return post(text, EV_ASK);
}

bool sttSay(const char *text) {
    return post(text, EV_SAY);
}

bool sttSayRest(const char *text) {
    return post(text, EV_SAYREST);
}

bool sttRemind(const char *text) {
    return post(text, EV_REMIND);
}

esp_err_t sttInit(void) {
    gBuf = heap_caps_malloc(STT_MAX_SEC * MIC_RATE_HZ * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (!gBuf) return ESP_ERR_NO_MEM;

    // TLS, розбір відповіді ШІ й запити до контролера — у цій задачі; стек у PSRAM (внутрішньої
    // пам'яті обмаль), mbedTLS теж бере пам'ять із PSRAM
    if (xTaskCreatePinnedToCoreWithCaps(sttTask, "stt", 16 * 1024, NULL, 3, &gTask, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;

    ESP_LOGI(TAG, "готово");
    return ESP_OK;
}

