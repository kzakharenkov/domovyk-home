// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "console_cmds.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_console.h"
#include "esp_heap_caps.h"
#include "esp_system.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "config.h"
#include "assistant.h"
#include "alarm.h"
#include "remind.h"
#include "notes.h"
#include "news.h"
#include "cJSON.h"
#include "ctrl.h"
#include "mic.h"
#include "net.h"
#include "fwupdate.h"
#include "recognizer.h"
#include "speaker.h"
#include "stt.h"
#include "tts.h"
#include "tts_cache.h"
#include "wakelog.h"

#define VAL_MAX 160

// Склеює argv[from..] через пробіл — значення з кількох слів
static void joinArgs(int argc, char **argv, int from, char *out, size_t size) {
    out[0] = 0;
    for (int i = from; i < argc; i++) {
        if (i > from) strncat(out, " ", size - strlen(out) - 1);
        strncat(out, argv[i], size - strlen(out) - 1);
    }
}

static void printHelp(void) {
    printf(
        "cfg list                      — поточні налаштування\n"
        "cfg set microthr <0.5..0.999> — поріг «Клавдії» (microww), діє одразу\n"
        "cfg set wakethr <0..1>        — поріг WakeNet «Hi ESP» (0 — типовий)\n"
        "cfg set wakemode 90|95        — WakeNet звичайний / агресивний (після save і restart)\n"
        "cfg set engine microww|wakenet — «Клавдія» або «Hi ESP» (після save і restart)\n"
        "cfg set mic <8..20>           — зсув відліку мікрофона (менше — гучніше, крок 6 дБ)\n"
        "cfg set led <GPIO>|-1         — WS2812 на платі (48; v1.1 — 38), після save і restart\n"
        "cfg set stt on|off            — фразу після WAKE — у хмарне розпізнавання\n"
        "cfg set sttmodel <модель>     — whisper-large-v3 | whisper-large-v3-turbo\n"
        "cfg set stturl <URL>          — API, сумісний з OpenAI /v1/audio/transcriptions\n"
        "cfg set llmmodel <модель>     — openai/gpt-oss-20b | openai/gpt-oss-120b\n"
        "cfg set llmfallback <модель|-> — запасна, коли основна вичерпала ліміт (- — без неї)\n"
        "cfg set llmurl <URL>          — API, сумісний з OpenAI /v1/chat/completions\n"
        "cfg set ctrlurl <URL>         — головний контролер, напр. http://domovyk.local\n"
        "cfg set actions on|off        — виконувати дії на контролері (off — лише показати)\n"
        "cfg set lang uk|en            — мова відповідей (розпізнавання й інструкції ШІ — українською)\n"
        "cfg set tts on|off            — озвучувати відповіді\n"
        "cfg set ttsvoice <голос>      — голос Gemini: Kore, Aoede, Leda, Zephyr, Callirrhoe, Despina…\n"
        "cfg set ttsmodel <модель>     — gemini-2.5-flash-native-audio-preview-12-2025 | gemini-3.8-live\n"
        "cfg set volume <0..100>       — гучність динаміка\n"
        "cfg set bday|bnight <0..100>  — яскравість дисплея вдень / вночі\n"
        "cfg save | reload | reset | json\n"
        "ask <фраза>                   — фраза одразу до ШІ (латиницею: кирилицю консоль не пропускає)\n"
        "ctrl                          — що бачить ШІ: застосунки, стан, розклади\n"
        "say <текст>                   — озвучити текст (кирилиця — %%-кодуванням, як в ask)\n"
        "cache                         — кеш озвучених фраз\n"
        "cache del <фраза>             — прибрати фразу з кешу (кирилиця — %%-кодуванням)\n");
}

static bool setUrl(char *dst, size_t size, const char *val) {
    if (strncmp(val, "http", 4) || strlen(val) >= size) return false;
    strcpy(dst, val);
    size_t n = strlen(dst);
    while (n > 0 && dst[n - 1] == '/') dst[--n] = 0;
    return true;
}

static int cfgSet(int argc, char **argv) {
    if (argc < 4) { printHelp(); return 1; }

    const char *key = argv[2];
    char val[VAL_MAX];
    joinArgs(argc, argv, 3, val, sizeof(val));

    VoiceConfig *c = configLock();
    bool ok = true, newSession = false;

    if (!strcmp(key, "wakethr")) {
        float v = atof(val);
        ok = v >= 0 && v <= 0.99f;
        if (ok) c->wakeThr = v;
    } else if (!strcmp(key, "microthr")) {
        float v = atof(val);
        ok = v >= 0.5f && v <= 0.999f;
        if (ok) c->microThr = v;
    } else if (!strcmp(key, "wakemode")) {
        ok = !strcmp(val, "90") || !strcmp(val, "95");
        if (ok) {
            c->wakeMode = atoi(val);
            printf("режим WakeNet зміниться після «cfg save» і «restart»\n");
        }
    } else if (!strcmp(key, "mic")) {
        int v = atoi(val);
        ok = v >= 8 && v <= 20;
        if (ok) c->micShift = v;
    } else if (!strcmp(key, "led")) {
        int v = atoi(val);
        ok = v >= -1 && v <= 48;
        if (ok) {
            c->ledPin = v;
            printf("пін світлодіода зміниться після «cfg save» і «restart»\n");
        }
    } else if (!strcmp(key, "stt")) {
        ok = !strcmp(val, "on") || !strcmp(val, "off");
        if (ok) c->stt = !strcmp(val, "on");
    } else if (!strcmp(key, "actions")) {
        ok = !strcmp(val, "on") || !strcmp(val, "off");
        if (ok) c->ctrlActions = !strcmp(val, "on");
    } else if (!strcmp(key, "lang")) {   // мова відповідей: uk / en
        ok = !strcmp(val, "uk") || !strcmp(val, "en");
        if (ok) c->replyEn = !strcmp(val, "en");
    } else if (!strcmp(key, "tts")) {
        ok = !strcmp(val, "on") || !strcmp(val, "off");
        if (ok) c->tts = !strcmp(val, "on");
    } else if (!strcmp(key, "ttsvoice")) {
        ok = val[0] && strlen(val) < sizeof(c->ttsVoice);
        if (ok) { strcpy(c->ttsVoice, val); newSession = true; }
    } else if (!strcmp(key, "ttsmodel")) {
        ok = val[0] && strlen(val) < sizeof(c->ttsModel);
        if (ok) { strcpy(c->ttsModel, val); newSession = true; }
    } else if (!strcmp(key, "bday") || !strcmp(key, "bnight")) {
        int v = atoi(val);
        ok = val[0] && v >= 0 && v <= 100;
        if (ok) *(!strcmp(key, "bday") ? &c->brightDay : &c->brightNight) = v;
    } else if (!strcmp(key, "volume")) {
        int v = atoi(val);
        ok = v >= 0 && v <= 100;
        if (ok) { c->volume = v; spkSetVolume(v); }
    } else if (!strcmp(key, "sttmodel")) {
        ok = val[0] && strlen(val) < sizeof(c->sttModel);
        if (ok) strcpy(c->sttModel, val);
    } else if (!strcmp(key, "llmmodel")) {
        ok = val[0] && strlen(val) < sizeof(c->llmModel);
        if (ok) strcpy(c->llmModel, val);
    } else if (!strcmp(key, "llmfallback")) {
        ok = strlen(val) < sizeof(c->llmFallback);   // порожнє ("-") — без запасної
        if (ok) strcpy(c->llmFallback, strcmp(val, "-") ? val : "");
    } else if (!strcmp(key, "stturl")) {
        ok = setUrl(c->sttUrl, sizeof(c->sttUrl), val);
    } else if (!strcmp(key, "llmurl")) {
        ok = setUrl(c->llmUrl, sizeof(c->llmUrl), val);
    } else if (!strcmp(key, "ctrlurl")) {
        ok = setUrl(c->ctrlUrl, sizeof(c->ctrlUrl), val);
    } else if (!strcmp(key, "engine")) {
        ok = wakeEngineParse(val, &c->wakeEngine);
        if (ok) printf("режим активації зміниться після «cfg save» і «restart»\n");
    } else ok = false;

    configUnlock(ok);
    if (newSession) ttsReset();   // інший голос чи модель — нова сесія Gemini
    printf(ok ? "OK (у flash — після «cfg save»)\n" : "не вдалося: %s %s\n", key, val);
    return ok ? 0 : 1;
}

static int cfgMain(int argc, char **argv) {
    if (argc < 2 || !strcmp(argv[1], "help")) { printHelp(); return 0; }
    const char *sub = argv[1];

    if (!strcmp(sub, "list") || !strcmp(sub, "json")) {
        char *json = configToJson();
        if (json) { printf("%s\n", json); free(json); }
        return 0;
    }
    if (!strcmp(sub, "set")) return cfgSet(argc, argv);

    if (!strcmp(sub, "save")) {
        esp_err_t err = configSave();
        printf(err == ESP_OK ? "збережено\n" : "не збережено: %s\n", esp_err_to_name(err));
        return err == ESP_OK ? 0 : 1;
    }
    if (!strcmp(sub, "reload")) {
        esp_err_t err = configReload();
        printf(err == ESP_OK ? "перечитано\n" : "помилка: %s\n", esp_err_to_name(err));
        return err == ESP_OK ? 0 : 1;
    }
    if (!strcmp(sub, "reset")) {
        esp_err_t err = configResetDefaults();
        printf(err == ESP_OK ? "стартові налаштування відновлено і збережено\n" : "помилка: %s\n", esp_err_to_name(err));
        return err == ESP_OK ? 0 : 1;
    }

    printHelp();
    return 1;
}

// Текст з аргументів; кирилицю «тупий» термінал не пропускає — її можна передати як %D0%BF…
// (UTF-8 у %-кодуванні)
static void textArg(int argc, char **argv, char *text, size_t size) {
    // %-кодований текст утричі довший за розкодований — спершу у великий буфер, інакше кінець
    // фрази губився (і ШІ отримувало «…сього» замість «…сьогодні вночі»)
    char *raw = malloc(1024);
    if (!raw) { text[0] = 0; return; }
    joinArgs(argc, argv, 1, raw, 1024);
    size_t o = 0;
    for (const char *p = raw; *p && o + 1 < size; ) {
        unsigned hi, lo;
        if (p[0] == '%' && p[1] && p[2] && sscanf(p + 1, "%1x%1x", &hi, &lo) == 2) {
            text[o++] = (char)(hi << 4 | lo);
            p += 3;
        } else text[o++] = *p++;
    }
    text[o] = 0;
    free(raw);
}

static int askMain(int argc, char **argv) {
    // ask -s 1|2 <фраза> — з характером (гумор / турботлива) щоразу, для перевірки
    if (argc >= 3 && !strcmp(argv[1], "-s")) {
        assistantStyleTest(atoi(argv[2]));
        argc -= 2;
        argv += 2;
    }
    if (argc < 2) { printf("ask [-s 1|2] <фраза>\n"); return 1; }
    char text[STT_TEXT_MAX];
    textArg(argc, argv, text, sizeof(text));
    if (!sttAsk(text)) { printf("зайнято — попередня фраза ще обробляється\n"); return 1; }
    return 0;
}

static int sayMain(int argc, char **argv) {
    // say -r <текст> — окремою TTS-моделлю (повний звук, кеш «голос#tts|текст»; для tools/tts_wav.py)
    bool rest = argc >= 2 && !strcmp(argv[1], "-r");
    if (rest) { argc--; argv++; }
    if (argc < 2) { printf("say [-r] <текст>\n"); return 1; }
    char text[STT_TEXT_MAX];
    textArg(argc, argv, text, sizeof(text));
    if (!(rest ? sttSayRest(text) : sttSay(text))) { printf("зайнято — попередня фраза ще обробляється\n"); return 1; }
    return 0;
}

// tone [swap] [32] — діагностика динаміка: чистий тон 440 Гц
static int toneMain(int argc, char **argv) {
    bool swap = false, bits32 = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "swap")) swap = true;
        else if (!strcmp(argv[i], "32")) bits32 = true;
    }
    spkTest(swap, bits32);
    return 0;
}

// cache — список; cache del <фраза у %-кодуванні> — прибрати фразу (усі голоси)
static int cacheMain(int argc, char **argv) {
    if (argc >= 3 && !strcmp(argv[1], "del")) {
        char phrase[300];
        textArg(argc - 1, argv + 1, phrase, sizeof(phrase));
        printf("прибрано записів: %d («%s»)\n", ttsCacheForget(phrase), phrase);
        return 0;
    }
    ttsCachePrint();
    return 0;
}

// alarm — список; alarm ring — задзвонити зараз (перевірка звуку); alarm stop — вимкнути
static int alarmMain(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "ring")) { alarmRingNow(); printf("дзвонить за ~1 с\n"); return 0; }
    if (argc >= 2 && !strcmp(argv[1], "stop")) {
        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "do", "alarm_stop");
        bool handled;
        char msg[96];
        alarmAction(a, &handled, msg, sizeof(msg));
        cJSON_Delete(a);
        printf("%s\n", msg);
        return 0;
    }
    char buf[400];
    alarmDescribe(buf, sizeof(buf));
    printf("%s", buf);
    return 0;
}

// rem — нагадування (додати чи прибрати — голосом або ask)
static int remMain(int argc, char **argv) {
    remindPrint();
    return 0;
}

// notes — пам'ятки (додати чи прибрати — голосом, ask або на сторінці /notes)
static int notesMain(int argc, char **argv) {
    notesPrint();
    return 0;
}

static int newsMain(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "fetch")) {
        newsFetchNow();
        printf("новини: забираю стрічки (за кілька секунд — news)\n");
        return 0;
    }
    newsPrint();
    return 0;
}

static int ctrlMain(int argc, char **argv) {
    ctrlPrint();
    return 0;
}

static int statusMain(int argc, char **argv) {
    recognizerPrintStatus();
    printf("пам'ять: внутрішня вільно %u Б (найбільший блок %u, мінімум за роботу %u), PSRAM вільно %u Б\n",
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    return 0;
}

// ---------------------------------------------------------------- запис звуку
// rec <с>: записати мікрофон у PSRAM і передати в лог рядками «PCM <base64>» —
// на комп'ютері з них збирається WAV (еталон для selftest, перевірка мікрофона)

static void base64Line(const uint8_t *src, size_t len) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char out[4 * ((768 + 2) / 3) + 1];
    size_t o = 0;

    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = src[i] << 16;
        if (i + 1 < len) v |= src[i + 1] << 8;
        if (i + 2 < len) v |= src[i + 2];
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = i + 1 < len ? tbl[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < len ? tbl[v & 63] : '=';
    }
    out[o] = 0;
    printf("PCM %s\n", out);
}

static void recTask(void *arg) {
    size_t n = 0;
    const int16_t *pcm;
    while (!(pcm = micCaptureResult(&n))) vTaskDelay(pdMS_TO_TICKS(200));

    printf("PCM BEGIN %d %u\n", MIC_RATE_HZ, (unsigned)n);
    const uint8_t *bytes = (const uint8_t *)pcm;
    for (size_t off = 0; off < n * 2; off += 768) {
        base64Line(bytes + off, (n * 2 - off) < 768 ? (n * 2 - off) : 768);
        if ((off / 768) % 16 == 0) vTaskDelay(1);   // не душити інші задачі
    }
    printf("PCM END\n");

    micCaptureFree();
    vTaskDelete(NULL);
}

static int recMain(int argc, char **argv) {
    int sec = argc > 1 ? atoi(argv[1]) : 10;
    if (sec < 1 || sec > 240) { printf("rec 1..240 с\n"); return 1; }

    if (!micCaptureStart((size_t)sec * MIC_RATE_HZ)) {
        printf("REC не почато: немає пам'яті або запис уже йде\n");
        return 1;
    }
    printf("REC %d с\n", sec);
    xTaskCreate(recTask, "rec", 4 * 1024, NULL, 1, NULL);
    return 0;
}

// fw — підозрілі спрацювання слова активації (wakelog.c), для дотренування моделі
static int fwMain(int argc, char **argv) {
    if (argc == 1 || !strcmp(argv[1], "list")) wakelogList();
    else if (!strcmp(argv[1], "dump")) wakelogDump(argc > 2 && strcmp(argv[2], "all") ? atoi(argv[2]) : -1);
    else if (!strcmp(argv[1], "clear")) wakelogClear();
    else {
        printf("fw [list] | fw dump <n|all> | fw clear\n");
        return 1;
    }
    return 0;
}

// pin reset — новий випадковий PIN веб-сторінки (лише з фізичним доступом до USB)
static int pinMain(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "reset")) {
        netResetPin();
        return 0;
    }
    printf("pin reset — новий випадковий PIN веб-сторінки\n");
    return 1;
}

// Оновлення по повітрю: стан і розділи; «ota check» — запитати контролер зараз
static int otaMain(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "check")) fwUpdateCheckNow();
    fwUpdatePrint();
    return 0;
}

static int netMain(int argc, char **argv) {
    NetStatus st;
    char ssid[NET_SSID_MAX], key[NET_KEY_MAX];
    netGetStatus(&st);
    netGetSsid(ssid, sizeof(ssid));
    bool haveKey = netGetApiKey(key, sizeof(key));
    memset(key, 0, sizeof(key));

    printf("Wi-Fi «%s»: %s", ssid[0] ? ssid : "-", st.staConnected ? "підключено" : "не підключено");
    if (st.staConnected) printf(", IP %s, %d dBm, http://" NET_HOSTNAME ".local", st.ip, st.rssi);
    printf("\nточка доступу: %s\nAPI-ключ: %s\n",
           st.apActive ? st.apSsid : "вимкнена", haveKey ? "задано" : "не задано");
    return 0;
}

static int selftestMain(int argc, char **argv) {
    recognizerSelfTest(argc > 1 ? atof(argv[1]) : 0);
    return 0;
}

static int restartMain(int argc, char **argv) {
    esp_restart();
    return 0;
}

esp_err_t consoleStart(void) {
    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t rc = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    rc.prompt = "voice>";
    rc.max_cmdline_length = 1024;   // кирилиця в %-кодуванні (ask, say) — утричі довша

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    esp_console_dev_usb_serial_jtag_config_t usj = ESP_CONSOLE_DEV_USB_SERIAL_JTAG_CONFIG_DEFAULT();
    esp_err_t err = esp_console_new_repl_usb_serial_jtag(&usj, &rc, &repl);
#else
    esp_console_dev_uart_config_t uart = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    esp_err_t err = esp_console_new_repl_uart(&uart, &rc, &repl);
#endif
    if (err != ESP_OK) return err;

    const esp_console_cmd_t cmds[] = {
        { .command = "cfg",     .help = "налаштування вузла (cfg help)",                  .func = cfgMain },
        { .command = "ask",     .help = "фраза одразу до ШІ: ask <фраза латиницею>",     .func = askMain },
        { .command = "ctrl",    .help = "що бачить ШІ: застосунки, стан, розклади",      .func = ctrlMain },
        { .command = "say",     .help = "озвучити текст: say <текст>",                  .func = sayMain },
        { .command = "cache",   .help = "кеш озвучених фраз",                           .func = cacheMain },
        { .command = "alarm",   .help = "будильники: alarm [ring|stop]",                .func = alarmMain },
        { .command = "rem",     .help = "нагадування: список",                          .func = remMain },
        { .command = "notes",   .help = "пам'ятки: список",                             .func = notesMain },
        { .command = "news",    .help = "новини: news — свіжі з кешу, news fetch — забрати зараз", .func = newsMain },
        { .command = "tone",    .help = "тон 440 Гц: tone [swap] [32] — перевірка динаміка", .func = toneMain },
        { .command = "status",  .help = "слово активації, рівень мікрофона",              .func = statusMain },
        { .command = "restart", .help = "перезавантажити",                              .func = restartMain },
        { .command = "selftest", .help = "еталон замість мікрофона: selftest [дБ]",     .func = selftestMain },
        { .command = "rec",      .help = "записати мікрофон і передати в лог: rec <с>", .func = recMain },
        { .command = "fw",       .help = "хибні спрацювання: fw [list] | dump <n|all> | clear", .func = fwMain },
        { .command = "pin",      .help = "pin reset — новий PIN веб-сторінки",            .func = pinMain },
        { .command = "net",      .help = "стан Wi-Fi, адреса сторінки",                   .func = netMain },
        { .command = "ota",      .help = "оновлення по повітрю: ota [check]",              .func = otaMain },
    };
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++)
        esp_console_cmd_register(&cmds[i]);
    esp_console_register_help_command();

    return esp_console_start_repl(repl);
}
