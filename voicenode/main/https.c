// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "https.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_tls.h"

#include "net.h"

#define TLS_IDLE_S   30        // скільки тримати з'єднання між запитами
#define HEAD_MAX     4096      // заголовки відповіді

static esp_tls_t *gTls;
static int64_t gTlsUsedUs;
static char gHost[64];
static int gPort;

// «https://host[:port]/path» → host, port, path; інший хост — старе з'єднання закриваємо
static bool parseUrl(const char *url, char *path, size_t pathSize) {
    if (strncmp(url, "https://", 8)) return false;
    const char *h = url + 8;
    const char *slash = strchr(h, '/');
    const char *colon = strchr(h, ':');
    if (!slash) slash = h + strlen(h);
    if (colon && colon > slash) colon = NULL;

    size_t hlen = (colon ? colon : slash) - h;
    if (hlen == 0 || hlen >= sizeof(gHost)) return false;

    char host[sizeof(gHost)];
    memcpy(host, h, hlen);
    host[hlen] = 0;
    int port = colon ? atoi(colon + 1) : 443;

    if (strcmp(host, gHost) || port != gPort) {
        if (gTls) { esp_tls_conn_destroy(gTls); gTls = NULL; }
        strcpy(gHost, host);
        gPort = port;
    }
    if (path) strlcpy(path, *slash ? slash : "/", pathSize);
    return true;
}

static void tlsClose(void) {
    if (gTls) esp_tls_conn_destroy(gTls);
    gTls = NULL;
}

static bool tlsEnsure(void) {
    int64_t now = esp_timer_get_time();
    if (gTls && now - gTlsUsedUs < (int64_t)TLS_IDLE_S * 1000000) return true;
    tlsClose();

    esp_tls_cfg_t cfg = {
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
    };
    gTls = esp_tls_init();
    if (!gTls) return false;
    if (esp_tls_conn_new_sync(gHost, strlen(gHost), gPort, &cfg, gTls) != 1) {
        tlsClose();
        return false;
    }
    gTlsUsedUs = esp_timer_get_time();
    return true;
}

bool httpsWrite(const void *data, size_t len) {
    const char *p = data;
    while (len) {
        int w = esp_tls_conn_write(gTls, p, len);
        if (w == ESP_TLS_ERR_SSL_WANT_READ || w == ESP_TLS_ERR_SSL_WANT_WRITE) continue;
        if (w <= 0) return false;
        p += w;
        len -= w;
    }
    return true;
}

bool httpsPrepare(const char *url) {
    char key[NET_KEY_MAX];
    bool haveKey = netGetApiKey(key, sizeof(key));
    memset(key, 0, sizeof(key));
    return haveKey && parseUrl(url, NULL, 0) && tlsEnsure();
}

// Значення заголовка (без урахування регістру назви)
static bool header(const char *heads, const char *name, char *out, size_t size) {
    size_t n = strlen(name);
    for (const char *p = heads; (p = strstr(p, "\r\n")) != NULL; ) {
        p += 2;
        if (!strncasecmp(p, name, n) && p[n] == ':') {
            p += n + 1;
            while (*p == ' ') p++;
            size_t o = 0;
            while (*p && *p != '\r' && o + 1 < size) out[o++] = *p++;
            out[o] = 0;
            return true;
        }
    }
    return false;
}

static int tlsRead(char *buf, size_t len) {
    for (;;) {
        int r = esp_tls_conn_read(gTls, buf, len);
        if (r != ESP_TLS_ERR_SSL_WANT_READ && r != ESP_TLS_ERR_SSL_WANT_WRITE) return r;
    }
}

// Відповідь HTTP/1.1: статус, заголовки, тіло (Content-Length або chunked) → *resp у PSRAM.
// false — з'єднання зламалось.
static bool readResponse(size_t maxResp, char **resp, HttpsMeta *meta, bool *keep) {
    char *head = heap_caps_malloc(HEAD_MAX + 1, MALLOC_CAP_SPIRAM);
    char *body = heap_caps_malloc(maxResp + 1, MALLOC_CAP_SPIRAM);
    if (!head || !body) { free(head); free(body); return false; }

    size_t got = 0;
    char *bodyStart = NULL;
    while (!bodyStart && got < HEAD_MAX) {
        int r = tlsRead(head + got, HEAD_MAX - got);
        if (r <= 0) { free(head); free(body); return false; }
        got += r;
        head[got] = 0;
        char *e = strstr(head, "\r\n\r\n");
        if (e) bodyStart = e + 4;
    }
    if (!bodyStart) { free(head); free(body); return false; }

    size_t have = got - (bodyStart - head);
    if (have > maxResp) have = maxResp;
    memcpy(body, bodyStart, have);
    bodyStart[-2] = 0;   // далі в head — лише заголовки

    meta->status = 0;
    sscanf(head, "HTTP/%*s %d", &meta->status);

    char val[32];
    header(head, "retry-after", meta->retryAfter, sizeof(meta->retryAfter));
    if (header(head, "x-ratelimit-remaining-requests", val, sizeof(val))) meta->remainRequests = atol(val);
    if (header(head, "x-ratelimit-remaining-tokens", val, sizeof(val))) meta->remainTokens = atol(val);
    *keep = !(header(head, "connection", val, sizeof(val)) && !strcasecmp(val, "close"));
    bool chunked = header(head, "transfer-encoding", val, sizeof(val)) && strstr(val, "chunked");
    long clen = header(head, "content-length", val, sizeof(val)) ? atol(val) : -1;
    free(head);

    if (chunked) {
        // дочитуємо до кінцевого «0\r\n\r\n», потім склеюємо шматки на місці
        while (have < maxResp && !(have >= 5 && !memcmp(body + have - 5, "0\r\n\r\n", 5))) {
            int r = tlsRead(body + have, maxResp - have);
            if (r <= 0) { *keep = false; break; }
            have += r;
        }
        size_t in = 0, out = 0;
        while (in < have) {
            long sz = strtol(body + in, NULL, 16);
            char *eol = memmem(body + in, have - in, "\r\n", 2);
            if (!eol || sz <= 0) break;
            in = (eol - body) + 2;
            if (in + sz > have) sz = have - in;
            memmove(body + out, body + in, sz);
            out += sz;
            in += sz + 2;
        }
        have = out;
    } else {
        while (clen >= 0 && have < (size_t)clen && have < maxResp) {
            int r = tlsRead(body + have, ((size_t)clen < maxResp ? (size_t)clen : maxResp) - have);
            if (r <= 0) { *keep = false; break; }
            have += r;
        }
        if (clen < 0 || (size_t)clen > maxResp) *keep = false;   // залишок тіла не дочитано
    }
    body[have] = 0;
    *resp = body;
    return true;
}

bool httpsPost(const char *url, const char *contentType, size_t contentLen,
               HttpsBodyFn bodyFn, void *ctx, size_t maxResp, char **resp, HttpsMeta *meta) {
    memset(meta, 0, sizeof(*meta));
    meta->remainRequests = meta->remainTokens = -1;
    *resp = NULL;

    char path[96], key[NET_KEY_MAX];
    if (!parseUrl(url, path, sizeof(path))) return false;
    if (!netGetApiKey(key, sizeof(key))) return false;

    char *req = malloc(512);
    if (!req) { memset(key, 0, sizeof(key)); return false; }
    int rlen = snprintf(req, 512,
                        "POST %s HTTP/1.1\r\nHost: %s\r\nAuthorization: Bearer %s\r\n"
                        "Content-Type: %s\r\nContent-Length: %u\r\nConnection: keep-alive\r\n"
                        "User-Agent: voicenode\r\n\r\n",
                        path, gHost, key, contentType, (unsigned)contentLen);
    memset(key, 0, sizeof(key));

    int64_t t0 = esp_timer_get_time();
    bool done = false, keep = false;
    meta->reused = gTls != NULL;

    // Дві спроби: збережене з'єднання могло тихо закритись сервером
    for (int attempt = 0; attempt < 2 && !done; attempt++) {
        if (!tlsEnsure()) break;
        bool ok = httpsWrite(req, rlen) && bodyFn(ctx);
        ok = ok && readResponse(maxResp, resp, meta, &keep);
        if (ok) done = true;
        else { tlsClose(); meta->reused = false; }
    }
    memset(req, 0, 512);
    free(req);

    if (!done) return false;
    if (keep) gTlsUsedUs = esp_timer_get_time();
    else tlsClose();
    meta->seconds = (esp_timer_get_time() - t0) / 1e6f;
    return true;
}
