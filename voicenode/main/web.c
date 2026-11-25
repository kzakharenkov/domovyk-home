// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#include "web.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"

#include "config.h"
#include "ctrl.h"
#include "esp_heap_caps.h"
#include "see.h"
#include "net.h"
#include "speaker.h"
#include "tts.h"

static const char *TAG = "web";

#define SESSION_S   (30 * 60)   // сесія після входу
#define BODY_MAX    512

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

static void sendEscaped(httpd_req_t *req, const char *s) {
    char buf[8];
    for (; *s; s++) {
        switch (*s) {
            case '<': httpd_resp_sendstr_chunk(req, "&lt;"); break;
            case '>': httpd_resp_sendstr_chunk(req, "&gt;"); break;
            case '&': httpd_resp_sendstr_chunk(req, "&amp;"); break;
            case '"': httpd_resp_sendstr_chunk(req, "&quot;"); break;
            default:  buf[0] = *s; buf[1] = 0; httpd_resp_sendstr_chunk(req, buf);
        }
    }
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

// ---------------------------------------------------------------- сторінки

static const char *kHead =
    "<!doctype html><html lang=uk><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>voicenode</title><style>"
    "body{font-family:system-ui,sans-serif;max-width:480px;margin:0 auto;padding:16px;"
    "background:#f4f5f7;color:#1d2330}"
    "@media(prefers-color-scheme:dark){body{background:#15181e;color:#e6e8ec}"
    "fieldset{background:#1e222a!important;border-color:#2c313b!important}"
    "input{background:#15181e;color:#e6e8ec;border-color:#3a404c!important}}"
    "h1{font-size:1.4em}fieldset{background:#fff;border:1px solid #dde0e5;border-radius:10px;"
    "margin:0 0 16px;padding:12px 16px}legend{font-weight:600;padding:0 4px}"
    "label{display:block;margin:10px 0 4px;font-size:.9em}"
    "input{width:100%;box-sizing:border-box;padding:9px;border:1px solid #c9cdd4;"
    "border-radius:6px;font-size:1em}button{margin-top:12px;padding:9px 18px;border:0;"
    "border-radius:6px;background:#2f6fde;color:#fff;font-size:1em}"
    ".msg{padding:10px;border-radius:6px;background:#e3f0e3;color:#1f5d24;margin-bottom:16px}"
    ".err{background:#f6e0e0;color:#8a1f1f}.muted{color:#7a818c;font-size:.85em}"
    "</style></head><body><h1>voicenode</h1>";

static void sendMessage(httpd_req_t *req) {
    char q[64], m[16];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return;
    if (httpd_query_key_value(q, "m", m, sizeof(m)) != ESP_OK) return;

    const char *text = NULL;
    bool err = false;
    if (!strcmp(m, "wifi"))        text = "Wi-Fi збережено — пристрій підключається до мережі.";
    else if (!strcmp(m, "key"))    text = "API-ключ збережено.";
    else if (!strcmp(m, "pin"))    text = "PIN змінено.";
    else if (!strcmp(m, "voice"))  text = "Налаштування голосового керування збережено.";
    else if (!strcmp(m, "see"))    text = "Збережено: що бачить Клавдія.";
    else if (!strcmp(m, "voicebad")) { text = "Не збережено: адреси мають починатися з http, модель — не порожня."; err = true; }
    else if (!strcmp(m, "pinbad")) { text = "PIN не змінено: 4–12 цифр, обидва поля однакові."; err = true; }
    else if (!strcmp(m, "bad"))    { text = "Неправильний PIN."; err = true; }
    else if (!strcmp(m, "locked")) { text = "Забагато спроб — спробуйте за хвилину."; err = true; }
    else if (!strcmp(m, "err"))    { text = "Не вдалося зберегти."; err = true; }
    if (!text) return;

    httpd_resp_sendstr_chunk(req, err ? "<div class='msg err'>" : "<div class=msg>");
    httpd_resp_sendstr_chunk(req, text);
    httpd_resp_sendstr_chunk(req, "</div>");
}

static esp_err_t sendLogin(httpd_req_t *req) {
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req, kHead);
    sendMessage(req);
    httpd_resp_sendstr_chunk(req,
        "<form method=post action=/login><fieldset><legend>Вхід</legend>"
        "<label for=pin>PIN</label><input id=pin name=pin type=password inputmode=numeric "
        "autocomplete=current-password autofocus required>"
        "<button>Увійти</button></fieldset></form>"
        "<p class=muted>PIN друкується в консоль USB під час першого старту; новий — "
        "команда «pin reset» у консолі.</p></body></html>");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t sendSettings(httpd_req_t *req) {
    NetStatus st;
    netGetStatus(&st);
    char ssid[NET_SSID_MAX], key[NET_KEY_MAX], buf[320];
    netGetSsid(ssid, sizeof(ssid));
    bool haveKey = netGetApiKey(key, sizeof(key));

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_sendstr_chunk(req, kHead);
    sendMessage(req);

    // Стан
    httpd_resp_sendstr_chunk(req, "<fieldset><legend>Стан</legend><p>");
    if (st.staConnected) {
        httpd_resp_sendstr_chunk(req, "Wi-Fi: «");
        sendEscaped(req, ssid);
        snprintf(buf, sizeof(buf), "», IP %s, сигнал %d dBm", st.ip, st.rssi);
        httpd_resp_sendstr_chunk(req, buf);
    } else {
        httpd_resp_sendstr_chunk(req, ssid[0] ? "Wi-Fi: не підключено" : "Wi-Fi: не налаштовано");
    }
    if (st.apActive) {
        httpd_resp_sendstr_chunk(req, "<br>Точка доступу: «");
        sendEscaped(req, st.apSsid);
        httpd_resp_sendstr_chunk(req, "»");
    }
    httpd_resp_sendstr_chunk(req, "<br>API-ключ: ");
    if (haveKey) {
        size_t n = strlen(key);
        snprintf(buf, sizeof(buf), "задано (…%s)", n > 4 ? key + n - 4 : "");
        httpd_resp_sendstr_chunk(req, buf);
    } else httpd_resp_sendstr_chunk(req, "не задано");
    memset(key, 0, sizeof(key));
    httpd_resp_sendstr_chunk(req, "</p></fieldset>");

    // Wi-Fi
    httpd_resp_sendstr_chunk(req,
        "<form method=post action=/wifi><fieldset><legend>Wi-Fi</legend>"
        "<label for=ssid>Мережа (SSID)</label><input id=ssid name=ssid maxlength=32 value=\"");
    sendEscaped(req, ssid);
    httpd_resp_sendstr_chunk(req, "\"><label for=pass>Пароль</label>"
        "<input id=pass name=pass type=password maxlength=64 autocomplete=new-password placeholder=\"");
    httpd_resp_sendstr_chunk(req, netHasPassword() ? "задано — порожнє не змінює" : "не задано");
    httpd_resp_sendstr_chunk(req, "\"><button>Зберегти Wi-Fi</button></fieldset></form>");

    // API-ключ
    httpd_resp_sendstr_chunk(req,
        "<form method=post action=/key><fieldset><legend>API-ключ Groq</legend>"
        "<label for=key>Ключ</label><input id=key name=key type=password maxlength=127 "
        "autocomplete=off placeholder=\"");
    httpd_resp_sendstr_chunk(req, haveKey ? "задано — порожнє не змінює" : "gsk_…");
    httpd_resp_sendstr_chunk(req, "\"><button>Зберегти ключ</button></fieldset></form>");

    // Ключ Google AI Studio — озвучення відповідей (Gemini Live)
    bool haveGKey = netGetGoogleKey(key, sizeof(key));
    memset(key, 0, sizeof(key));
    httpd_resp_sendstr_chunk(req,
        "<form method=post action=/gkey><fieldset><legend>API-ключ Google AI Studio (голос)</legend>"
        "<label for=gkey>Ключ</label><input id=gkey name=key type=password maxlength=127 "
        "autocomplete=off placeholder=\"");
    httpd_resp_sendstr_chunk(req, haveGKey ? "задано — порожнє не змінює" : "AIza…");
    httpd_resp_sendstr_chunk(req, "\"><button>Зберегти ключ</button></fieldset></form>");

    // Голосове керування: контролер і ШІ
    char ctrlUrl[CFG_URL_MAX], llmUrl[CFG_URL_MAX], llmModel[CFG_MODEL_MAX];
    VoiceConfig *c = configLock();
    strlcpy(ctrlUrl, c->ctrlUrl, sizeof(ctrlUrl));
    strlcpy(llmUrl, c->llmUrl, sizeof(llmUrl));
    strlcpy(llmModel, c->llmModel, sizeof(llmModel));
    bool actions = c->ctrlActions;
    bool replyEn = c->replyEn;
    bool tts = c->tts;
    char voice[24];
    strlcpy(voice, c->ttsVoice, sizeof(voice));
    int volume = c->volume;
    int bDay = c->brightDay, bNight = c->brightNight;
    configUnlock(false);

    httpd_resp_sendstr_chunk(req,
        "<form method=post action=/voice><fieldset><legend>Голосове керування</legend>"
        "<label for=ctrl>Головний контролер</label><input id=ctrl name=ctrl maxlength=127 value=\"");
    sendEscaped(req, ctrlUrl);
    httpd_resp_sendstr_chunk(req, "\"><label for=model>Модель ШІ</label><input id=model name=model maxlength=47 value=\"");
    sendEscaped(req, llmModel);
    httpd_resp_sendstr_chunk(req, "\"><label for=llm>Адреса ШІ (API, сумісний з OpenAI)</label>"
        "<input id=llm name=llm maxlength=127 value=\"");
    sendEscaped(req, llmUrl);
    httpd_resp_sendstr_chunk(req, actions
        ? "\"><label><input type=checkbox name=act value=1 checked style='width:auto'> Керувати контролером</label>"
        : "\"><label><input type=checkbox name=act value=1 style='width:auto'> Керувати контролером</label>");
    httpd_resp_sendstr_chunk(req,
        "<p class=muted>Вимкнено — пристрій лише показує в консолі, що зробив би. Ключ — той самий API-ключ Groq.</p>");
    httpd_resp_sendstr_chunk(req, tts
        ? "<label><input type=checkbox name=tts value=1 checked style='width:auto'> Озвучувати відповіді</label>"
        : "<label><input type=checkbox name=tts value=1 style='width:auto'> Озвучувати відповіді</label>");
    httpd_resp_sendstr_chunk(req, replyEn
        ? "<label><input type=checkbox name=en value=1 checked style='width:auto'> Відповідати англійською (English replies)</label>"
        : "<label><input type=checkbox name=en value=1 style='width:auto'> Відповідати англійською (English replies)</label>");
    httpd_resp_sendstr_chunk(req, "<label for=voice>Голос (Kore, Aoede, Leda, Zephyr…)</label>"
        "<input id=voice name=voice maxlength=23 value=\"");
    sendEscaped(req, voice);
    snprintf(buf, sizeof(buf), "\"><label for=vol>Гучність, 0–100</label>"
             "<input id=vol name=vol type=number min=0 max=100 value=%d>", volume);
    httpd_resp_sendstr_chunk(req, buf);
    snprintf(buf, sizeof(buf), "<label for=bday>Яскравість дисплея вдень, 0–100</label>"
             "<input id=bday name=bday type=number min=0 max=100 value=%d>"
             "<label for=bnight>Яскравість дисплея вночі, 0–100</label>"
             "<input id=bnight name=bnight type=number min=0 max=100 value=%d>", bDay, bNight);
    httpd_resp_sendstr_chunk(req, buf);
    httpd_resp_sendstr_chunk(req, "<button>Зберегти</button></fieldset></form>");

    httpd_resp_sendstr_chunk(req,
        "<fieldset><legend>Що бачить Клавдія</legend><p class=muted>Які застосунки й розклади контролера Клавдія "
        "знає і чим може керувати. Чого вона не бачить, того немає в запиті до ШІ — менше токенів.</p>"
        "<a href=/see><button type=button>Налаштувати</button></a></fieldset>");

    // PIN
    httpd_resp_sendstr_chunk(req,
        "<form method=post action=/pin><fieldset><legend>Змінити PIN</legend>"
        "<label for=p1>Новий PIN (4–12 цифр)</label><input id=p1 name=p1 type=password "
        "inputmode=numeric autocomplete=new-password required>"
        "<label for=p2>Ще раз</label><input id=p2 name=p2 type=password inputmode=numeric "
        "autocomplete=new-password required><button>Змінити PIN</button></fieldset></form>"
        "<form method=post action=/logout><button>Вийти</button></form></body></html>");
    return httpd_resp_sendstr_chunk(req, NULL);
}

// ---------------------------------------------------------------- що бачить Клавдія

// Рядок, що росте, у PSRAM: перелік збирається під блокуванням знімка контролера, а надсилається після
typedef struct { char *p; size_t n, cap; } WBuf;

static void wput(WBuf *b, const char *s) {
    size_t l = strlen(s);
    if (b->n + l + 1 > b->cap) {
        size_t cap = (b->n + l + 1) * 2 > 4096 ? (b->n + l + 1) * 2 : 4096;
        char *np = heap_caps_realloc(b->p, cap, MALLOC_CAP_SPIRAM);
        if (!np) return;
        b->p = np;
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, l + 1);
    b->n += l;
}

static void wputEsc(WBuf *b, const char *s) {
    char c[2] = { 0, 0 };
    for (; *s; s++) {
        if (*s == '<') wput(b, "&lt;");
        else if (*s == '>') wput(b, "&gt;");
        else if (*s == '&') wput(b, "&amp;");
        else if (*s == '"') wput(b, "&quot;");
        else { c[0] = *s; wput(b, c); }
    }
}

typedef struct { WBuf b; char ctl[48]; int n; } SeePage;

static void seeRow(void *ctx, uint32_t key, const char *ctlName, const char *label, const char *kind) {
    SeePage *pg = ctx;
    if (strcmp(pg->ctl, ctlName)) {   // кілька контролерів — заголовок для кожного
        strlcpy(pg->ctl, ctlName, sizeof(pg->ctl));
        wput(&pg->b, "<p><b>");
        wputEsc(&pg->b, ctlName);
        wput(&pg->b, "</b></p>");
    }
    SeeLevel lv = seeLevel(key);
    char h[160];
    snprintf(h, sizeof(h), "<div class=row><span>");
    wput(&pg->b, h);
    wputEsc(&pg->b, label);
    wput(&pg->b, " <span class=muted>");
    wputEsc(&pg->b, kind);
    snprintf(h, sizeof(h), "</span></span><select name=k%08lx>", (unsigned long)key);
    wput(&pg->b, h);
    static const char *kOpt[] = { "не бачить", "бачить", "керує" };
    for (int i = 0; i < 3; i++) {
        snprintf(h, sizeof(h), "<option value=%d%s>%s</option>", i, (int)lv == i ? " selected" : "", kOpt[i]);
        wput(&pg->b, h);
    }
    wput(&pg->b, "</select></div>");
    pg->n++;
}

static esp_err_t onSee(httpd_req_t *req) {
    if (!sessionValid(req)) return redirect(req, "/");
    SeePage *pg = heap_caps_calloc(1, sizeof(SeePage), MALLOC_CAP_SPIRAM);
    if (!pg) return redirect(req, "/?m=err");
    ctrlSeeList(seeRow, pg);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr_chunk(req, kHead);
    httpd_resp_sendstr_chunk(req,
        "<style>.row{display:flex;gap:8px;align-items:center;justify-content:space-between;padding:6px 0;"
        "border-bottom:1px solid #dde0e533}.row select{flex:none;padding:6px;border-radius:6px}</style>"
        "<form method=post action=/see><fieldset><legend>Що бачить Клавдія</legend>"
        "<p class=muted>«не бачить» — немає в запиті до ШІ; «бачить» — знає стан і історію, але не керує; "
        "«керує» — може вмикати, змінювати налаштування й розклад. Нове на контролері — спершу «бачить».</p>");
    httpd_resp_sendstr_chunk(req, seeWeather()
        ? "<label><input type=checkbox name=wx value=1 checked style='width:auto'> Прогноз погоди</label>"
        : "<label><input type=checkbox name=wx value=1 style='width:auto'> Прогноз погоди</label>");
    if (pg->n == 0)
        httpd_resp_sendstr_chunk(req, "<p class='msg err'>Контролер ще не відповів — оновіть сторінку за хвилину.</p>");
    else if (pg->b.p) httpd_resp_sendstr_chunk(req, pg->b.p);
    httpd_resp_sendstr_chunk(req, "<button>Зберегти</button></fieldset></form>"
        "<a href=/>← Назад</a></body></html>");
    free(pg->b.p);
    free(pg);
    return httpd_resp_sendstr_chunk(req, NULL);
}

#define SEE_BODY_MAX 8192

static esp_err_t onSeeSave(httpd_req_t *req) {
    if (!sessionValid(req)) return redirect(req, "/");
    char *body = heap_caps_malloc(SEE_BODY_MAX, MALLOC_CAP_SPIRAM);
    if (!body || readBody(req, body, SEE_BODY_MAX) != ESP_OK) { free(body); return redirect(req, "/?m=err"); }
    // Поля «k<8 hex>=<0..2>» і «wx=1»
    seeBegin(strstr(body, "wx=1") != NULL);
    int n = 0;
    for (const char *p = body; p && *p; ) {
        unsigned long key;
        int lv;
        if (p[0] == 'k' && sscanf(p + 1, "%8lx=%d", &key, &lv) == 2 && lv >= 0 && lv <= 2) {
            seeSet((uint32_t)key, (SeeLevel)lv);
            n++;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    free(body);
    ESP_LOGI(TAG, "що бачить Клавдія: %d елементів", n);
    return redirect(req, n && seeCommit() == ESP_OK ? "/?m=see" : "/?m=err");
}

// ---------------------------------------------------------------- обробники

static esp_err_t onRoot(httpd_req_t *req) {
    return sessionValid(req) ? sendSettings(req) : sendLogin(req);
}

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

static esp_err_t onWifi(httpd_req_t *req) {
    if (!sessionValid(req)) return redirect(req, "/");

    char body[BODY_MAX], ssid[NET_SSID_MAX], pass[NET_PASS_MAX];
    if (readBody(req, body, sizeof(body)) != ESP_OK) return redirect(req, "/?m=err");
    formField(body, "ssid", ssid, sizeof(ssid));
    formField(body, "pass", pass, sizeof(pass));
    memset(body, 0, sizeof(body));

    esp_err_t err = netSaveWifi(ssid, pass);
    memset(pass, 0, sizeof(pass));
    return redirect(req, err == ESP_OK ? "/?m=wifi" : "/?m=err");
}

static esp_err_t onKey(httpd_req_t *req) {
    if (!sessionValid(req)) return redirect(req, "/");

    char body[BODY_MAX], key[NET_KEY_MAX];
    if (readBody(req, body, sizeof(body)) != ESP_OK) return redirect(req, "/?m=err");
    formField(body, "key", key, sizeof(key));
    memset(body, 0, sizeof(body));

    // зайві пробіли з буфера обміну
    char *k = key;
    while (*k == ' ') k++;
    for (char *e = k + strlen(k); e > k && (e[-1] == ' ' || e[-1] == '\r' || e[-1] == '\n'); ) *--e = 0;

    esp_err_t err = netSaveApiKey(k);
    memset(key, 0, sizeof(key));
    return redirect(req, err == ESP_OK ? "/?m=key" : "/?m=err");
}

static esp_err_t onGKey(httpd_req_t *req) {
    if (!sessionValid(req)) return redirect(req, "/");

    char body[BODY_MAX], key[NET_KEY_MAX];
    if (readBody(req, body, sizeof(body)) != ESP_OK) return redirect(req, "/?m=err");
    formField(body, "key", key, sizeof(key));
    memset(body, 0, sizeof(body));

    char *k = key;
    while (*k == ' ') k++;
    for (char *e = k + strlen(k); e > k && (e[-1] == ' ' || e[-1] == '\r' || e[-1] == '\n'); ) *--e = 0;

    esp_err_t err = netSaveGoogleKey(k);
    memset(key, 0, sizeof(key));
    if (err == ESP_OK) ttsReset();
    return redirect(req, err == ESP_OK ? "/?m=key" : "/?m=err");
}

static esp_err_t onVoice(httpd_req_t *req) {
    if (!sessionValid(req)) return redirect(req, "/");

    char body[BODY_MAX], ctrl[CFG_URL_MAX], llm[CFG_URL_MAX], model[CFG_MODEL_MAX], act[4], voice[24], vol[8];
    if (readBody(req, body, sizeof(body)) != ESP_OK) return redirect(req, "/?m=err");
    formField(body, "ctrl", ctrl, sizeof(ctrl));
    formField(body, "llm", llm, sizeof(llm));
    formField(body, "model", model, sizeof(model));
    bool on = formField(body, "act", act, sizeof(act));
    bool tts = formField(body, "tts", act, sizeof(act));
    bool en = formField(body, "en", act, sizeof(act));
    formField(body, "voice", voice, sizeof(voice));
    formField(body, "vol", vol, sizeof(vol));
    int volume = atoi(vol);
    if (volume < 0 || volume > 100 || !vol[0]) volume = 60;

    // «/» у кінці адреси контролера заважає склеювати шляхи
    for (size_t n = strlen(ctrl); n > 0 && ctrl[n - 1] == '/'; ) ctrl[--n] = 0;
    if (strncmp(ctrl, "http", 4) || strncmp(llm, "http", 4) || !model[0]) return redirect(req, "/?m=voicebad");

    VoiceConfig *c = configLock();
    strcpy(c->ctrlUrl, ctrl);
    strcpy(c->llmUrl, llm);
    strcpy(c->llmModel, model);
    c->ctrlActions = on;
    c->replyEn = en;
    c->tts = tts;
    bool newVoice = voice[0] && strcmp(voice, c->ttsVoice);
    if (voice[0]) strlcpy(c->ttsVoice, voice, sizeof(c->ttsVoice));
    c->volume = volume;
    char lv[8];
    if (formField(body, "bday", lv, sizeof(lv)) && lv[0] && atoi(lv) >= 0 && atoi(lv) <= 100) c->brightDay = atoi(lv);
    if (formField(body, "bnight", lv, sizeof(lv)) && lv[0] && atoi(lv) >= 0 && atoi(lv) <= 100) c->brightNight = atoi(lv);
    configUnlock(true);
    spkSetVolume(volume);
    if (newVoice) ttsReset();
    ESP_LOGI(TAG, "голосове керування: %s, %s, дії %s", ctrl, model, on ? "увімкнено" : "вимкнено");
    return redirect(req, configSave() == ESP_OK ? "/?m=voice" : "/?m=err");
}

static esp_err_t onPin(httpd_req_t *req) {
    if (!sessionValid(req)) return redirect(req, "/");

    char body[BODY_MAX], p1[24], p2[24];
    if (readBody(req, body, sizeof(body)) != ESP_OK) return redirect(req, "/?m=err");
    formField(body, "p1", p1, sizeof(p1));
    formField(body, "p2", p2, sizeof(p2));
    memset(body, 0, sizeof(body));

    bool ok = !strcmp(p1, p2) && netSetPin(p1) == ESP_OK;
    memset(p1, 0, sizeof(p1));
    memset(p2, 0, sizeof(p2));
    return redirect(req, ok ? "/?m=pin" : "/?m=pinbad");
}

esp_err_t webStart(void) {
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 12;
    cfg.stack_size = 6 * 1024;
    cfg.lru_purge_enable = true;

    httpd_handle_t srv;
    esp_err_t err = httpd_start(&srv, &cfg);
    if (err != ESP_OK) return err;

    const httpd_uri_t uris[] = {
        { .uri = "/",       .method = HTTP_GET,  .handler = onRoot },
        { .uri = "/login",  .method = HTTP_POST, .handler = onLogin },
        { .uri = "/logout", .method = HTTP_POST, .handler = onLogout },
        { .uri = "/wifi",   .method = HTTP_POST, .handler = onWifi },
        { .uri = "/key",    .method = HTTP_POST, .handler = onKey },
        { .uri = "/pin",    .method = HTTP_POST, .handler = onPin },
        { .uri = "/voice",  .method = HTTP_POST, .handler = onVoice },
        { .uri = "/gkey",   .method = HTTP_POST, .handler = onGKey },
        { .uri = "/see",    .method = HTTP_GET,  .handler = onSee },
        { .uri = "/see",    .method = HTTP_POST, .handler = onSeeSave },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++)
        httpd_register_uri_handler(srv, &uris[i]);

    return ESP_OK;
}
