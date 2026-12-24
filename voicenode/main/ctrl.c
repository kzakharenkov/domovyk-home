// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ctrl.h"

#include <math.h>
#include <time.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

#include "config.h"
#include "see.h"
#include "stt.h"
#include "talk.h"

static const char *TAG = "ctrl";

#define MAX_CTL          4
#define MAX_APPS         64
#define MAX_SCHED        32
#define BODY_MAX         (64 * 1024)
#define STRUCT_EVERY_MS  (10 * 60 * 1000)   // список контролерів і каталог — раз на 10 хв
#define HTTP_TIMEOUT_MS  4000
#define CTRL_BUSY_WAIT_MS 12000    // контролер зайнятий хмарою (429 / не приймає) — скільки чекати
#define HISTORY_TIMEOUT_MS 12000   // журнал за день — контролер читає з SD; відповідає й за 8–15 с
#define ALERTS_EVERY_MS  30000    // тривоги для дисплея
#define POSTQ_MAX        4        // команд у черзі, поки контролер зайнятий
#define POSTQ_WAIT_MS    30000    // довше людина вже не чекає — тоді «не вдалося»
#define POSTQ_EVERY_MS   3000     // повтор кожні 3 с
#define POST_QUEUED      202      // httpPost не вдався, команда в черзі (не HTTP-код контролера)
#define DNS_SLOTS        MAX_CTL

typedef struct {
    char   name[48];
    char   base[CFG_URL_MAX];   // http://IP без «/» у кінці
    cJSON *status;              // /api/apps/status
    cJSON *list;                // /api/apps/list
    cJSON *cache;               // /api/apps/ctrlcache
    cJSON *sched;               // /api/scheduler/list
} Ctl;

// ro — «лише бачить» (сторінка «Що бачить Клавдія»): стан і історія, без дій
typedef struct { int ctl; char id[64]; bool ro; } IssuedApp;
typedef struct { int ctl; bool ro; double id; } IssuedSched;

static Ctl gCtl[MAX_CTL];
static int gCtlNum;
static cJSON *gCatalog;
static SemaphoreHandle_t gMx;
static TaskHandle_t gTask;
static volatile uint32_t gReqSeq, gDoneSeq;
static volatile int64_t gMainOkAt;  // коли головний контролер востаннє відповів (мкс esp_timer)

static IssuedApp *gApps;            // MAX_APPS, PSRAM: у .bss забирав 4,3 КБ внутрішньої пам'яті
static int gAppNum;
static IssuedSched gScheds[MAX_SCHED];
static int gSchedNum;

// ---------------------------------------------------------------- рядок, що росте (PSRAM)

typedef struct { char *p; size_t n, cap; } Sb;

static void sbf(Sb *s, const char *fmt, ...) {
    for (;;) {
        va_list ap;
        va_start(ap, fmt);
        int need = vsnprintf(s->p ? s->p + s->n : NULL, s->p ? s->cap - s->n : 0, fmt, ap);
        va_end(ap);
        if (need < 0) return;
        if (s->p && s->n + need < s->cap) { s->n += need; return; }
        size_t cap = (s->cap ? s->cap * 2 : 2048) + need;
        char *np = heap_caps_realloc(s->p, cap, MALLOC_CAP_SPIRAM);
        if (!np) return;
        s->p = np;
        s->cap = cap;
    }
}

// ---------------------------------------------------------------- HTTP у локальній мережі

// GET → тіло в PSRAM (звільняти free); NULL — помилка. https — з набором кореневих сертифікатів
// *codeOut (може бути NULL): HTTP-статус; 0 — не з'єдналось
// ---------------------------------------------------------------- адреса *.local
// mDNS-ім'я контролера (domovyk-main.local) розв'язувалось перед кожним запитом і інколи не встигало —
// команда «не приймалась». Тепер IP запам'ятовується; запит без з'єднання — IP забуваємо, наступний
// запит спитає mDNS знову.

typedef struct { char host[64]; char ip[16]; } DnsSlot;
static DnsSlot gDns[DNS_SLOTS];
static SemaphoreHandle_t gDnsMx;

// «http://host[:порт]/…» → host і решта (з «:порт»); false — не http або не *.local
static bool localHost(const char *url, char *host, size_t size, const char **rest) {
    if (strncmp(url, "http://", 7)) return false;
    const char *p = url + 7;
    size_t n = strcspn(p, ":/?");
    if (n == 0 || n >= size || n < 7 || strncmp(p + n - 6, ".local", 6)) return false;
    memcpy(host, p, n);
    host[n] = 0;
    *rest = p + n;
    return true;
}

static void resolvedUrl(const char *url, char *out, size_t size) {
    char host[64], ip[16] = "";
    const char *rest;
    if (!gDnsMx || !localHost(url, host, sizeof(host), &rest)) { strlcpy(out, url, size); return; }
    xSemaphoreTake(gDnsMx, portMAX_DELAY);
    for (int i = 0; i < DNS_SLOTS; i++) if (!strcmp(gDns[i].host, host)) strcpy(ip, gDns[i].ip);
    xSemaphoreGive(gDnsMx);
    if (!ip[0]) {
        struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res = NULL;
        if (getaddrinfo(host, NULL, &hints, &res) == 0 && res) {
            inet_ntoa_r(((struct sockaddr_in *)res->ai_addr)->sin_addr, ip, sizeof(ip));
            xSemaphoreTake(gDnsMx, portMAX_DELAY);
            int slot = 0;
            for (int i = 0; i < DNS_SLOTS; i++) {
                if (!strcmp(gDns[i].host, host)) { slot = i; break; }
                if (!gDns[i].host[0]) slot = i;
            }
            strlcpy(gDns[slot].host, host, sizeof(gDns[slot].host));
            strlcpy(gDns[slot].ip, ip, sizeof(gDns[slot].ip));
            xSemaphoreGive(gDnsMx);
            ESP_LOGI(TAG, "%s → %s", host, ip);
        }
        if (res) freeaddrinfo(res);
    }
    if (ip[0]) snprintf(out, size, "http://%s%s", ip, rest);
    else strlcpy(out, url, size);
}

static void dnsForget(const char *url) {
    char host[64];
    const char *rest;
    if (!gDnsMx || !localHost(url, host, sizeof(host), &rest)) return;
    xSemaphoreTake(gDnsMx, portMAX_DELAY);
    for (int i = 0; i < DNS_SLOTS; i++) if (!strcmp(gDns[i].host, host)) gDns[i].ip[0] = 0;
    xSemaphoreGive(gDnsMx);
}

static char *httpGetMax(const char *origUrl, size_t bodyMax, int timeoutMs, int *codeOut) {
    char url[CFG_URL_MAX + 192];
    resolvedUrl(origUrl, url, sizeof(url));
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = timeoutMs };
    if (!strncmp(url, "https:", 6)) cfg.crt_bundle_attach = esp_crt_bundle_attach;
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) return NULL;

    char *buf = NULL;
    int64_t t0 = esp_timer_get_time();
    esp_err_t oe = esp_http_client_open(h, 0);
    int hl = oe == ESP_OK ? esp_http_client_fetch_headers(h) : -1;
    int code = hl >= 0 ? esp_http_client_get_status_code(h) : 0;
    if (codeOut) *codeOut = code;
    if (code == 200) {
        size_t cap = 8192, n = 0;
        buf = heap_caps_malloc(cap + 1, MALLOC_CAP_SPIRAM);
        while (buf) {
            if (n == cap) {
                if (cap >= bodyMax) break;
                char *nb = heap_caps_realloc(buf, cap * 2 + 1, MALLOC_CAP_SPIRAM);
                if (!nb) { free(buf); buf = NULL; break; }
                buf = nb;
                cap *= 2;
            }
            int r = esp_http_client_read(h, buf + n, cap - n);
            if (r < 0) { free(buf); buf = NULL; break; }
            if (r == 0) break;
            n += r;
        }
        if (buf) buf[n] = 0;
    }
    if (!buf && code <= 0) dnsForget(origUrl);
    if (!buf && strncmp(url, "https:", 6)) {   // локальний контролер; у https-адресах буває ключ — не друкуємо
        const char *path = strchr(url + 7, '/');
        ESP_LOGW(TAG, "GET %.*s — невдало (%s, статус %d, %lld мс)", path ? (int)strcspn(path, "?") : 0,
                 path ? path : "", esp_err_to_name(oe), code, (esp_timer_get_time() - t0) / 1000);
    }
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
    return buf;
}

static cJSON *getJsonT(const char *base, const char *path, int timeoutMs) {
    char url[CFG_URL_MAX + 64];
    snprintf(url, sizeof(url), "%s%s", base, path);
    // Контролер раз на хвилину шле знімок у Google і на цей час (до ~15 с) зупиняє веб-сервер: відповідає 429
    // або не приймає з'єднання — тоді чекаємо й повторюємо (разом до ~12 с), а не «немає даних»
    char *body = NULL;
    int64_t t0 = esp_timer_get_time();
    for (int i = 0; ; i++) {
        int code = 0;
        body = httpGetMax(url, BODY_MAX, timeoutMs, &code);
        if (body || (code != 429 && code != 0)) break;
        if (i >= 5 || esp_timer_get_time() - t0 > CTRL_BUSY_WAIT_MS * 1000LL) break;
        vTaskDelay(pdMS_TO_TICKS(code == 429 ? 2000 : 500));
    }
    if (!body) return NULL;
    cJSON *j = cJSON_Parse(body);
    free(body);
    return j;
}

static cJSON *getJson(const char *base, const char *path) {
    return getJsonT(base, path, HTTP_TIMEOUT_MS);
}

// POST JSON (body може бути NULL); повертає HTTP-статус або -1
static int httpPost(const char *base, const char *path, const char *body) {
    char orig[CFG_URL_MAX + 160], url[CFG_URL_MAX + 160];
    snprintf(orig, sizeof(orig), "%s%s", base, path);
    resolvedUrl(orig, url, sizeof(url));
    esp_http_client_config_t cfg = { .url = url, .method = HTTP_METHOD_POST, .timeout_ms = HTTP_TIMEOUT_MS };
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) return -1;
    esp_http_client_set_header(h, "Content-Type", "application/json");
    if (body) esp_http_client_set_post_field(h, body, strlen(body));
    int status = esp_http_client_perform(h) == ESP_OK ? esp_http_client_get_status_code(h) : -1;
    esp_http_client_cleanup(h);
    if (status <= 0) dnsForget(orig);
    ESP_LOGI(TAG, "POST %s → %d", path, status);
    return status;
}

// ---------------------------------------------------------------- черга команд
// Контролер зайнятий (немає з'єднання, 429, 503) — команда не губиться: стає в чергу, Клавдія каже
// «контролер зайнятий, команда чекає» і одразу слухає далі, а окрема задача повторює кожні 3 с до 30 с.
// Вдалося — лише рядок у «Розмовах»; ні — вголос «Не вдалося виконати: …». Команди, що ставлять значення
// (увімкнути, налаштування, розклад), повторювати безпечно. Нова команда з тим самим ключем (той самий
// пристрій / налаштування) замінює ту, що чекає. Черга — лише в ОЗП.

typedef struct {
    bool     used;
    uint32_t gen;                 // міняється при заміні — задача повтору не чіпає підмінений запис
    char     base[CFG_URL_MAX];
    char     path[160];
    char    *body;                // PSRAM, може бути NULL
    char     key[64];
    char     what[200];           // що робимо — для «Розмов» і «Не вдалося виконати»
    int64_t  deadline, next;      // мкс esp_timer
} PostQ;

static PostQ *gPq;                // POSTQ_MAX, PSRAM
static SemaphoreHandle_t gPqMx;
static TaskHandle_t gPqTask;
static int gPqLast = -1;          // запис, доданий останнім: опис дописується, коли складено повідомлення
static volatile int gTurnQueued;  // скільки дій цієї фрази стали в чергу

static char *psDup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *d = heap_caps_malloc(n, MALLOC_CAP_SPIRAM);
    if (d) memcpy(d, s, n);
    return d;
}

static bool busyCode(int s) { return s <= 0 || s == 429 || s == 503; }

// POST; не вдалося через зайнятість — у чергу (POST_QUEUED). key — що саме міняємо (для заміни)
static int postOrQueue(const char *base, const char *path, const char *body, const char *key) {
    int s = httpPost(base, path, body);
    if (s == 200 || !busyCode(s) || !gPq) return s;
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(gPqMx, portMAX_DELAY);
    int slot = -1;
    for (int i = 0; i < POSTQ_MAX && slot < 0; i++) if (gPq[i].used && !strcmp(gPq[i].key, key)) slot = i;
    for (int i = 0; i < POSTQ_MAX && slot < 0; i++) if (!gPq[i].used) slot = i;
    if (slot < 0) { xSemaphoreGive(gPqMx); return s; }   // черга повна — як раніше, «не прийняв»
    PostQ *q = &gPq[slot];
    free(q->body);
    q->body = psDup(body);
    if (body && !q->body) { q->used = false; xSemaphoreGive(gPqMx); return s; }
    q->used = true;
    q->gen++;
    strlcpy(q->base, base, sizeof(q->base));
    strlcpy(q->path, path, sizeof(q->path));
    strlcpy(q->key, key, sizeof(q->key));
    strlcpy(q->what, path, sizeof(q->what));
    q->deadline = now + (int64_t)POSTQ_WAIT_MS * 1000;
    q->next = now + (int64_t)POSTQ_EVERY_MS * 1000;
    gPqLast = slot;
    gTurnQueued++;
    xSemaphoreGive(gPqMx);
    ESP_LOGW(TAG, "контролер зайнятий (%d) — %s у черзі", s, path);
    if (gPqTask) xTaskNotifyGive(gPqTask);
    return POST_QUEUED;
}

// Опис щойно поставленої в чергу дії (повідомлення складається після запиту)
static void queueDescribe(int s, const char *msg) {
    if (s != POST_QUEUED || gPqLast < 0) return;
    xSemaphoreTake(gPqMx, portMAX_DELAY);
    strlcpy(gPq[gPqLast].what, msg, sizeof(gPq[gPqLast].what));
    xSemaphoreGive(gPqMx);
}

static void sayLater(const char *text) {
    int tries = 0;   // зайнята (говорить, слухає) — чекаємо до 10 с, як тривоги
    while (!sttRemind(text) && ++tries < 50) vTaskDelay(pdMS_TO_TICKS(200));
    if (tries >= 50) ESP_LOGW(TAG, "не озвучено — зайнята: «%s»", text);
}

static void postQueueTask(void *arg) {
    static char base[CFG_URL_MAX], path[160], what[200];
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(1000));
        for (int i = 0; i < POSTQ_MAX; i++) {
            int64_t now = esp_timer_get_time();
            xSemaphoreTake(gPqMx, portMAX_DELAY);
            PostQ *q = &gPq[i];
            if (!q->used || now < q->next) { xSemaphoreGive(gPqMx); continue; }
            uint32_t gen = q->gen;
            strcpy(base, q->base); strcpy(path, q->path); strcpy(what, q->what);
            char *body = psDup(q->body);
            bool late = now > q->deadline;
            xSemaphoreGive(gPqMx);

            int s = late ? -1 : httpPost(base, path, body);
            free(body);
            bool done = s == 200, give = !done && (late || !busyCode(s) || esp_timer_get_time() > q->deadline);
            xSemaphoreTake(gPqMx, portMAX_DELAY);
            bool mine = q->used && q->gen == gen;
            if (mine && (done || give)) { q->used = false; free(q->body); q->body = NULL; }
            else if (mine) q->next = esp_timer_get_time() + (int64_t)POSTQ_EVERY_MS * 1000;
            xSemaphoreGive(gPqMx);
            if (!mine) continue;
            char line[240];
            if (done) {
                ESP_LOGI(TAG, "з черги виконано: %s", what);
                snprintf(line, sizeof(line), cfgReplyEn() ? "Done later: %s." : "Виконано з черги: %s.", what);
                talkAdd(cfgReplyEn() ? "(command queue)" : "(черга команд)", line);
            } else if (give) {
                ESP_LOGW(TAG, "з черги не виконано (%d): %s", s, what);
                snprintf(line, sizeof(line), cfgReplyEn() ? "Could not do it: %s." : "Не вдалося виконати: %s.", what);
                talkAdd(cfgReplyEn() ? "(command queue)" : "(черга команд)", line);
                sayLater(line);
            }
        }
    }
}

void ctrlTurnBegin(void) { gTurnQueued = 0; gPqLast = -1; }
int ctrlTurnQueued(void) { return gTurnQueued; }

// «Прийнято» — зупинити повтори всіх сповіщень, що тривають (сторінка сповіщень S3 2.2+); 404 — її немає
int ctrlNotifyAck(void) {
    char base[CFG_URL_MAX];
    VoiceConfig *cfg = configLock();
    strlcpy(base, cfg->ctrlUrl, sizeof(base));
    configUnlock(false);
    if (!base[0]) return -1;
    return httpPost(base, "/api/notify/ack", "{\"all\":true}");
}

int ctrlTgSend(const char *text) {
    char base[CFG_URL_MAX];
    VoiceConfig *cfg = configLock();
    strlcpy(base, cfg->ctrlUrl, sizeof(base));
    configUnlock(false);
    if (!base[0]) return -1;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "text", text);
    char *body = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    int s = body ? httpPost(base, "/api/tg/send", body) : -1;
    cJSON_free(body);
    return s;
}

// ---------------------------------------------------------------- оновлення знімка

static void freeCtl(Ctl *c) {
    cJSON_Delete(c->status);
    cJSON_Delete(c->list);
    cJSON_Delete(c->cache);
    cJSON_Delete(c->sched);
    c->status = c->list = c->cache = c->sched = NULL;
}

// Список контролерів: головний + інші з його /api/controllers (зіпсований файл — лише головний)
static void refreshStructure(const char *mainUrl) {
    Ctl found[MAX_CTL];
    int n = 0;
    memset(found, 0, sizeof(found));
    strlcpy(found[0].name, "головний", sizeof(found[0].name));
    strlcpy(found[0].base, mainUrl, sizeof(found[0].base));
    n = 1;

    cJSON *list = getJson(mainUrl, "/api/controllers");
    cJSON *arr = list ? cJSON_GetObjectItem(list, "controllers") : NULL;
    if (list && !arr) ESP_LOGW(TAG, "/api/controllers не розібрався — лише головний контролер");
    cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        cJSON *ip = cJSON_GetObjectItem(it, "ip");
        cJSON *host = cJSON_GetObjectItem(it, "host");
        cJSON *name = cJSON_GetObjectItem(it, "name");
        bool hasIp = cJSON_IsString(ip) && ip->valuestring[0];
        bool hasHost = cJSON_IsString(host) && host->valuestring[0];
        if (!hasIp && !hasHost) continue;
        // За ім'ям mDNS (<host>.local), а не за IP: адреси в будинку видає DHCP, і IP зі списку застаріває
        // (13.12). Головний впізнаємо і за ім'ям, і за IP — інакше при ctrlUrl «…local» він був би в списку двічі
        char base[CFG_URL_MAX], byIp[CFG_URL_MAX] = "";
        if (hasIp) snprintf(byIp, sizeof(byIp), "http://%s", ip->valuestring);
        if (hasHost) snprintf(base, sizeof(base), "http://%s.local", host->valuestring);
        else strlcpy(base, byIp, sizeof(base));
        if (!strcmp(base, mainUrl) || (byIp[0] && !strcmp(byIp, mainUrl))) {
            if (cJSON_IsString(name)) strlcpy(found[0].name, name->valuestring, sizeof(found[0].name));
            continue;
        }
        if (n >= MAX_CTL) break;
        strlcpy(found[n].base, base, sizeof(found[n].base));
        strlcpy(found[n].name, cJSON_IsString(name) ? name->valuestring : hasHost ? host->valuestring : ip->valuestring,
                sizeof(found[n].name));
        n++;
    }
    cJSON_Delete(list);

    cJSON *cat = getJson(mainUrl, "/api/apps/catalog");

    xSemaphoreTake(gMx, portMAX_DELAY);
    // Стан, отриманий раніше, переходить до того самого контролера в новому списку: інакше, коли
    // контролер повільний і нове опитування стану не вдалось, ШІ лишалось без даних («Контролер не відповідає»)
    for (int j = 0; j < n; j++)
        for (int i = 0; i < gCtlNum; i++)
            if (!strcmp(found[j].base, gCtl[i].base)) {
                found[j].status = gCtl[i].status; found[j].list = gCtl[i].list;
                found[j].cache = gCtl[i].cache;   found[j].sched = gCtl[i].sched;
                gCtl[i].status = gCtl[i].list = gCtl[i].cache = gCtl[i].sched = NULL;
                break;
            }
    for (int i = 0; i < gCtlNum; i++) freeCtl(&gCtl[i]);
    memcpy(gCtl, found, sizeof(found));
    gCtlNum = n;
    if (cat) { cJSON_Delete(gCatalog); gCatalog = cat; }
    xSemaphoreGive(gMx);
}

static void noteChanges(const cJSON *oldStatus, const cJSON *newStatus);   // озвучення тривог, нижче

static void refreshState(void) {
    xSemaphoreTake(gMx, portMAX_DELAY);
    int n = gCtlNum;
    char bases[MAX_CTL][CFG_URL_MAX];
    for (int i = 0; i < n; i++) strcpy(bases[i], gCtl[i].base);
    xSemaphoreGive(gMx);

    for (int i = 0; i < n; i++) {
        int64_t t0 = esp_timer_get_time();
        cJSON *status = getJson(bases[i], "/api/apps/status");
        cJSON *cache = getJson(bases[i], "/api/apps/ctrlcache");
        cJSON *list = getJson(bases[i], "/api/apps/list");
        cJSON *sched = getJson(bases[i], "/api/scheduler/list");
        ESP_LOGI(TAG, "%s: стан за %lld мс%s", bases[i], (esp_timer_get_time() - t0) / 1000,
                 status ? "" : " — не відповів, лишаю попередній");

        xSemaphoreTake(gMx, portMAX_DELAY);
        Ctl *c = &gCtl[i];
        // Що не прийшло — лишається попереднє (кеш)
        if (status) { noteChanges(c->status, status); cJSON_Delete(c->status); c->status = status; }
        if (status && i == 0) gMainOkAt = esp_timer_get_time();
        if (cache)  { cJSON_Delete(c->cache);  c->cache = cache; }
        if (list)   { cJSON_Delete(c->list);   c->list = list; }
        if (sched)  { cJSON_Delete(c->sched);  c->sched = sched; }
        xSemaphoreGive(gMx);
    }
}

static const char *str(const cJSON *o, const char *name);
static bool num(const cJSON *o, const char *name, double *out);

static const char *plain(const char *s);

// ---------------------------------------------------------------- озвучення тривог
// Застосунок, якому на контролері відмічено «Клавдія» (з 1.1.109), має say:true у /api/apps/status,
// коли нічний фільтр сповіщення не забороняє. Озвучуємо лише зміну стану OK ↔ WARN між двома
// знімками: тривога, яка вже була, коли нода ввімкнулась (попереднього знімка немає), — лише на
// дисплеї. Фрази збирає порівняння під gMx, говорить ctrlTask після опитування (sttRemind — сигнал
// і фраза гучністю будильника, як нагадування).
#define SAY_QUEUE 4
#define SAY_MAX   200
static char gSay[SAY_QUEUE][SAY_MAX];
static int gSayN;

static const cJSON *findApp(const cJSON *status, const char *id) {
    const cJSON *st;
    cJSON_ArrayForEach(st, cJSON_GetObjectItem(status, "status")) {
        const char *x = str(st, "id");
        if (x && !strcmp(x, id)) return st;
    }
    return NULL;
}

// {name} у тексті — назва застосунку, як у сповіщеннях контролера; емодзі на початку — геть
static void queueSay(const char *text, const char *label) {
    if (gSayN >= SAY_QUEUE) return;
    text = plain(text);
    if (!text || !*text) return;
    char *o = gSay[gSayN];
    size_t n = 0;
    for (const char *p = text; *p && n < SAY_MAX - 1; ) {
        if (!strncmp(p, "{name}", 6)) {
            for (const char *l = label ? label : ""; *l && n < SAY_MAX - 1; l++) o[n++] = *l;
            p += 6;
        } else o[n++] = *p++;
    }
    o[n] = 0;
    if (n) gSayN++;
}

static void noteChanges(const cJSON *oldStatus, const cJSON *newStatus) {
    if (!oldStatus) return;
    // Тривоги може промовляти й контролер через канал «Клавдія — голос» (S3 2.2) — тоді власне
    // промовляння вимикають на сторінці, щоб не казати двічі
    VoiceConfig *vc = configLock();
    bool own = vc->alertsOwn;
    configUnlock(false);
    if (!own) return;
    const cJSON *st;
    cJSON_ArrayForEach(st, cJSON_GetObjectItem(newStatus, "status")) {
        if (!cJSON_IsTrue(cJSON_GetObjectItem(st, "say"))) continue;
        if (cJSON_IsFalse(cJSON_GetObjectItem(st, "online"))) continue;
        const char *id = str(st, "id"), *now = str(st, "status");
        if (!id || !now) continue;
        const cJSON *was = findApp(oldStatus, id);
        const char *before = was ? str(was, "status") : NULL;
        if (!before) continue;
        if (!strcmp(before, "OK") && !strcmp(now, "WARN")) queueSay(str(st, "alertText"), str(st, "label"));
        else if (!strcmp(before, "WARN") && !strcmp(now, "OK")) queueSay(str(st, "normalText"), str(st, "label"));
    }
}

static void speakQueued(void) {
    char text[SAY_MAX];
    for (;;) {
        xSemaphoreTake(gMx, portMAX_DELAY);
        if (!gSayN) { xSemaphoreGive(gMx); return; }
        strlcpy(text, gSay[0], sizeof(text));
        for (int i = 1; i < gSayN; i++) strcpy(gSay[i - 1], gSay[i]);
        gSayN--;
        xSemaphoreGive(gMx);
        ESP_LOGI(TAG, "тривога вголос: «%s»", text);
        int tries = 0;   // зайнята (говорить, слухає) — чекаємо до 10 с, як нагадування
        while (!sttRemind(text) && ++tries < 50) vTaskDelay(pdMS_TO_TICKS(200));
        if (tries >= 50) ESP_LOGW(TAG, "тривогу не озвучено — зайнята");
    }
}

// Лише /api/apps/status (тривоги, час контролера) — легкий запит раз на 30 с
static void refreshAlerts(void) {
    xSemaphoreTake(gMx, portMAX_DELAY);
    int n = gCtlNum;
    char bases[MAX_CTL][CFG_URL_MAX];
    for (int i = 0; i < n; i++) strcpy(bases[i], gCtl[i].base);
    xSemaphoreGive(gMx);

    for (int i = 0; i < n; i++) {
        cJSON *status = getJson(bases[i], "/api/apps/status");
        if (!status) continue;
        if (i == 0) gMainOkAt = esp_timer_get_time();
        xSemaphoreTake(gMx, portMAX_DELAY);
        noteChanges(gCtl[i].status, status);
        cJSON_Delete(gCtl[i].status);
        gCtl[i].status = status;
        xSemaphoreGive(gMx);
    }
}

// Як червоні іконки в хедері index: не картки й не «погода», є іконка fa-, на зв'язку, WARN
static bool isAlert(const cJSON *st) {
    const char *view = str(st, "view") ? str(st, "view") : "icon";
    const char *icon = str(st, "icon"), *status = str(st, "status");
    if (!strcmp(view, "card") || !strcmp(view, "weather")) return false;
    if (!icon || strncmp(icon, "fa-", 3) || !status || strcmp(status, "WARN")) return false;
    return !cJSON_IsFalse(cJSON_GetObjectItem(st, "online"));
}

bool ctrlOnline(void) {
    return gMainOkAt && esp_timer_get_time() - gMainOkAt < (int64_t)3 * ALERTS_EVERY_MS * 1000;
}

void ctrlAlertList(CtrlAlertCb cb, void *ctx) {
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int ci = 0; ci < gCtlNum; ci++) {
        cJSON *st;
        cJSON_ArrayForEach(st, cJSON_GetObjectItem(gCtl[ci].status, "status"))
            if (isAlert(st)) cb(ctx, str(st, "label") ? str(st, "label") : str(st, "id") ? str(st, "id") : "?");
    }
    xSemaphoreGive(gMx);
}

int ctrlAlerts(char icons[][CTRL_ICON_MAX], int max) {
    int n = 0;
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int ci = 0; ci < gCtlNum; ci++) {
        cJSON *st;
        cJSON_ArrayForEach(st, cJSON_GetObjectItem(gCtl[ci].status, "status")) {
            if (!isAlert(st)) continue;
            const char *icon = str(st, "icon");
            if (n < max) strlcpy(icons[n], icon + 3, CTRL_ICON_MAX);
            n++;
        }
    }
    xSemaphoreGive(gMx);
    return n;
}

bool ctrlLocalTime(int64_t *utc, int *nightStart, int *nightEnd) {
    bool ok = false;
    xSemaphoreTake(gMx, portMAX_DELAY);
    cJSON *lt = gCtlNum ? cJSON_GetObjectItem(gCtl[0].status, "localtime") : NULL;
    double ts, ns, ne;
    if (lt && num(lt, "ts", &ts)) {
        *utc = (int64_t)ts;
        if (num(lt, "night_start", &ns)) *nightStart = (int)ns;
        if (num(lt, "night_end", &ne)) *nightEnd = (int)ne;
        ok = true;
    }
    xSemaphoreGive(gMx);
    return ok;
}

// ---------------------------------------------------------------- прогноз погоди

// Прогноз — у кожному запиті +~550 токенів (добовий ліміт Groq — 200 тис.), тож ШІ отримує його лише
// для фраз про погоду. Основи слів у нижньому регістрі; великі літери Whisper зводимо самі
bool ctrlAboutWeather(const char *text) {
    static const char *kWords[] = {
        // Без «вітр» (провітрювання), «град» (градуси термостата), «сонячн» (сонячна станція)
        "погод", "дощ", "злив", "гроз", "сніг", "мороз", "ожеледь", "вітер", "вітрян", "хмар", "сонц",
        "ясно", "туман", "мряк", "опад", "парасол", "куртк", "прогноз", "завтра", "понеділ", "вівтор",
        "серед", "четвер", "п'ятниц", "п’ятниц", "субот", "неділ", "вихідн", "холодн", "спекотн",
        "буде температур", "буде тепл", "бріф", "бриф", "зведен",
        // англійською (розпізнавання «en»)
        "weather", "rain", "shower", "storm", "snow", "frost", "icy", "wind", "cloud", "sunny", "fog", "drizzle",
        "precip", "umbrella", "jacket", "forecast", "tomorrow", "monday", "tuesday", "wednesday", "thursday",
        "friday", "saturday", "sunday", "weekend", "will it be", "briefing",
    };
    char low[512];
    size_t o = 0;
    // Кирилиця UTF-8: великі А–Я (D0 90–D0 AF) → малі; Є, І, Ї, Ґ — окремо
    for (const unsigned char *p = (const unsigned char *)text; *p && o + 2 < sizeof(low); p++) {
        if (p[0] == 0xD0 && p[1] >= 0x90 && p[1] <= 0x9F) { low[o++] = 0xD0; low[o++] = p[1] + 0x20; p++; }
        else if (p[0] == 0xD0 && p[1] >= 0xA0 && p[1] <= 0xAF) { low[o++] = 0xD1; low[o++] = p[1] - 0x20; p++; }
        else if (p[0] == 0xD0 && (p[1] == 0x84 || p[1] == 0x86 || p[1] == 0x87)) { low[o++] = 0xD1; low[o++] = p[1] + 0x10; p++; }
        else if (p[0] == 0xD2 && p[1] == 0x90) { low[o++] = 0xD2; low[o++] = 0x91; p++; }
        else low[o++] = (*p >= 'A' && *p <= 'Z') ? *p + 32 : *p;
    }
    low[o] = 0;
    for (size_t i = 0; i < sizeof(kWords) / sizeof(kWords[0]); i++)
        if (strstr(low, kWords[i])) return true;
    return false;
}

// Open-Meteo (без ключа), координати — з /api/info контролера. Відповідь на 3 дні ~10 КБ; ШІ отримує
// стислий текст ~1 КБ: добові підсумки і частини доби (сьогодні — що попереду, завтра — усі)
#define WEATHER_EVERY_MS (30 * 60 * 1000)
#define WEATHER_RETRY_MS (5 * 60 * 1000)
#define WEATHER_BODY_MAX (160 * 1024)

static char *gWeather;                  // готовий текст для ШІ (PSRAM), під gMx
static int64_t gWeatherAt = -1;         // коли пробувати знову (мкс esp_timer); -1 — одразу

static const char *kWeekDays[] = { "нд", "пн", "вт", "ср", "чт", "пт", "сб" };

// Погодний код WMO (Open-Meteo) — словами
static const char *wmoText(int c) {
    switch (c) {
    case 0: return "ясно";
    case 1: return "переважно ясно";
    case 2: return "мінлива хмарність";
    case 3: return "хмарно";
    case 45: case 48: return "туман";
    case 51: case 53: case 55: return "мряка";
    case 56: case 57: return "мряка з ожеледдю";
    case 61: return "невеликий дощ";
    case 63: return "дощ";
    case 65: return "сильний дощ";
    case 66: case 67: return "дощ з ожеледдю";
    case 71: return "невеликий сніг";
    case 73: return "сніг";
    case 75: return "сильний сніг";
    case 77: return "снігова крупа";
    case 80: case 81: return "зливи";
    case 82: return "сильні зливи";
    case 85: case 86: return "снігопад";
    case 95: return "гроза";
    case 96: case 99: return "гроза з градом";
    default: return "?";
    }
}

static double arrAt(cJSON *a, int i, double def) {
    cJSON *v = cJSON_GetArrayItem(a, i);
    return cJSON_IsNumber(v) ? v->valuedouble : def;
}

// Шанс і опади — лише ненульові: менше токенів
static void wxChances(Sb *s, double chance, double mm, double cm) {
    if (chance > 0) sbf(s, ", опади ймовірність %.0f%%", chance);
    if (mm > 0) sbf(s, ", опади %.1f мм", mm);
    if (cm > 0) sbf(s, ", сніг %.1f см", cm);
}

// Частини доби дня з погодинних масивів (base — індекс першої години цього дня)
static void wxParts(Sb *s, cJSON *hourly, int base, int fromHour) {
    static const char *names[] = { "ніч", "ранок", "день", "вечір" };
    cJSON *temp = cJSON_GetObjectItem(hourly, "temperature_2m");
    cJSON *prob = cJSON_GetObjectItem(hourly, "precipitation_probability");
    cJSON *prec = cJSON_GetObjectItem(hourly, "precipitation");
    cJSON *snow = cJSON_GetObjectItem(hourly, "snowfall");
    cJSON *code = cJSON_GetObjectItem(hourly, "weather_code");
    for (int p = 0; p < 4; p++) {
        int h0 = p * 6;
        if (h0 + 6 <= fromHour) continue;          // ця частина доби вже минула
        double tMin = 1e9, tMax = -1e9, chance = 0, mm = 0, cm = 0;
        int cond = -1;
        for (int h = h0 < fromHour ? fromHour : h0; h < h0 + 6; h++) {
            double v = arrAt(temp, base + h, 1e9);
            if (v == 1e9) continue;
            if (v < tMin) tMin = v;
            if (v > tMax) tMax = v;
            v = arrAt(prob, base + h, 0);
            if (v > chance) chance = v;
            mm += arrAt(prec, base + h, 0);
            cm += arrAt(snow, base + h, 0);
            if (cond < 0 || h == h0 + 3) cond = (int)arrAt(code, base + h, -1);
        }
        if (tMin > tMax) continue;
        if (fabs(tMax - tMin) < 0.5) sbf(s, "  %s: %.0f°C", names[p], tMax);
        else sbf(s, "  %s: %.0f…%.0f°C", names[p], tMin, tMax);
        if (cond >= 0) sbf(s, ", %s", wmoText(cond));
        wxChances(s, chance, mm, cm);
        sbf(s, "\n");
    }
}

// Open-Meteo — без ключа (ключ WeatherAPI контролер з 1.1.74 не віддає); координати — з /api/info
static bool refreshWeather(const char *base) {
    cJSON *info = getJson(base, "/api/info");
    double lat = 0, lon = 0;
    num(info, "lat", &lat);
    num(info, "lon", &lon);
    cJSON_Delete(info);
    if (!lat && !lon) {
        ESP_LOGW(TAG, "погода: контролер не дав координат");
        return false;
    }
    char url[512];
    snprintf(url, sizeof(url), "https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             "&current=relative_humidity_2m,weather_code,wind_speed_10m"
             "&hourly=temperature_2m,precipitation_probability,precipitation,snowfall,weather_code"
             "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max,"
             "precipitation_sum,snowfall_sum,wind_speed_10m_max"
             "&wind_speed_unit=ms&timezone=auto&forecast_days=3", lat, lon);
    char *body = httpGetMax(url, WEATHER_BODY_MAX, 15000, NULL);
    if (!body) { ESP_LOGW(TAG, "погода: Open-Meteo не відповів"); return false; }
    cJSON *j = cJSON_Parse(body);
    free(body);
    cJSON *daily = cJSON_GetObjectItem(j, "daily");
    cJSON *hourly = cJSON_GetObjectItem(j, "hourly");
    cJSON *dates = cJSON_GetObjectItem(daily, "time");
    if (!cJSON_GetArraySize(dates) || !hourly) {
        cJSON_Delete(j);
        ESP_LOGW(TAG, "погода: незрозуміла відповідь");
        return false;
    }

    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    char today[12];
    strftime(today, sizeof(today), "%Y-%m-%d", &lt);

    Sb s = {0};
    sbf(&s, "Прогноз погоди (Open-Meteo, оновлено о %02d:%02d; швидкість вітру в м/с; опади й сніг указано, лише "
        "коли очікуються, — не вказано, отже не буде):\n", lt.tm_hour, lt.tm_min);
    cJSON *cur = cJSON_GetObjectItem(j, "current");
    double v;
    if (cur) {
        sbf(&s, "Зараз: %s", num(cur, "weather_code", &v) ? wmoText((int)v) : "?");
        if (num(cur, "wind_speed_10m", &v)) sbf(&s, ", вітер %.0f", v);
        if (num(cur, "relative_humidity_2m", &v)) sbf(&s, ", вологість %.0f%%", v);
        sbf(&s, ".\n");
    }
    int n = cJSON_GetArraySize(dates), idx = 0;
    for (int k = 0; k < n; k++) {
        cJSON *dv = cJSON_GetArrayItem(dates, k);
        const char *date = cJSON_IsString(dv) ? dv->valuestring : NULL;
        if (!date) continue;
        struct tm dt = {0};
        int y, m, dd;
        if (sscanf(date, "%d-%d-%d", &y, &m, &dd) == 3) {
            dt.tm_year = y - 1900; dt.tm_mon = m - 1; dt.tm_mday = dd; dt.tm_hour = 12; dt.tm_isdst = -1;
            mktime(&dt);
        }
        bool isToday = !strcmp(date, today);
        const char *relName = isToday ? "сьогодні" : idx == 1 ? "завтра" : idx == 2 ? "післязавтра" : "";
        double tMin = arrAt(cJSON_GetObjectItem(daily, "temperature_2m_min"), k, 0);
        double tMax = arrAt(cJSON_GetObjectItem(daily, "temperature_2m_max"), k, 0);
        double chance = arrAt(cJSON_GetObjectItem(daily, "precipitation_probability_max"), k, 0);
        double mm = arrAt(cJSON_GetObjectItem(daily, "precipitation_sum"), k, 0);
        double cm = arrAt(cJSON_GetObjectItem(daily, "snowfall_sum"), k, 0);
        double wind = arrAt(cJSON_GetObjectItem(daily, "wind_speed_10m_max"), k, 0);
        int code = (int)arrAt(cJSON_GetObjectItem(daily, "weather_code"), k, -1);
        sbf(&s, "%s (%s%s%s): %.0f…%.0f°C, %s", date, relName, relName[0] ? ", " : "", kWeekDays[dt.tm_wday % 7],
            tMin, tMax, wmoText(code));
        wxChances(&s, chance, mm, cm);
        sbf(&s, ", вітер до %.0f\n", wind);
        if (idx < 2) wxParts(&s, hourly, k * 24, isToday ? lt.tm_hour : 0);
        idx++;
    }
    sbf(&s, "На пізніші дні прогнозу немає.\n");
    cJSON_Delete(j);
    if (!s.p) return false;

    xSemaphoreTake(gMx, portMAX_DELAY);
    char *old = gWeather;
    gWeather = s.p;
    xSemaphoreGive(gMx);
    free(old);
    ESP_LOGI(TAG, "погода: прогноз на %d дн., %u Б тексту", idx, (unsigned)s.n);
    return true;
}

static void weatherIfDue(const char *base) {
    int64_t now = esp_timer_get_time();
    if (gWeatherAt >= 0 && now < gWeatherAt) return;
    bool ok = refreshWeather(base);
    gWeatherAt = esp_timer_get_time() + (int64_t)(ok ? WEATHER_EVERY_MS : WEATHER_RETRY_MS) * 1000;
}

static void ctrlTask(void *arg) {
    int64_t lastStruct = 0;
    for (;;) {
        // Тривоги для дисплея — раз на ALERTS_EVERY_MS лише /api/apps/status; повний знімок — на
        // запит (WAKE) і раз на 10 хв. Поки немає жодного знімка (старт до Wi-Fi) — кожні 15 с
        bool have = gCtlNum > 0 && gCtl[0].status;
        bool asked = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(have ? ALERTS_EVERY_MS : 15000));
        uint32_t seq = gReqSeq;
        char mainUrl[CFG_URL_MAX];
        VoiceConfig *cfg = configLock();
        strlcpy(mainUrl, cfg->ctrlUrl, sizeof(mainUrl));
        configUnlock(false);

        if (have && !asked && esp_timer_get_time() - lastStruct < (int64_t)STRUCT_EVERY_MS * 1000) {
            refreshAlerts();
            speakQueued();
            weatherIfDue(mainUrl);
            continue;
        }

        int64_t now = esp_timer_get_time();
        bool urlChanged = gCtlNum == 0 || strcmp(gCtl[0].base, mainUrl);
        // без каталогу (старт до підключення Wi-Fi) — пробуємо щоразу, а не через 10 хв
        if (urlChanged || !gCatalog || now - lastStruct >= (int64_t)STRUCT_EVERY_MS * 1000) {
            refreshStructure(mainUrl);
            lastStruct = now;
        }
        refreshState();
        gDoneSeq = seq;
        speakQueued();
        // Прогноз — після знімка стану: ШІ не чекає на Open-Meteo, бере попередній прогноз
        if (gCtlNum > 0 && gCtl[0].status) weatherIfDue(mainUrl);   // одразу після першого знімка
    }
}

esp_err_t ctrlInit(void) {
    gApps = heap_caps_calloc(MAX_APPS, sizeof(IssuedApp), MALLOC_CAP_SPIRAM);
    if (!gApps) return ESP_ERR_NO_MEM;
    gMx = xSemaphoreCreateMutex();
    if (!gMx) return ESP_ERR_NO_MEM;
    gDnsMx = xSemaphoreCreateMutex();
    gPqMx = xSemaphoreCreateMutex();
    gPq = heap_caps_calloc(POSTQ_MAX, sizeof(PostQ), MALLOC_CAP_SPIRAM);
    if (!gDnsMx || !gPqMx || !gPq) return ESP_ERR_NO_MEM;
    // Повтори черги — окрема задача, щоб розмова не чекала; стек у PSRAM (лише HTTP без TLS)
    if (xTaskCreatePinnedToCoreWithCaps(postQueueTask, "ctrlq", 6 * 1024, NULL, 2, &gPqTask, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;
    // Стек — у PSRAM: внутрішньої пам'яті обмаль; задача не чіпає flash. 10 КБ — TLS до Open-Meteo
    if (xTaskCreatePinnedToCoreWithCaps(ctrlTask, "ctrl", 10 * 1024, NULL, 2, &gTask, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;
    ctrlRefresh();
    return ESP_OK;
}

void ctrlRefresh(void) {
    gReqSeq++;
    if (gTask) xTaskNotifyGive(gTask);
}

bool ctrlWaitFresh(int timeoutMs) {
    uint32_t want = gReqSeq;
    for (int t = 0; t < timeoutMs; t += 20) {
        if ((int32_t)(gDoneSeq - want) >= 0) return true;
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return false;
}

// ---------------------------------------------------------------- пошук у знімку

static const char *str(const cJSON *o, const char *name) {
    cJSON *it = cJSON_GetObjectItem(o, name);
    return cJSON_IsString(it) ? it->valuestring : NULL;
}

static bool num(const cJSON *o, const char *name, double *out) {
    cJSON *it = cJSON_GetObjectItem(o, name);
    if (cJSON_IsNumber(it)) { *out = it->valuedouble; return true; }
    if (cJSON_IsString(it) && it->valuestring[0] && strcmp(it->valuestring, "--")) {
        char *end;
        double v = strtod(it->valuestring, &end);
        if (end != it->valuestring) { *out = v; return true; }
    }
    return false;
}

static cJSON *findById(cJSON *arr, const char *id) {
    cJSON *it;
    cJSON_ArrayForEach(it, arr) {
        const char *s = str(it, "id");
        if (s && !strcmp(s, id)) return it;
    }
    return NULL;
}

static cJSON *listApps(cJSON *list) {
    cJSON *a = cJSON_GetObjectItem(list, "apps");
    return a ? a : (cJSON_IsArray(list) ? list : NULL);
}

static const char *typeOf(const cJSON *st, const cJSON *cfg) {
    const char *t = cfg ? str(cfg, "typeId") : NULL;
    if (t) return t;
    static char buf[48];
    strlcpy(buf, str(st, "id") ? str(st, "id") : "", sizeof(buf));
    char *u = strrchr(buf, '_');
    if (u) *u = 0;
    return buf;
}

static const char *typeName(const char *t) {
    if (!strcmp(t, "device_control"))      return "пристрій";
    if (!strcmp(t, "charger"))             return "зарядка";
    if (!strcmp(t, "thermostat"))          return "термостат кімнати";
    if (!strcmp(t, "value_control"))       return "датчик";
    if (!strcmp(t, "time_control_value"))  return "таймер";
    if (!strcmp(t, "solar_state"))         return "сонячна станція";
    if (!strcmp(t, "event_detector"))      return "подія";
    return t;
}

// Назва поля preset з каталогу типів
static const char *presetLabel(const char *type, const char *name) {
    cJSON *types = cJSON_GetObjectItem(gCatalog, "catalog");
    cJSON *t = findById(types, type);
    cJSON *p;
    cJSON_ArrayForEach(p, cJSON_GetObjectItem(t, "preset")) {
        const char *n = str(p, "name");
        if (n && !strcmp(n, name)) return str(p, "label");
    }
    return NULL;
}

// Стан керування з /api/apps/ctrlcache: 1/0, -1 — невідомо
static int controlState(const Ctl *c, double key) {
    cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(c->cache, "controls")) {
        double k, v;
        if (num(it, "key", &k) && k == key && num(it, "value", &v)) return v != 0;
    }
    return -1;
}

static bool hasControl(const cJSON *st, const char *type, double *key) {
    return strcmp(type, "thermostat") && num(st, "control", key) && *key != 0;
}

// Текст без іконок на початку («⚠ Мережа…» → «Мережа…»)
static const char *plain(const char *s) {
    while (s && *s && (unsigned char)*s >= 0x80 && !((unsigned char)*s == 0xD0 || (unsigned char)*s == 0xD1)) s++;
    while (s && *s == ' ') s++;
    return s;
}

static const char *kDays[] = { "нд", "пн", "вт", "ср", "чт", "пт", "сб" };

// ---------------------------------------------------------------- опис для ШІ

// Остання ніч будинку: з ns:00 (учора, якщо ніч через північ) до ne:00 сьогодні; ніч ще триває —
// до зараз; зараз вечір до її початку — береться минула
static void lastNight(int ns, int ne, time_t *from, time_t *to) {
    time_t now = time(NULL);
    struct tm t;
    localtime_r(&now, &t);
    t.tm_min = t.tm_sec = 0;
    t.tm_isdst = -1;
    struct tm e = t;
    e.tm_hour = ne;
    *to = mktime(&e);
    if (*to > now) *to = now;
    struct tm s = t;
    s.tm_hour = ns;
    if (ns > ne) s.tm_mday -= 1;
    *from = mktime(&s);
    if (*from >= *to) {
        s.tm_mday -= 1;
        *from = mktime(&s);
    }
}

// Легенда назв налаштувань: «hlimit — Верхня межа» один раз на весь список, а не в кожному рядку
typedef struct { Sb text; char names[48][24]; int n; } Legend;

static void addLegend(Legend *lg, const char *name, const char *label) {
    if (!name || !label || !label[0] || !strcmp(name, label)) return;
    for (int i = 0; i < lg->n; i++) if (!strcmp(lg->names[i], name)) return;
    if (lg->n >= 48) return;
    strlcpy(lg->names[lg->n++], name, sizeof(lg->names[0]));
    sbf(&lg->text, "%s%s — %s", lg->n > 1 ? "; " : "Налаштування: ", name, label);
}

bool ctrlDescribe(char **fixedPart, char **statePart, bool withWeather, bool withActions) {
    Sb fx = {0}, stt = {0};
    static Legend legend;   // ~1,2 КБ — не на стеку (консоль має малий); під gMx
    xSemaphoreTake(gMx, portMAX_DELAY);
    memset(&legend, 0, sizeof(legend));

    gAppNum = gSchedNum = 0;
    bool any = false;

    cJSON *lt = gCtlNum ? cJSON_GetObjectItem(gCtl[0].status, "localtime") : NULL;
    if (lt) {
        cJSON *night = cJSON_GetObjectItem(lt, "night");
        double ns = 23, ne = 8;
        num(lt, "night_start", &ns);
        num(lt, "night_end", &ne);
        // Час — з годинника ноди (SNTP), а не зі знімка контролера: знімок буває старший на хвилину-дві
        // («9:13» о 9:14)
        char nowIso[24];
        time_t nowT = time(NULL);
        struct tm nowTm;
        if (nowT > 1700000000) strftime(nowIso, sizeof(nowIso), "%Y-%m-%dT%H:%M:%S", localtime_r(&nowT, &nowTm));
        else strlcpy(nowIso, str(lt, "iso") ? str(lt, "iso") : "?", sizeof(nowIso));
        sbf(&stt, "Зараз %s, %s. Ніч у будинку — з %02d:00 до %02d:00.\n", nowIso,
            cJSON_IsTrue(night) ? "ніч" : "день", (int)ns, (int)ne);
        // Межі останньої ночі — готовими датами: ШІ рахувало їх ненадійно (брало від опівночі)
        time_t from, to;
        lastNight((int)ns, (int)ne, &from, &to);
        struct tm f, t;
        localtime_r(&from, &f);
        localtime_r(&to, &t);
        sbf(&stt, "Остання ніч: %04d-%02d-%02d %02d:%02d — %04d-%02d-%02d %02d:%02d.\n",
            f.tm_year + 1900, f.tm_mon + 1, f.tm_mday, f.tm_hour, f.tm_min,
            t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min);
    }

    for (int ci = 0; ci < gCtlNum; ci++) {
        Ctl *c = &gCtl[ci];
        if (!c->status) continue;
        any = true;
        if (gCtlNum > 1) {
            sbf(&fx, "Контролер «%s»:\n", c->name);
            sbf(&stt, "Контролер «%s»:\n", c->name);
        }

        cJSON *st;
        cJSON_ArrayForEach(st, cJSON_GetObjectItem(c->status, "status")) {
            const char *id = str(st, "id"), *label = str(st, "label");
            if (!id || !label || gAppNum >= MAX_APPS) continue;
            SeeLevel lv = seeLevel(seeKey(ci, id));
            if (lv == SEE_HIDDEN) continue;          // прихований — не йде в запит зовсім
            cJSON *cfg = findById(listApps(c->list), id);
            const char *type = typeOf(st, cfg);

            IssuedApp *ia = &gApps[gAppNum++];
            ia->ctl = ci;
            ia->ro = lv != SEE_CONTROL;
            strlcpy(ia->id, id, sizeof(ia->id));
            // Перелік дій і налаштувань — лише для команди і лише де дозволено керувати (токени)
            bool acts = withActions && !ia->ro;

            // --- незмінне: що це і що з ним можна
            sbf(&fx, "a%d %s — %s", gAppNum, label, typeName(type));
            double key, v;
            bool first = true;
#define CAN(...) do { if (!acts) break; sbf(&fx, first ? "; можна: " : ", "); sbf(&fx, __VA_ARGS__); first = false; } while (0)
            if (hasControl(st, type, &key)) CAN("on/off");
            if (!strcmp(type, "thermostat")) { CAN("target (day/night)"); CAN("airing"); CAN("warm"); }
            cJSON *u;
            cJSON_ArrayForEach(u, cJSON_GetObjectItem(st, "user_defined"))
                if (acts && str(u, "name")) {
                    CAN("set %s", str(u, "name"));
                    addLegend(&legend, str(u, "name"), str(u, "label"));
                }
            // Налаштування з поточними значеннями — тут, а не в стані: змінюються рідко, а незмінна
            // частина запиту йде з кешу Groq і не рахується в ліміт. Що означає назва — один раз у легенді
            cJSON *p;
            cJSON_ArrayForEach(p, cJSON_GetObjectItem(cfg, "preset")) {
                // термостат: межі в preset — дзеркало заданої (задана ∓ гістерезис), правиться лише target
                if (!acts || !cJSON_IsNumber(p) || !strcmp(type, "thermostat")) continue;
                CAN("set %s=%g", p->string, p->valuedouble);
                addLegend(&legend, p->string, presetLabel(type, p->string));
            }
#undef CAN
            cJSON *w = cJSON_GetObjectItem(cfg, "weather");
            double setD, setN;
            if (acts && num(st, "base", &setD) && num(st, "nbase", &setN)) {
                // S3 з 2.0.1: межі = задана ∓ гістерезис; 5 °C — «не гріти»
                sbf(&fx, "; задана вдень %g, вночі %g", setD, setN);
                if (cJSON_IsTrue(cJSON_GetObjectItem(w, "on")))
                    sbf(&fx, " (у мороз контролер додає надбавку — поточні межі вже з нею)");
            }
            if (cJSON_IsFalse(cJSON_GetObjectItem(st, "enabled"))) sbf(&fx, " (застосунок вимкнено)");
            sbf(&fx, "\n");

            // --- поточний стан
            sbf(&stt, "a%d", gAppNum);
            const char *status = str(st, "status");
            if (status && !strcmp(status, "OFFLINE")) {
                sbf(&stt, " немає зв'язку з пристроєм\n");
                continue;
            }
            if (hasControl(st, type, &key)) {
                int s = controlState(c, key);
                sbf(&stt, " %s", s < 0 ? "стан невідомий" : (s ? "увімкнено" : "вимкнено"));
            }
            // Число — першим і завжди, коли є; текст тривоги/норми — у дужках. Раніше в датчиків з
            // тривогою було лише «Значення в нормі», а число в кінці — і ШІ відповідав «немає даних»
            bool hasValue = num(st, "value", &v) && strcmp(type, "thermostat") && strcmp(type, "charger");
            if (hasValue) sbf(&stt, " %g%s", v, str(st, "unit") ? str(st, "unit") : "");
            const char *alertText = str(st, "alertText"), *normalText = str(st, "normalText");
            if (alertText) {
                bool alarm = status && strcmp(status, "OK");
                const char *t = alarm ? plain(alertText) : normalText ? plain(normalText) : "норма";
                sbf(&stt, hasValue ? " (%s%s)" : " %s%s", alarm ? "ТРИВОГА: " : "", t);
            }
            if (!strcmp(type, "thermostat") || !strcmp(type, "charger")) {
                bool firstMeta = !hasControl(st, type, &key);
                cJSON *m;
                cJSON_ArrayForEach(m, cJSON_GetObjectItem(st, "meta")) {
                    const char *mn = str(m, "name");
                    cJSON *mv = cJSON_GetObjectItem(m, "val");
                    if (!mn || !mv) continue;
                    const char *units = str(m, "units") ? str(m, "units") : "";
                    if (cJSON_IsString(mv)) sbf(&stt, "%s%s %s%s", firstMeta ? " " : ", ", mn, mv->valuestring, units);
                    else if (cJSON_IsNumber(mv)) sbf(&stt, "%s%s %g%s", firstMeta ? " " : ", ", mn, mv->valuedouble, units);
                    firstMeta = false;
                }
                double air;
                if (num(st, "airing", &air) && air > 0) sbf(&stt, ", провітрювання ще %d хв", (int)ceil(air / 60));
                if (num(st, "warm", &air) && air > 0) sbf(&stt, ", «мені холодно» ще %d хв", (int)ceil(air / 60));
            }
            cJSON_ArrayForEach(u, cJSON_GetObjectItem(st, "user_defined"))
                if (str(u, "name") && num(u, "value", &v)) sbf(&stt, ", %s=%g", str(u, "name"), v);
            sbf(&stt, "\n");
        }

        // --- розклади
        cJSON *ev;
        cJSON_ArrayForEach(ev, cJSON_GetObjectItem(c->sched, "events")) {
            double id;
            if (!num(ev, "id", &id) || gSchedNum >= MAX_SCHED) continue;
            char sk[24];
            snprintf(sk, sizeof(sk), "s%.0f", id);
            SeeLevel lv = seeLevel(seeKey(ci, sk));
            if (lv == SEE_HIDDEN) continue;
            IssuedSched *is = &gScheds[gSchedNum++];
            is->ctl = ci;
            is->id = id;
            is->ro = lv != SEE_CONTROL;

            // Розклад цілком — у незмінній частині: змінюється рідко
            double act = 1, temp = 0;
            num(ev, "startAction", &act);
            const char *kind = str(ev, "kind");
            if (kind && !strcmp(kind, "thermo") && num(ev, "temp", &temp)) {
                // «Термостат: задана температура» — на свій час замість заданої вдень / вночі
                const char *room = str(ev, "appLabel") ? str(ev, "appLabel") : (str(ev, "app") ? str(ev, "app") : "?");
                if (temp <= 5) sbf(&fx, "s%d розклад «%s» → термостат %s: не гріти; %s; ", gSchedNum,
                                   str(ev, "name") ? str(ev, "name") : "?", room,
                                   cJSON_IsFalse(cJSON_GetObjectItem(ev, "enabled")) ? "вимкнено" : "увімкнено");
                else sbf(&fx, "s%d розклад «%s» → термостат %s: задана %g °C; %s; ", gSchedNum,
                         str(ev, "name") ? str(ev, "name") : "?", room, temp,
                         cJSON_IsFalse(cJSON_GetObjectItem(ev, "enabled")) ? "вимкнено" : "увімкнено");
            } else
            sbf(&fx, "s%d розклад «%s» → %s, на початку %s; %s; ", gSchedNum, str(ev, "name") ? str(ev, "name") : "?",
                str(ev, "controlLabel") ? str(ev, "controlLabel") : "?", act ? "вмикає" : "вимикає",
                cJSON_IsFalse(cJSON_GetObjectItem(ev, "enabled")) ? "вимкнено" : "увімкнено");
            const char *rep = str(ev, "repeat");
            if (!rep || !strcmp(rep, "daily")) sbf(&fx, "щодня");
            else {
                cJSON *d;
                bool f = true;
                cJSON_ArrayForEach(d, cJSON_GetObjectItem(ev, "days"))
                    if (cJSON_IsNumber(d) && d->valueint >= 0 && d->valueint < 7) { sbf(&fx, f ? "%s" : ",%s", kDays[d->valueint]); f = false; }
            }
            const char *mode = str(ev, "timeMode");
            double dur = 0;
            if (mode && !strcmp(mode, "duration") && num(ev, "durationMinutes", &dur))
                sbf(&fx, " з %s, %g хв\n", str(ev, "startTime") ? str(ev, "startTime") : "?", dur);
            else
                sbf(&fx, " %s–%s\n", str(ev, "startTime") ? str(ev, "startTime") : "?", str(ev, "endTime") ? str(ev, "endTime") : "?");
            if (is->ro && withActions) { fx.n--; sbf(&fx, "; змінювати не можна\n"); }
        }
    }
    // Легенда — першою: незмінна частина починається однаково (legend — статична, ще під gMx)
    Sb all = {0};
    if (any && legend.text.p) sbf(&all, "%s.\n", legend.text.p);
    if (any && fx.p) sbf(&all, "%s", fx.p);
    free(legend.text.p);
    legend.text.p = NULL;
    free(fx.p);
    if (any && withWeather && seeWeather() && gWeather) sbf(&stt, "%s", gWeather);
    xSemaphoreGive(gMx);

    if (!any) { free(all.p); free(stt.p); return false; }
    *fixedPart = all.p;
    *statePart = stt.p;
    return true;
}

void ctrlSeeList(CtrlSeeCb cb, void *ctx) {
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int ci = 0; ci < gCtlNum; ci++) {
        Ctl *c = &gCtl[ci];
        cJSON *st;
        cJSON_ArrayForEach(st, cJSON_GetObjectItem(c->status, "status")) {
            const char *id = str(st, "id"), *label = str(st, "label");
            if (id && label) cb(ctx, seeKey(ci, id), c->name, label, typeName(typeOf(st, findById(listApps(c->list), id))));
        }
        cJSON *ev;
        cJSON_ArrayForEach(ev, cJSON_GetObjectItem(c->sched, "events")) {
            double id;
            if (!num(ev, "id", &id)) continue;
            char sk[24];
            snprintf(sk, sizeof(sk), "s%.0f", id);
            cb(ctx, seeKey(ci, sk), c->name, str(ev, "name") ? str(ev, "name") : "?", "розклад");
        }
    }
    xSemaphoreGive(gMx);
}

void ctrlWhisperHint(char *out, size_t size) {
    // Лише назви: вступний текст у підказці Whisper інколи «переписує» як розпізнану фразу
    // «Котра година» — перед назвами (серед них «Котел»), інакше Whisper чув «котла година»
    size_t n = strlcpy(out, "Котра година?", size);
    if (n >= size) n = size - 1;
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int ci = 0; ci < gCtlNum; ci++) {
        cJSON *st;
        cJSON_ArrayForEach(st, cJSON_GetObjectItem(gCtl[ci].status, "status")) {
            const char *label = str(st, "label");
            if (label && n + strlen(label) + 3 < size) n += snprintf(out + n, size - n, " %s,", label);
        }
    }
    xSemaphoreGive(gMx);
    if (n > 0 && out[n - 1] == ',') out[n - 1] = '.';
}

void ctrlPrint(void) {
    char *fx = NULL, *st = NULL;
    if (!ctrlDescribe(&fx, &st, true, true)) {
        printf("немає даних від контролера\n");
        return;
    }
    printf("--- застосунки\n%s--- стан\n%s", fx, st);
    free(fx);
    free(st);
}

// ---------------------------------------------------------------- виконання дій

static double round1(double v) {
    return round(v * 10) / 10;
}

static bool validTime(const char *s) {
    return s && strlen(s) == 5 && s[2] == ':' && s[0] >= '0' && s[0] <= '2' && s[1] >= '0' && s[1] <= '9' &&
           s[3] >= '0' && s[3] <= '5' && s[4] >= '0' && s[4] <= '9' && (s[0] < '2' || s[1] <= '3');
}

// Межі «від голосу»: термостат 5–30, таймер 1–240 хв, решта — не далі від поточного, ніж на
// max(|поточне|, 5) (тобто не більше ніж удвічі)
static bool settingAllowed(const char *type, const char *name, double cur, double val, char *why, size_t whySize) {
    if (!isfinite(val)) { snprintf(why, whySize, "не число"); return false; }
    if (!strcmp(type, "thermostat")) {
        if (val < 5 || val > 30) { snprintf(why, whySize, "%g поза межами 5–30 °C", val); return false; }
        return true;
    }
    if (!strcmp(type, "time_control_value")) {
        if (val < 1 || val > 240) { snprintf(why, whySize, "%g поза межами 1–240 хв", val); return false; }
        return true;
    }
    if (!strcmp(name, "SOC")) {
        if (val < 0 || val > 100) { snprintf(why, whySize, "%g поза межами 0–100 %%", val); return false; }
        return true;
    }
    double lim = fabs(cur) > 5 ? fabs(cur) : 5;
    if (fabs(val - cur) > lim) { snprintf(why, whySize, "%g — забагато від поточного %g", val, cur); return false; }
    return true;
}

// Свіжий застосунок з /api/apps/list (Q25: перед записом перечитуємо, щоб не затерти зміни)
static cJSON *freshApp(const char *base, const char *id, cJSON **root) {
    *root = getJson(base, "/api/apps/list");
    return *root ? cJSON_DetachItemViaPointer(listApps(*root), findById(listApps(*root), id)) : NULL;
}

// 200, POST_QUEUED або код помилки
static int postApp(const char *base, cJSON *app) {
    char *body = cJSON_PrintUnformatted(app);
    if (!body) return -1;
    char key[96];
    snprintf(key, sizeof(key), "app:%s", cJSON_GetStringValue(cJSON_GetObjectItem(app, "id")) ?: "?");
    int s = strlen(body) < 2000 ? postOrQueue(base, "/api/apps/add", body, key) : -2;   // контролер приймає до 2 КБ
    free(body);
    return s;
}

static bool execSchedule(const cJSON *a, int idx, bool dry, char *msg, size_t msgSize) {
    char base[CFG_URL_MAX];
    xSemaphoreTake(gMx, portMAX_DELAY);
    strcpy(base, gCtl[gScheds[idx].ctl].base);
    double id = gScheds[idx].id;
    xSemaphoreGive(gMx);

    cJSON *root = getJson(base, "/api/scheduler/list");
    cJSON *ev = NULL, *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(root, "events")) {
        double eid;
        if (num(it, "id", &eid) && eid == id) { ev = it; break; }
    }
    if (!ev) {
        cJSON_Delete(root);
        snprintf(msg, msgSize, "розклад s%d не знайдено на контролері", idx + 1);
        return false;
    }
    const char *name = str(ev, "name") ? str(ev, "name") : "?";
    Sb what = {0};

    cJSON *en = cJSON_GetObjectItem(a, "enabled");
    if (cJSON_IsBool(en)) {
        cJSON_ReplaceItemInObject(ev, "enabled", cJSON_CreateBool(cJSON_IsTrue(en)));
        sbf(&what, cJSON_IsTrue(en) ? " увімкнено" : " вимкнено");
    }
    const char *start = str(a, "start"), *end = str(a, "end");
    if (start) {
        if (!validTime(start)) { snprintf(msg, msgSize, "час «%s» неправильний", start); goto bad; }
        cJSON_ReplaceItemInObject(ev, "startTime", cJSON_CreateString(start));
        sbf(&what, " початок %s", start);
    }
    if (end) {
        if (!validTime(end)) { snprintf(msg, msgSize, "час «%s» неправильний", end); goto bad; }
        cJSON_ReplaceItemInObject(ev, "endTime", cJSON_CreateString(end));
        cJSON_ReplaceItemInObject(ev, "timeMode", cJSON_CreateString("end"));
        sbf(&what, " кінець %s", end);
    }
    double dur;
    if (num(a, "duration", &dur)) {
        if (dur < 1 || dur > 240) { snprintf(msg, msgSize, "тривалість %g хв поза межами 1–240", dur); goto bad; }
        cJSON_ReplaceItemInObject(ev, "durationMinutes", cJSON_CreateNumber((int)dur));
        cJSON_ReplaceItemInObject(ev, "timeMode", cJSON_CreateString("duration"));
        sbf(&what, " тривалість %d хв", (int)dur);
    }
    cJSON *days = cJSON_GetObjectItem(a, "days");
    if (cJSON_IsArray(days)) {
        int mask = 0;
        cJSON *d;
        cJSON_ArrayForEach(d, days) {
            if (!cJSON_IsNumber(d) || d->valueint < 0 || d->valueint > 6) { snprintf(msg, msgSize, "дні — числа 0–6"); goto bad; }
            mask |= 1 << d->valueint;
        }
        if (!mask) { snprintf(msg, msgSize, "порожній список днів"); goto bad; }
        cJSON *arr = cJSON_CreateArray();
        for (int i = 0; i < 7; i++) if (mask & (1 << i)) cJSON_AddItemToArray(arr, cJSON_CreateNumber(i));
        cJSON_ReplaceItemInObject(ev, "days", arr);
        cJSON_ReplaceItemInObject(ev, "repeat", cJSON_CreateString(mask == 0x7F ? "daily" : "custom"));
        sbf(&what, " дні змінено");
    }
    if (!what.p) { snprintf(msg, msgSize, "для розкладу «%s» не вказано, що змінити", name); goto bad; }

    bool ok = true;
    int s = 200;
    if (!dry) {
        char *body = cJSON_PrintUnformatted(root);
        s = body ? postOrQueue(base, "/api/scheduler/save", body, "scheduler") : -1;
        ok = s == 200 || s == POST_QUEUED;
        free(body);
    }
    snprintf(msg, msgSize, "%sрозклад «%s»:%s%s", dry ? "(перевірка) " : "", name, what.p,
             ok ? "" : " — контролер не прийняв");
    queueDescribe(s, msg);
    free(what.p);
    cJSON_Delete(root);
    return ok;

bad:
    free(what.p);
    cJSON_Delete(root);
    return false;
}

// ---------------------------------------------------------------- історія

// «РРРР-ММ-ДД ГГ:ХХ» (місцевий час) → час UNIX; false — не той формат
static bool parseLocal(const char *s, time_t *out) {
    struct tm t = {0};
    if (!s || sscanf(s, "%d-%d-%d %d:%d", &t.tm_year, &t.tm_mon, &t.tm_mday, &t.tm_hour, &t.tm_min) != 5) return false;
    t.tm_year -= 1900;
    t.tm_mon -= 1;
    t.tm_isdst = -1;
    *out = mktime(&t);
    return *out > 0;
}

bool ctrlHistory(const cJSON *a, double *value, time_t *when, char *msg, size_t msgSize) {
    const char *sid = str(a, "app"), *stat = str(a, "stat") ? str(a, "stat") : "at";
    int idx = sid && sid[0] == 'a' ? atoi(sid + 1) - 1 : -1;
    time_t from, to;
    if (idx < 0 || idx >= gAppNum) { snprintf(msg, msgSize, "немає застосунку «%s»", sid ? sid : "?"); return false; }
    if (cJSON_IsTrue(cJSON_GetObjectItem(a, "night"))) {
        // «Вночі» — остання ніч будинку (межі з контролера)
        int ns = 23, ne = 8;
        int64_t utc;
        ctrlLocalTime(&utc, &ns, &ne);
        lastNight(ns, ne, &from, &to);
    } else {
        if (!parseLocal(str(a, "from"), &from)) { snprintf(msg, msgSize, "час from має бути РРРР-ММ-ДД ГГ:ХХ"); return false; }
        if (!parseLocal(str(a, "to"), &to)) to = from;
    }
    if (to < from) { time_t x = to; to = from; from = x; }
    if (to - from > 3 * 86400) { snprintf(msg, msgSize, "проміжок довший за 3 доби"); return false; }
    {
        struct tm f, t;
        localtime_r(&from, &f);
        localtime_r(&to, &t);
        printf("ІСТОРІЯ %s %s: %02d.%02d %02d:%02d — %02d.%02d %02d:%02d\n", sid, stat, f.tm_mday, f.tm_mon + 1,
               f.tm_hour, f.tm_min, t.tm_mday, t.tm_mon + 1, t.tm_hour, t.tm_min);
    }

    // Ключ значення: у датчика — key, у термостата — перший параметр meta з ключем (температура)
    char base[CFG_URL_MAX], label[96] = "?";
    double key = 0;
    xSemaphoreTake(gMx, portMAX_DELAY);
    strcpy(base, gCtl[gApps[idx].ctl].base);
    cJSON *st = findById(cJSON_GetObjectItem(gCtl[gApps[idx].ctl].status, "status"), gApps[idx].id);
    if (st) {
        strlcpy(label, str(st, "label") ? str(st, "label") : "?", sizeof(label));
        if (!num(st, "key", &key)) {
            cJSON *m;
            cJSON_ArrayForEach(m, cJSON_GetObjectItem(st, "meta")) if (!key && num(m, "key", &key)) break;
        }
    }
    xSemaphoreGive(gMx);
    if (!key) { snprintf(msg, msgSize, "«%s» не має історії значень", label); return false; }

    // Дні — окремими файлами журналу контролера (зберігаються ~5 діб): сьогодні — «today»
    time_t now = time(NULL);
    struct tm today;
    localtime_r(&now, &today);
    int n = 0;
    double sum = 0, best = 0, bestDist = 1e18;
    time_t bestTs = 0;
    struct tm last;
    localtime_r(&to, &last);
    for (time_t day = from;; day += 86400) {
        struct tm d;
        localtime_r(&day, &d);
        bool lastDay = (d.tm_year == last.tm_year && d.tm_yday >= last.tm_yday) || d.tm_year > last.tm_year;
        char date[40], path[96];
        if (d.tm_year == today.tm_year && d.tm_yday == today.tm_yday) strcpy(date, "today");
        else snprintf(date, sizeof(date), "%02d%02d%02d", d.tm_mday, d.tm_mon + 1, d.tm_year % 100);
        snprintf(path, sizeof(path), "/api/apps/history?key=%.0f&date=%s", key, date);
        // Журнал контролер читає з SD — довше очікування (повтори, коли він зайнятий хмарою, — у getJsonT);
        // не відповів — так і сказати, а не «немає даних»
        cJSON *root = getJsonT(base, path, HISTORY_TIMEOUT_MS);
        if (!root) { snprintf(msg, msgSize, "контролер не віддав історію «%s», спробуйте ще раз", label); return false; }
        cJSON *p;
        cJSON_ArrayForEach(p, cJSON_GetObjectItem(root, "points")) {
            double ts, v, valid = 1;
            if (!num(p, "ts", &ts) || !num(p, "value", &v)) continue;
            num(p, "valid", &valid);
            if (!valid) continue;
            if (!strcmp(stat, "at")) {
                double dist = fabs(ts - (double)from);
                if (dist < bestDist && dist <= 1800) { bestDist = dist; best = v; bestTs = (time_t)ts; n = 1; }
                continue;
            }
            if (ts < from || ts > to) continue;
            sum += v;
            if (!n || (!strcmp(stat, "min") && v < best) || (!strcmp(stat, "max") && v > best)) { best = v; bestTs = (time_t)ts; }
            n++;
        }
        cJSON_Delete(root);
        if (lastDay) break;
    }
    if (!n) { snprintf(msg, msgSize, "«%s»: немає даних за цей час (історія — ~5 діб)", label); return false; }
    *value = !strcmp(stat, "avg") ? sum / n : best;
    *when = bestTs;
    struct tm w;
    localtime_r(when, &w);
    snprintf(msg, msgSize, "«%s» %s: %.1f о %02d:%02d (%d точок)", label, stat, *value, w.tm_hour, w.tm_min, n);
    return true;
}

bool ctrlExecute(const cJSON *a, bool dry, char *msg, size_t msgSize) {
    const char *op = str(a, "do");
    if (!op) { snprintf(msg, msgSize, "дія без «do»"); return false; }

    if (!strcmp(op, "schedule")) {
        const char *sid = str(a, "id");
        int idx = sid && sid[0] == 's' ? atoi(sid + 1) - 1 : -1;
        if (idx < 0 || idx >= gSchedNum) { snprintf(msg, msgSize, "немає розкладу «%s»", sid ? sid : "?"); return false; }
        if (gScheds[idx].ro) { snprintf(msg, msgSize, "змінювати цей розклад не дозволено на сторінці ноди"); return false; }
        return execSchedule(a, idx, dry, msg, msgSize);
    }

    const char *sid = str(a, "app");
    int idx = sid && sid[0] == 'a' ? atoi(sid + 1) - 1 : -1;
    if (idx < 0 || idx >= gAppNum) { snprintf(msg, msgSize, "немає застосунку «%s»", sid ? sid : "?"); return false; }
    bool ro = gApps[idx].ro;

    // Знімок застосунку (під блокуванням — копії, далі працюємо без нього)
    char base[CFG_URL_MAX], id[64], label[96] = "?", type[48];
    double key = 0;
    bool control = false, thermostat = false, night = false;
    cJSON *userDef = NULL;
    double mid = NAN, setDay = NAN, setNight = NAN;

    xSemaphoreTake(gMx, portMAX_DELAY);
    Ctl *c = &gCtl[gApps[idx].ctl];
    strcpy(base, c->base);
    strcpy(id, gApps[idx].id);
    cJSON *st = findById(cJSON_GetObjectItem(c->status, "status"), id);
    if (st) {
        cJSON *cfgItem = findById(listApps(c->list), id);
        strlcpy(label, str(st, "label") ? str(st, "label") : id, sizeof(label));
        strlcpy(type, typeOf(st, cfgItem), sizeof(type));
        control = hasControl(st, type, &key);
        thermostat = !strcmp(type, "thermostat");
        userDef = cJSON_Duplicate(cJSON_GetObjectItem(st, "user_defined"), true);
        // задана вдень / вночі — статус S3 з 2.0.1
        if (!num(st, "base", &setDay)) setDay = NAN;
        if (!num(st, "nbase", &setNight)) setNight = NAN;
        // Поточні межі термостата — з «Межі 20.9 - 21.5»
        cJSON *m;
        cJSON_ArrayForEach(m, cJSON_GetObjectItem(st, "meta")) {
            double lo, hi;
            if (str(m, "name") && !strcmp(str(m, "name"), "Межі") && str(m, "val") &&
                sscanf(str(m, "val"), "%lf - %lf", &lo, &hi) == 2) mid = (lo + hi) / 2;
        }
    }
    cJSON *lt = cJSON_GetObjectItem(gCtl[0].status, "localtime");
    night = cJSON_IsTrue(cJSON_GetObjectItem(lt, "night"));
    xSemaphoreGive(gMx);

    if (!st) { snprintf(msg, msgSize, "застосунку «%s» вже немає на контролері", id); return false; }
    if (ro) {
        cJSON_Delete(userDef);
        snprintf(msg, msgSize, "керувати «%s» не дозволено на сторінці ноди", label);
        return false;
    }
    const char *pre = dry ? "(перевірка) " : "";
    bool ok = false;
    int s = 200;      // 200 / POST_QUEUED — прийнято (або в черзі)
    char qkey[96];
#define SENT(expr) (dry || (s = (expr)) == 200 || s == POST_QUEUED)

    if (!strcmp(op, "on") || !strcmp(op, "off")) {
        bool on = !strcmp(op, "on");
        if (!control) snprintf(msg, msgSize, "«%s» не вмикається й не вимикається", label);
        else {
            char body[64];
            snprintf(body, sizeof(body), "{\"key\":%.0f,\"value\":%d}", key, on ? 1 : 0);
            snprintf(qkey, sizeof(qkey), "ctl:%.0f", key);
            ok = SENT(postOrQueue(base, "/api/controls/set", body, qkey));
            snprintf(msg, msgSize, "%s«%s» %s%s", pre, label, on ? "увімкнено" : "вимкнено", ok ? "" : " — контролер не відповів");
        }
    } else if (!strcmp(op, "airing")) {
        cJSON *onIt = cJSON_GetObjectItem(a, "on");
        bool on = !cJSON_IsFalse(onIt);
        if (!thermostat) snprintf(msg, msgSize, "«%s» — не термостат", label);
        else {
            char path[128];
            snprintf(path, sizeof(path), "/api/thermostat/airing?id=%s&on=%d", id, on ? 1 : 0);
            snprintf(qkey, sizeof(qkey), "air:%s", id);
            ok = SENT(postOrQueue(base, path, NULL, qkey));
            snprintf(msg, msgSize, "%s«%s»: провітрювання %s%s", pre, label, on ? "на 15 хв" : "скасовано",
                     ok ? "" : " — контролер не відповів");
        }
    } else if (!strcmp(op, "warm")) {
        cJSON *onIt = cJSON_GetObjectItem(a, "on");
        bool on = !cJSON_IsFalse(onIt);
        if (!thermostat) snprintf(msg, msgSize, "«%s» — не термостат", label);
        else {
            char path[128];
            snprintf(path, sizeof(path), "/api/thermostat/warm?id=%s&on=%d", id, on ? 1 : 0);
            snprintf(qkey, sizeof(qkey), "warm:%s", id);
            ok = SENT(postOrQueue(base, path, NULL, qkey));
            snprintf(msg, msgSize, "%s«%s»: підігрів %s%s", pre, label, on ? "на 1 °C (до 60 хв)" : "скасовано",
                     ok ? "" : " — контролер не відповів");
        }
    } else if (!strcmp(op, "set")) {
        const char *name = str(a, "setting");
        double val;
        char why[96];
        cJSON *u = NULL, *it;
        cJSON_ArrayForEach(it, userDef) if (name && str(it, "name") && !strcmp(str(it, "name"), name)) u = it;

        if (!name || !num(a, "value", &val)) snprintf(msg, msgSize, "«%s»: не вказано налаштування чи число", label);
        else if (thermostat) snprintf(msg, msgSize, "«%s»: температуру термостата змінює лише target", label);
        else if (u) {
            double cur = 0;
            num(u, "value", &cur);
            if (!settingAllowed(type, name, cur, val, why, sizeof(why))) snprintf(msg, msgSize, "«%s» %s: %s", label, name, why);
            else {
                char body[160];
                snprintf(body, sizeof(body), "{\"id\":\"%s\",\"%s\":%g}", id, name, val);
                snprintf(qkey, sizeof(qkey), "set:%s:%s", id, name);
                ok = SENT(postOrQueue(base, "/api/settings/set", body, qkey));
                snprintf(msg, msgSize, "%s«%s»: %s = %g%s", pre, label, name, val, ok ? "" : " — контролер не прийняв");
            }
        } else {
            cJSON *root;
            cJSON *app = freshApp(base, id, &root);
            cJSON *preset = cJSON_GetObjectItem(app, "preset");
            cJSON *p = name ? cJSON_GetObjectItem(preset, name) : NULL;
            if (!p || !cJSON_IsNumber(p)) snprintf(msg, msgSize, "«%s»: немає налаштування «%s»", label, name ? name : "?");
            else if (!settingAllowed(type, name, p->valuedouble, val, why, sizeof(why))) snprintf(msg, msgSize, "«%s» %s: %s", label, name, why);
            else {
                cJSON_SetNumberValue(p, val);
                ok = SENT(postApp(base, app));
                snprintf(msg, msgSize, "%s«%s»: %s = %g%s", pre, label, name, val, ok ? "" : " — контролер не прийняв");
            }
            cJSON_Delete(app);
            cJSON_Delete(root);
        }
    } else if (!strcmp(op, "target")) {
        double t;
        const char *period = str(a, "period");
        bool nightP = period && !strcmp(period, "night");
        if (!thermostat) snprintf(msg, msgSize, "«%s» — не термостат", label);
        else if (!num(a, "value", &t) || t < 10 || t > 28) snprintf(msg, msgSize, "«%s»: ціль має бути 10–28 °C", label);
        else if (isnan(setDay) || isnan(setNight))
            snprintf(msg, msgSize, "«%s»: контролер не віддає задану (потрібна прошивка S3 2.0.1)", label);
        else {
            // «Зроби 21» — щоб у кімнаті було 21 вже з морозною надбавкою: надбавку беремо з поточних меж
            // (середина меж − задана зараз) і віднімаємо; задана ≤ 5 °C («не гріти») — без надбавки
            double now = night ? setNight : setDay;
            double add = (!isnan(mid) && now > 5) ? mid - now : 0;
            if (add < 0) add = 0;   // задана вища за максимум компенсації
            double set = round1(t - add);
            if (set < 5) set = 5;
            if (set > 30) set = 30;
            char body[128];
            snprintf(body, sizeof(body), "{\"id\":\"%s\",\"%s\":%.1f}", id, nightP ? "nbase" : "base", set);
            snprintf(qkey, sizeof(qkey), "set:%s:%s", id, nightP ? "nbase" : "base");
            ok = SENT(postOrQueue(base, "/api/settings/set", body, qkey));
            if (add > 0.05)
                snprintf(msg, msgSize, "%s«%s»: %s задана %.1f °C (з надбавкою в мороз — %g)%s", pre, label,
                         nightP ? "нічна" : "денна", set, t, ok ? "" : " — контролер не прийняв");
            else
                snprintf(msg, msgSize, "%s«%s»: %s задана %.1f °C%s", pre, label, nightP ? "нічна" : "денна", set,
                         ok ? "" : " — контролер не прийняв");
        }
    } else {
        snprintf(msg, msgSize, "невідома дія «%s»", op);
    }
#undef SENT
    queueDescribe(s, msg);

    cJSON_Delete(userDef);
    return ok;
}
