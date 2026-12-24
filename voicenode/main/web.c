// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "web.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "cJSON.h"

#include "alarm.h"
#include "assistant.h"
#include "config.h"
#include "ctrl.h"
#include "display.h"
#include "fwupdate.h"
#include "led.h"
#include "net.h"
#include "notes.h"
#include "remind.h"
#include "see.h"
#include "speaker.h"
#include "stt.h"
#include "talk.h"
#include "tts.h"
#include "wakelog.h"
#include "mic.h"
#include "news.h"

static const char *TAG = "web";

#define SESSION_S   (30 * 60)   // сесія після входу
#define BODY_MAX    512
#define JSON_MAX    8192        // тіло /api/save (перелік «що бачить» — до ~100 елементів)

// Сторінка — одна (www/index.html, вшита у прошивку): вкладки, тексти українською й англійською;
// дані — JSON з /api/state, зміни — /api/save, /api/quick, /api/notes, /api/sys
extern const char kIndexStart[] asm("_binary_index_html_start");
extern const char kIndexEnd[]   asm("_binary_index_html_end");

// Одна сесія — пристрій налаштовує одна людина
static char gSid[33];
static int64_t gSidUntil;

// ---------------------------------------------------------------- допоміжне

// Значення поля з тіла application/x-www-form-urlencoded (з розкодуванням %XX і «+»)
static bool formField(const char *body, const char *name, char *out, size_t size) {
    size_t nlen = strlen(name);
    const char *p = body;

    while (p && *p) {
        if (!strncmp(p, name, nlen) && p[nlen] == '=') {
            p += nlen + 1;
            size_t o = 0;
            while (*p && *p != '&' && o + 1 < size) {
                if (*p == '+') { out[o++] = ' '; p++; }
                else if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
                    char hex[3] = { p[1], p[2], 0 };
                    out[o++] = (char)strtol(hex, NULL, 16);
                    p += 3;
                } else out[o++] = *p++;
            }
            out[o] = 0;
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    out[0] = 0;
    return false;
}

static esp_err_t readBody(httpd_req_t *req, char *buf, size_t size) {
    if (req->content_len >= size) return ESP_ERR_INVALID_SIZE;

    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r <= 0) return ESP_FAIL;
        got += r;
    }
    buf[got] = 0;
    return ESP_OK;
}

static bool sessionValid(httpd_req_t *req) {
    if (!gSid[0] || esp_timer_get_time() > gSidUntil) return false;

    char cookie[128];
    if (httpd_req_get_hdr_value_str(req, "Cookie", cookie, sizeof(cookie)) != ESP_OK) return false;

    const char *p = strstr(cookie, "sid=");
    if (!p) return false;
    p += 4;

    // порівняння без раннього виходу
    uint8_t diff = strlen(p) < 32 ? 1 : 0;
    for (int i = 0; i < 32 && p[i]; i++) diff |= p[i] ^ gSid[i];
    return diff == 0;
}

static esp_err_t redirect(httpd_req_t *req, const char *to) {
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Location", to);
    return httpd_resp_send(req, NULL, 0);
}

// Відповіді API — короткі коди англійською; тексти людині сторінка бере зі свого словника (uk/en)
static esp_err_t reply(httpd_req_t *req, const char *status, const char *code) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    return httpd_resp_sendstr(req, code);
}

static esp_err_t denied(httpd_req_t *req) {
    return reply(req, "401 Unauthorized", "login");
}

// Тіло запиту JSON (PSRAM) → cJSON; NULL — задовге або не JSON
static cJSON *readJson(httpd_req_t *req) {
    char *body = heap_caps_malloc(JSON_MAX, MALLOC_CAP_SPIRAM);
    cJSON *j = NULL;
    if (body && readBody(req, body, JSON_MAX) == ESP_OK) j = cJSON_Parse(body);
    free(body);
    return j;
}

static const char *jStr(const cJSON *o, const char *name) {
    return cJSON_GetStringValue(cJSON_GetObjectItem(o, name));
}

// Ціле в межах; false — поля немає або воно не число
static bool jInt(const cJSON *o, const char *name, int lo, int hi, int *out) {
    const cJSON *it = cJSON_GetObjectItem(o, name);
    if (!cJSON_IsNumber(it)) return false;
    int v = it->valueint;
    *out = v < lo ? lo : v > hi ? hi : v;
    return true;
}

// Ключ без зайвих пробілів з буфера обміну
static char *trimKey(char *k) {
    while (*k == ' ') k++;
    for (char *e = k + strlen(k); e > k && (e[-1] == ' ' || e[-1] == '\r' || e[-1] == '\n'); ) *--e = 0;
    return k;
}

// ---------------------------------------------------------------- сторінка

static esp_err_t onRoot(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, kIndexStart, kIndexEnd - kIndexStart - 1);   // без нуля EMBED_TXTFILES
}

// Старі адреси (/see, /notes) — на вкладки сторінки
static esp_err_t onOldPage(httpd_req_t *req) {
    return redirect(req, strstr(req->uri, "notes") ? "/#notes" : "/#see");
}

// ---------------------------------------------------------------- стан для сторінки (/api/state)

static void addNote(void *ctx, uint32_t id, int64_t at, const char *text) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", id);
    cJSON_AddNumberToObject(o, "at", (double)at);
    cJSON_AddStringToObject(o, "text", text);
    cJSON_AddItemToArray(ctx, o);
}

static void addRemind(void *ctx, uint32_t id, int64_t at, bool fired, const char *text) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "id", id);
    cJSON_AddNumberToObject(o, "at", (double)at);
    cJSON_AddBoolToObject(o, "fired", fired);
    cJSON_AddStringToObject(o, "text", text);
    cJSON_AddItemToArray(ctx, o);
}

static void addSee(void *ctx, uint32_t key, const char *ctlName, const char *label, const char *kind) {
    char k[12];
    snprintf(k, sizeof(k), "%08lx", (unsigned long)key);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "k", k);
    cJSON_AddStringToObject(o, "c", ctlName);
    cJSON_AddStringToObject(o, "l", label);
    cJSON_AddStringToObject(o, "t", kind);
    cJSON_AddNumberToObject(o, "v", seeLevel(key));
    cJSON_AddItemToArray(ctx, o);
}

static void addAlert(void *ctx, const char *label) {
    cJSON_AddItemToArray(ctx, cJSON_CreateString(label));
}

static void addTalk(void *ctx, int64_t at, const char *q, const char *a) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "at", (double)at);
    cJSON_AddStringToObject(o, "q", q);
    cJSON_AddStringToObject(o, "a", a);
    cJSON_AddItemToArray(ctx, o);
}

// Останні 4 символи ключа — щоб відрізнити, який задано; сам ключ сторінка не бачить
static void addKeyTail(cJSON *o, const char *name, bool have, char *key) {
    size_t n = have ? strlen(key) : 0;
    cJSON_AddStringToObject(o, name, n > 4 ? key + n - 4 : have ? "…" : "");
    memset(key, 0, NET_KEY_MAX);
}

static esp_err_t onState(httpd_req_t *req) {
    if (!sessionValid(req)) return denied(req);
    cJSON *r = cJSON_CreateObject();
    if (!r) return reply(req, "500 Internal Server Error", "nomem");

    cJSON_AddStringToObject(r, "ver", esp_app_get_description()->version);
    cJSON_AddNumberToObject(r, "now", (double)time(NULL));

    // Wi-Fi
    NetStatus st;
    netGetStatus(&st);
    char ssid[NET_SSID_MAX], key[NET_KEY_MAX];
    netGetSsid(ssid, sizeof(ssid));
    cJSON *w = cJSON_AddObjectToObject(r, "wifi");
    cJSON_AddStringToObject(w, "ssid", ssid);
    cJSON_AddBoolToObject(w, "ok", st.staConnected);
    cJSON_AddStringToObject(w, "ip", st.staConnected ? st.ip : "");
    cJSON_AddNumberToObject(w, "rssi", st.rssi);
    cJSON_AddStringToObject(w, "ap", st.apActive ? st.apSsid : "");
    cJSON_AddBoolToObject(w, "pass", netHasPassword());

    cJSON *k = cJSON_AddObjectToObject(r, "keys");
    addKeyTail(k, "groq", netGetApiKey(key, sizeof(key)), key);
    addKeyTail(k, "google", netGetGoogleKey(key, sizeof(key)), key);

    cJSON_AddBoolToObject(r, "ctrlOk", ctrlOnline());
    cJSON_AddNumberToObject(r, "fbUntil", (double)assistantFallbackUntil());
    int64_t cu;
    int ns = 23, ne = 8;
    ctrlLocalTime(&cu, &ns, &ne);
    cJSON_AddNumberToObject(r, "nightFrom", ns);
    cJSON_AddNumberToObject(r, "nightTo", ne);
    cJSON_AddBoolToObject(r, "night", displayIsNight());
    cJSON_AddNumberToObject(r, "bright", displayBrightCurrent());
    cJSON_AddBoolToObject(r, "lamp", ledNightOn());

    // Налаштування
    cJSON *c = cJSON_AddObjectToObject(r, "cfg");
    cJSON *al = cJSON_AddArrayToObject(r, "alarms");
    VoiceConfig *v = configLock();
    cJSON_AddStringToObject(c, "voice", v->ttsVoice);
    cJSON_AddBoolToObject(c, "en", v->replyEn);
    cJSON_AddBoolToObject(c, "tts", v->tts);
    cJSON_AddNumberToObject(c, "vol", v->volume);
    cJSON_AddNumberToObject(c, "bday", v->brightDay);
    cJSON_AddNumberToObject(c, "bnight", v->brightNight);
    cJSON_AddStringToObject(c, "ctrl", v->ctrlUrl);
    cJSON_AddBoolToObject(c, "act", v->ctrlActions);
    cJSON_AddStringToObject(c, "model", v->llmModel);
    cJSON_AddStringToObject(c, "fb", v->llmFallback);
    cJSON_AddStringToObject(c, "llm", v->llmUrl);
    cJSON_AddStringToObject(c, "stt", v->sttModel);
    cJSON_AddNumberToObject(c, "thr", v->microThr);
    cJSON_AddNumberToObject(c, "avol", v->alarmVolume);
    cJSON_AddBoolToObject(c, "abrief", v->alarmBrief);
    cJSON_AddBoolToObject(c, "ubeep", v->unsureBeep);
    cJSON_AddBoolToObject(c, "rspk", v->spkRemote);
    cJSON_AddBoolToObject(c, "aown", v->alertsOwn);
    cJSON_AddBoolToObject(c, "fwk", v->fwKeep);
    cJSON_AddNumberToObject(c, "style", v->style);
    cJSON_AddNumberToObject(c, "sfreq", v->styleFreq);
    cJSON_AddStringToObject(c, "news", v->newsUrls);
    cJSON_AddNumberToObject(c, "nmin", v->newsMin);
    cJSON_AddStringToObject(c, "ntop", v->newsTopics);
    cJSON_AddBoolToObject(c, "nbrief", v->newsBrief);
    for (int i = 0; i < ALARM_MAX; i++) {
        const AlarmCfg *a = &v->alarms[i];
        if (!a->used) continue;
        cJSON *o = cJSON_CreateObject();
        char t[8];
        snprintf(t, sizeof(t), "%02d:%02d", a->hour, a->min);
        cJSON_AddStringToObject(o, "t", t);
        cJSON *d = cJSON_AddArrayToObject(o, "d");
        for (int wd = 0; wd < 7; wd++) if (a->days & (1 << wd)) cJSON_AddItemToArray(d, cJSON_CreateNumber(wd));
        cJSON_AddBoolToObject(o, "on", !a->off);
        cJSON_AddItemToArray(al, o);
    }
    configUnlock(false);
    cJSON_AddBoolToObject(c, "wx", seeWeather());
    cJSON_AddNumberToObject(r, "nextAlarm", (double)alarmNext());
    char route[96];
    spkRouteInfo(route, sizeof(route));
    cJSON_AddStringToObject(r, "spkOut", route);

    notesList(addNote, cJSON_AddArrayToObject(r, "notes"));
    remindList(addRemind, cJSON_AddArrayToObject(r, "rem"));
    ctrlSeeList(addSee, cJSON_AddArrayToObject(r, "see"));
    ctrlAlertList(addAlert, cJSON_AddArrayToObject(r, "alerts"));
    talkList(addTalk, cJSON_AddArrayToObject(r, "talk"));
    NewsStatus nst;
    newsGetStatus(&nst);
    cJSON *nw = cJSON_AddObjectToObject(r, "news");
    cJSON_AddNumberToObject(nw, "n", nst.count);
    cJSON_AddNumberToObject(nw, "at", (double)nst.fetched);
    cJSON_AddStringToObject(nw, "err", nst.error);

    cJSON *sys = cJSON_AddObjectToObject(r, "sys");
    cJSON_AddNumberToObject(sys, "fw", wakelogCount());
    cJSON_AddNumberToObject(sys, "fwMax", WAKELOG_MAX);
    cJSON_AddNumberToObject(sys, "up", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddNumberToObject(sys, "psram", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(sys, "ram", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    // найбільший суцільний блок і мінімум за весь час — чи спадає внутрішня пам'ять за години (1.2.18)
    cJSON_AddNumberToObject(sys, "ramBlk", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(sys, "ramMin", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));

    char *s = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    if (!s) return reply(req, "500 Internal Server Error", "nomem");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(req, s);
    free(s);
    return e;
}

// ---------------------------------------------------------------- збереження налаштувань (/api/save)

// Лише змінені поля (сторінка шле різницю). Відповідь: ok | wifi (Wi-Fi змінено — перепідключення) | код помилки
static esp_err_t onSave(httpd_req_t *req) {
    if (!sessionValid(req)) return denied(req);
    cJSON *j = readJson(req);
    if (!j) return reply(req, "400 Bad Request", "bad");

    // Перевірка адрес і моделі — до будь-яких змін
    const char *ctrl = jStr(j, "ctrl"), *llm = jStr(j, "llm"), *model = jStr(j, "model");
    if ((ctrl && strncmp(ctrl, "http", 4)) || (llm && strncmp(llm, "http", 4)) || (model && !model[0])) {
        cJSON_Delete(j);
        return reply(req, "400 Bad Request", "voicebad");
    }

    bool newVoice = false, wifi = false, fail = false;
    int vol = -1;
    const cJSON *it;
    VoiceConfig *c = configLock();
    const char *s;
    if ((s = jStr(j, "voice")) && s[0] && strlen(s) < sizeof(c->ttsVoice)) {
        newVoice = strcmp(s, c->ttsVoice) != 0;
        strcpy(c->ttsVoice, s);
    }
    if (cJSON_IsBool(it = cJSON_GetObjectItem(j, "en"))) c->replyEn = cJSON_IsTrue(it);
    if (cJSON_IsBool(it = cJSON_GetObjectItem(j, "tts"))) c->tts = cJSON_IsTrue(it);
    if (cJSON_IsBool(it = cJSON_GetObjectItem(j, "act"))) c->ctrlActions = cJSON_IsTrue(it);
    if (cJSON_IsBool(it = cJSON_GetObjectItem(j, "abrief"))) c->alarmBrief = cJSON_IsTrue(it);
    if (cJSON_IsBool(it = cJSON_GetObjectItem(j, "ubeep"))) c->unsureBeep = cJSON_IsTrue(it);
    if (cJSON_IsBool(it = cJSON_GetObjectItem(j, "rspk"))) c->spkRemote = cJSON_IsTrue(it);
    if (cJSON_IsBool(it = cJSON_GetObjectItem(j, "aown"))) c->alertsOwn = cJSON_IsTrue(it);
    if (cJSON_IsBool(it = cJSON_GetObjectItem(j, "fwk"))) c->fwKeep = cJSON_IsTrue(it);
    if (cJSON_IsNumber(it = cJSON_GetObjectItem(j, "style")) && it->valueint >= 0 && it->valueint <= 2)
        c->style = (uint8_t)it->valueint;
    if (cJSON_IsNumber(it = cJSON_GetObjectItem(j, "sfreq")) && it->valueint >= 0 && it->valueint <= 2)
        c->styleFreq = (uint8_t)it->valueint;
    if (cJSON_IsBool(it = cJSON_GetObjectItem(j, "nbrief"))) c->newsBrief = cJSON_IsTrue(it);
    jInt(j, "nmin", 15, 1440, &c->newsMin);
    if ((s = jStr(j, "news")) && strlen(s) < sizeof(c->newsUrls)) strcpy(c->newsUrls, s);
    if ((s = jStr(j, "ntop")) && strlen(s) < sizeof(c->newsTopics)) strcpy(c->newsTopics, s[0] ? s : NEWS_TOPICS_DEF);
    if (jInt(j, "vol", 0, 100, &c->volume)) vol = c->volume;
    jInt(j, "bday", 0, 100, &c->brightDay);
    jInt(j, "bnight", 0, 100, &c->brightNight);
    jInt(j, "avol", 5, 100, &c->alarmVolume);
    if (cJSON_IsNumber(it = cJSON_GetObjectItem(j, "thr")) && it->valuedouble >= 0.5 && it->valuedouble <= 0.999)
        c->microThr = (float)it->valuedouble;
    if (ctrl && strlen(ctrl) < sizeof(c->ctrlUrl)) {
        strcpy(c->ctrlUrl, ctrl);
        // «/» у кінці адреси контролера заважає склеювати шляхи
        for (size_t n = strlen(c->ctrlUrl); n > 0 && c->ctrlUrl[n - 1] == '/'; ) c->ctrlUrl[--n] = 0;
    }
    if (llm && strlen(llm) < sizeof(c->llmUrl)) strcpy(c->llmUrl, llm);
    if (model && strlen(model) < sizeof(c->llmModel)) strcpy(c->llmModel, model);
    if ((s = jStr(j, "fb")) && strlen(s) < sizeof(c->llmFallback)) strcpy(c->llmFallback, s);
    if ((s = jStr(j, "stt")) && s[0] && strlen(s) < sizeof(c->sttModel)) strcpy(c->sttModel, s);

    // Будильники — увесь перелік: [{"t":"07:30","d":[1,2,3,4,5],"on":true}]
    if (cJSON_IsArray(it = cJSON_GetObjectItem(j, "alarms"))) {
        time_t now = time(NULL);
        memset(c->alarms, 0, sizeof(c->alarms));
        int n = 0;
        const cJSON *a;
        cJSON_ArrayForEach(a, it) {
            const char *t = jStr(a, "t");
            int h, m;
            if (n >= ALARM_MAX || !t || sscanf(t, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) continue;
            AlarmCfg *al = &c->alarms[n++];
            al->used = true;
            al->hour = h;
            al->min = m;
            al->off = cJSON_IsFalse(cJSON_GetObjectItem(a, "on"));
            al->last = now;   // момент, що вже минув, не дзвонить одразу
            const cJSON *d;
            cJSON_ArrayForEach(d, cJSON_GetObjectItem(a, "d"))
                if (cJSON_IsNumber(d) && d->valueint >= 0 && d->valueint <= 6) al->days |= 1 << d->valueint;
        }
    }
    configUnlock(true);
    if (vol >= 0) spkSetVolume(vol);
    if (newVoice) ttsReset();
    if (configSave() != ESP_OK) fail = true;

    // Що бачить Клавдія — увесь перелік: {"wx":true,"see":{"0a1b2c3d":2,…}}
    const cJSON *see = cJSON_GetObjectItem(j, "see");
    it = cJSON_GetObjectItem(j, "wx");
    if (cJSON_IsObject(see) || cJSON_IsBool(it)) {
        seeBegin(cJSON_IsBool(it) ? cJSON_IsTrue(it) : seeWeather());
        const cJSON *e;
        cJSON_ArrayForEach(e, see) {
            unsigned long key;
            if (cJSON_IsNumber(e) && e->valueint >= 0 && e->valueint <= 2 && sscanf(e->string, "%8lx", &key) == 1)
                seeSet((uint32_t)key, (SeeLevel)e->valueint);
        }
        if (seeCommit() != ESP_OK) fail = true;
    }

    // Ключі й Wi-Fi: порожнє не змінює
    char *sec = heap_caps_calloc(1, NET_KEY_MAX + NET_PASS_MAX, MALLOC_CAP_INTERNAL);
    if (sec) {
        if ((s = jStr(j, "key")) && s[0]) {
            strlcpy(sec, s, NET_KEY_MAX);
            if (netSaveApiKey(trimKey(sec)) != ESP_OK) fail = true;
        }
        if ((s = jStr(j, "gkey")) && s[0]) {
            strlcpy(sec, s, NET_KEY_MAX);
            if (netSaveGoogleKey(trimKey(sec)) == ESP_OK) ttsReset();
            else fail = true;
        }
        const char *ssid = jStr(j, "ssid"), *pass = jStr(j, "pass");
        if ((ssid && ssid[0]) || (pass && pass[0])) {
            if (netSaveWifi(ssid, pass) == ESP_OK) wifi = true;
            else fail = true;
        }
        memset(sec, 0, NET_KEY_MAX + NET_PASS_MAX);
        free(sec);
    } else fail = true;
    // секрети з тіла запиту — стерти
    static const char *const kSecret[] = { "key", "gkey", "pass" };
    for (size_t i = 0; i < sizeof(kSecret) / sizeof(kSecret[0]); i++) {
        char *p = cJSON_GetStringValue(cJSON_GetObjectItem(j, kSecret[i]));
        if (p) memset(p, 0, strlen(p));
    }
    cJSON_Delete(j);

    ESP_LOGI(TAG, "сторінка: налаштування збережено%s", fail ? " (не все)" : "");
    if (fail) return reply(req, "500 Internal Server Error", "err");
    return reply(req, "200 OK", wifi ? "wifi" : "ok");
}

// ---------------------------------------------------------------- швидкі дії (/api/quick)

// {"vol":60} | {"bright":40} | {"lamp":"off|white|warm|red"} | {"say":"текст"}
static esp_err_t onQuick(httpd_req_t *req) {
    if (!sessionValid(req)) return denied(req);
    cJSON *j = readJson(req);
    if (!j) return reply(req, "400 Bad Request", "bad");
    const char *code = "ok";
    int v;
    const char *s;
    if (jInt(j, "vol", 0, 100, &v)) {
        VoiceConfig *c = configLock();
        c->volume = v;
        configUnlock(true);
        spkSetVolume(v);
        if (configSave() != ESP_OK) code = "err";
    } else if (jInt(j, "bright", 0, 100, &v)) {
        displayBrightNow(v);
    } else if ((s = jStr(j, "lamp"))) {
        static const struct { const char *name; uint8_t r, g, b; } kLamp[] = {
            { "white", 255, 255, 255 }, { "warm", 255, 140, 40 }, { "red", 255, 0, 0 },
        };
        if (!strcmp(s, "off")) ledNightOff();
        else {
            code = "bad";
            for (size_t i = 0; i < sizeof(kLamp) / sizeof(kLamp[0]); i++)
                if (!strcmp(s, kLamp[i].name))
                    code = ledNight(kLamp[i].r, kLamp[i].g, kLamp[i].b, 60, 600) ? "ok" : "noled";
        }
    } else if ((s = jStr(j, "say")) && s[0]) {
        if (!sttSay(s)) code = "busy";
    } else code = "bad";
    cJSON_Delete(j);
    return reply(req, strcmp(code, "ok") ? "400 Bad Request" : "200 OK", code);
}

// ---------------------------------------------------------------- система (/api/sys)

// {"op":"fwclear"} | {"op":"restart"} | {"op":"pin","p1":"…","p2":"…"}
static esp_err_t onSys(httpd_req_t *req) {
    if (!sessionValid(req)) return denied(req);
    cJSON *j = readJson(req);
    if (!j) return reply(req, "400 Bad Request", "bad");
    const char *op = jStr(j, "op"), *code = "ok";
    if (op && !strcmp(op, "fwclear")) wakelogClear();
    else if (op && !strcmp(op, "restart")) {
        ESP_LOGI(TAG, "перезапуск зі сторінки");
        fwRestartSoon();
    } else if (op && !strcmp(op, "pin")) {
        const char *p1 = jStr(j, "p1"), *p2 = jStr(j, "p2");
        if (!p1 || !p2 || strcmp(p1, p2) || netSetPin(p1) != ESP_OK) code = "pinbad";
    } else code = "bad";
    cJSON_Delete(j);
    return reply(req, strcmp(code, "ok") ? "400 Bad Request" : "200 OK", code);
}

// ---------------------------------------------------------------- хибні спрацювання (1.2.16)
// Перелік, звук (WAV) і видалення — для сторінки й для сервера збору, що щогодини забирає записи.
// Сервер не входить на сторінку (сесія одна — він викидав би людину): PIN у заголовку X-Pin,
// та сама перевірка й те саме блокування після невдалих спроб, що й у входу.

static bool fwAuthed(httpd_req_t *req) {
    if (sessionValid(req)) return true;
    char pin[24];
    if (httpd_req_get_hdr_value_str(req, "X-Pin", pin, sizeof(pin)) != ESP_OK) return false;
    int lock = 0;
    bool ok = netCheckPin(pin, &lock) == PIN_OK;
    memset(pin, 0, sizeof(pin));
    return ok;
}

static int queryInt(httpd_req_t *req, const char *key, int def) {
    char q[64], v[16];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return def;
    if (httpd_query_key_value(q, key, v, sizeof(v)) != ESP_OK) return def;
    return atoi(v);
}

static void fwItem(void *ctx, int n, const char *when, float prob, const char *why, const char *text, long bytes) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "n", n);
    cJSON_AddStringToObject(o, "when", when);
    cJSON_AddNumberToObject(o, "p", prob);
    cJSON_AddStringToObject(o, "why", why);
    cJSON_AddStringToObject(o, "text", text);
    cJSON_AddNumberToObject(o, "ms", bytes / 2 * 1000 / MIC_RATE_HZ);
    cJSON_AddItemToArray((cJSON *)ctx, o);
}

static esp_err_t onFwList(httpd_req_t *req) {
    if (!fwAuthed(req)) return denied(req);
    cJSON *root = cJSON_CreateObject(), *arr = cJSON_AddArrayToObject(root, "items");
    wakelogEach(fwItem, arr);
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) return reply(req, "500 Internal Server Error", "mem");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_sendstr(req, out);
    free(out);
    return e;
}

static void le16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void le32(uint8_t *p, uint32_t v) { le16(p, v); le16(p + 2, v >> 16); }

static esp_err_t onFwWav(httpd_req_t *req) {
    if (!fwAuthed(req)) return denied(req);
    int n = queryInt(req, "n", -1);
    long bytes = 0;
    FILE *f = wakelogOpenRaw(n, &bytes);
    if (!f) return reply(req, "404 Not Found", "nofw");
    // Буфер — на стеку (внутрішня пам'ять): флеш у PSRAM читається через тимчасовий буфер у внутрішній
    // пам'яті, а за кілька годин роботи його вже не виділити — fread давав 0, і йшов порожній WAV (1.2.18)
    uint8_t buf[512];
    size_t got = fread(buf, 1, sizeof(buf), f);
    if (got == 0 && bytes > 0) {
        ESP_LOGW(TAG, "запис №%d не прочитано (внутр. %u, блок %u)", n,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        fclose(f);
        return reply(req, "503 Service Unavailable", "fwread");
    }
    uint8_t h[44];
    memcpy(h, "RIFF", 4); le32(h + 4, 36 + bytes); memcpy(h + 8, "WAVEfmt ", 8);
    le32(h + 16, 16); le16(h + 20, 1); le16(h + 22, 1); le32(h + 24, MIC_RATE_HZ);
    le32(h + 28, MIC_RATE_HZ * 2); le16(h + 32, 2); le16(h + 34, 16);
    memcpy(h + 36, "data", 4); le32(h + 40, bytes);
    httpd_resp_set_type(req, "audio/wav");
    char disp[64];
    snprintf(disp, sizeof(disp), "inline; filename=\"fw_%d.wav\"", n);
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_send_chunk(req, (const char *)h, sizeof(h));
    long sent = 0;
    while (e == ESP_OK && got > 0) {
        e = httpd_resp_send_chunk(req, (const char *)buf, got);
        sent += got;
        got = fread(buf, 1, sizeof(buf), f);
    }
    fclose(f);
    if (e == ESP_OK && sent < bytes) {   // обірвалось посередині — закрити з'єднання без кінця відповіді
        ESP_LOGW(TAG, "запис №%d прочитано не весь: %ld з %ld", n, sent, bytes);
        return ESP_FAIL;
    }
    if (e == ESP_OK) e = httpd_resp_send_chunk(req, NULL, 0);
    return e;
}

static esp_err_t onFwDel(httpd_req_t *req) {
    if (!fwAuthed(req)) return denied(req);
    int n = queryInt(req, "n", -1);
    return wakelogDelete(n) ? reply(req, "200 OK", "ok") : reply(req, "404 Not Found", "nofw");
}

// ---------------------------------------------------------------- оновлення прошивки

// Тіло запиту — сам образ. Обробник іде в задачі httpd (стек у внутрішній пам'яті) — запис flash можна
static esp_err_t onOta(httpd_req_t *req) {
    if (!sessionValid(req)) return denied(req);
    esp_err_t err = fwOtaBegin(req->content_len);
    if (err != ESP_OK)
        return reply(req, "400 Bad Request", err == ESP_ERR_INVALID_STATE ? "otabusy" :
                                             err == ESP_ERR_NOT_FOUND ? "otanopart" : "otasize");

    char *buf = heap_caps_malloc(2048, MALLOC_CAP_SPIRAM);
    size_t left = req->content_len;
    const char *fail = buf ? NULL : "nomem";
    while (!fail && left > 0) {
        int r = httpd_req_recv(req, buf, left < 2048 ? left : 2048);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) { fail = "otaconn"; break; }
        err = fwOtaWrite(buf, r);
        if (err != ESP_OK) fail = err == ESP_ERR_OTA_VALIDATE_FAILED ? "otaforeign" : "otaflash";
        left -= r;
    }
    free(buf);
    if (fail) {
        fwOtaAbort();
        return reply(req, "400 Bad Request", fail);
    }
    if (fwOtaEnd() != ESP_OK) return reply(req, "400 Bad Request", "otabroken");
    reply(req, "200 OK", "ok");
    fwRestartSoon();
    return ESP_OK;
}

// ---------------------------------------------------------------- пам'ятки й нагадування (/api/notes)

#define NOTES_BODY_MAX 1536

// op=add&text=… | op=edit&id=…&text=… | op=del&ids=1,2 | op=rdel&id=…
static esp_err_t onNotesOp(httpd_req_t *req) {
    if (!sessionValid(req)) return denied(req);
    char *body = heap_caps_malloc(NOTES_BODY_MAX * 2, MALLOC_CAP_SPIRAM);
    if (!body || readBody(req, body, NOTES_BODY_MAX) != ESP_OK) {
        free(body);
        return reply(req, "400 Bad Request", "bad");
    }
    char *val = body + NOTES_BODY_MAX, op[8], num[16];
    formField(body, "op", op, sizeof(op));
    formField(body, "id", num, sizeof(num));
    uint32_t id = (uint32_t)strtoul(num, NULL, 10);
    const char *fail = NULL;
    if (!strcmp(op, "add")) {
        formField(body, "text", val, NOTES_BODY_MAX);
        if (!notesAdd(val, NULL)) fail = "notefull";
    } else if (!strcmp(op, "edit")) {
        formField(body, "text", val, NOTES_BODY_MAX);
        if (!notesEdit(id, val)) fail = "notegone";
    } else if (!strcmp(op, "del")) {
        formField(body, "ids", val, NOTES_BODY_MAX);
        uint32_t ids[NOTES_MAX];
        int n = 0;
        for (char *p = val; *p && n < NOTES_MAX; ) {
            ids[n++] = (uint32_t)strtoul(p, &p, 10);
            while (*p == ',') p++;
        }
        if (!n || !notesDelete(ids, n)) fail = "notenone";
    } else if (!strcmp(op, "rdel")) {
        if (!remindDelete(id)) fail = "remgone";
    } else fail = "bad";
    free(body);
    return fail ? reply(req, "400 Bad Request", fail) : reply(req, "200 OK", "ok");
}

// ---------------------------------------------------------------- вхід

static esp_err_t onLogin(httpd_req_t *req) {
    char body[BODY_MAX], pin[24];
    if (readBody(req, body, sizeof(body)) != ESP_OK) return redirect(req, "/?m=err");
    formField(body, "pin", pin, sizeof(pin));

    int lock = 0;
    PinResult r = netCheckPin(pin, &lock);
    memset(pin, 0, sizeof(pin));
    memset(body, 0, sizeof(body));

    if (r == PIN_LOCKED) return redirect(req, "/?m=locked");
    if (r != PIN_OK) return redirect(req, "/?m=bad");

    uint8_t rnd[16];
    esp_fill_random(rnd, sizeof(rnd));
    for (int i = 0; i < 16; i++) sprintf(gSid + 2 * i, "%02x", rnd[i]);
    gSidUntil = esp_timer_get_time() + (int64_t)SESSION_S * 1000000;

    char cookie[96];
    snprintf(cookie, sizeof(cookie), "sid=%s; Path=/; HttpOnly; SameSite=Strict; Max-Age=%d", gSid, SESSION_S);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    ESP_LOGI(TAG, "вхід на сторінку");
    return redirect(req, "/");
}

static esp_err_t onLogout(httpd_req_t *req) {
    gSid[0] = 0;
    httpd_resp_set_hdr(req, "Set-Cookie", "sid=; Path=/; Max-Age=0");
    return redirect(req, "/");
}

// Сказати текст уголос (кнопка ▶ на сторінці застосунку контролера: перевірити, як Клавдія озвучить тривогу).
// Без PIN, як /api/* контролера в домашній мережі; текст — до 200 символів, не частіше разу на 3 с.
#define SAY_BODY_MAX 1600
static esp_err_t onSay(httpd_req_t *req) {
    static int64_t last;
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    char *body = heap_caps_malloc(SAY_BODY_MAX, MALLOC_CAP_SPIRAM);
    char *text = heap_caps_malloc(SAY_BODY_MAX, MALLOC_CAP_SPIRAM);
    const char *st = "400 Bad Request";
    if (body && text && readBody(req, body, SAY_BODY_MAX) == ESP_OK && formField(body, "text", text, SAY_BODY_MAX)) {
        // емодзі на початку («⚠ Мережа…») — геть; обрізати до ~200 літер, не розриваючи UTF-8
        const char *t = text;
        while (*t && (unsigned char)*t >= 0x80 && !((unsigned char)*t == 0xD0 || (unsigned char)*t == 0xD1)) t++;
        while (*t == ' ') t++;
        size_t n = strlen(t);
        if (n > 400) {
            n = 400;
            while (n && ((unsigned char)t[n] & 0xC0) == 0x80) n--;
        }
        memmove(text, t, n);
        text[n] = 0;
        int64_t now = esp_timer_get_time();
        if (!text[0]) st = "400 Bad Request";
        else if (now - last < 3000000LL || !sttRemind(text)) st = "503 Service Unavailable";
        else {
            last = now;
            st = "200 OK";
            ESP_LOGI(TAG, "сказати на прохання сторінки: «%s»", text);
        }
    }
    free(body);
    free(text);
    httpd_resp_set_status(req, st);
    return httpd_resp_sendstr(req, st);
}

esp_err_t webStart(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 16;
    cfg.stack_size = 6 * 1024;
    cfg.lru_purge_enable = true;

    httpd_handle_t srv;
    esp_err_t err = httpd_start(&srv, &cfg);
    if (err != ESP_OK) return err;

    const httpd_uri_t uris[] = {
        { .uri = "/",           .method = HTTP_GET,  .handler = onRoot },
        { .uri = "/see",        .method = HTTP_GET,  .handler = onOldPage },
        { .uri = "/notes",      .method = HTTP_GET,  .handler = onOldPage },
        { .uri = "/login",      .method = HTTP_POST, .handler = onLogin },
        { .uri = "/logout",     .method = HTTP_POST, .handler = onLogout },
        { .uri = "/ota",        .method = HTTP_POST, .handler = onOta },
        { .uri = "/say",        .method = HTTP_POST, .handler = onSay },
        { .uri = "/api/state",  .method = HTTP_GET,  .handler = onState },
        { .uri = "/api/save",   .method = HTTP_POST, .handler = onSave },
        { .uri = "/api/quick",  .method = HTTP_POST, .handler = onQuick },
        { .uri = "/api/sys",    .method = HTTP_POST, .handler = onSys },
        { .uri = "/api/notes",  .method = HTTP_POST, .handler = onNotesOp },
        { .uri = "/api/fw",     .method = HTTP_GET,  .handler = onFwList },
        { .uri = "/api/fw/wav", .method = HTTP_GET,  .handler = onFwWav },
        { .uri = "/api/fw/del", .method = HTTP_POST, .handler = onFwDel },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++)
        httpd_register_uri_handler(srv, &uris[i]);

    return ESP_OK;
}
