// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "news.h"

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

#include "alarm.h"
#include "config.h"
#include "net.h"
#include "speaker.h"
#include "stt.h"

static const char *TAG = "news";

#define NEWS_MAX      60              // записів у кеші (3 стрічки × 20)
#define FEED_ITEMS    30              // з однієї стрічки
#define TITLE_MAX     240
#define LEAD_MAX      360
#define BODY_MAX      (512 * 1024)    // стрічка УП — ~72 КБ
#define KEEP_H        24              // старіші — з кешу геть
#define RETRY_S       300             // невдало — ще раз через 5 хв
#define HTTP_TIMEOUT  15000
#define EV_DONE       (1u << 0)

typedef struct {
    uint32_t id;           // хеш guid/link — щоб «вже казала» пережило оновлення стрічки
    time_t   ts;           // UTC; 0 — дату не розібрано
    bool     said;
    char     title[TITLE_MAX];
    char     lead[LEAD_MAX];
} NewsItem;

static NewsItem *gItems;               // PSRAM, відсортовано від найсвіжішої
static int gCount;
static SemaphoreHandle_t gMx;
static EventGroupHandle_t gEv;
static TaskHandle_t gTask;
static time_t gFetched;                // для показу
static int64_t gFetchedUs;             // для інтервалу (монотонний)
static char gErr[96];
static uint32_t gShown[NEWS_LIST_MAX]; // які id стоять за n1… в останньому newsDescribe
static int gShownN;

// ---------------------------------------------------------------- текст

static uint32_t fnv(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h;
}

static size_t putUtf8(char *o, unsigned cp) {
    if (cp < 0x80) { o[0] = cp; return 1; }
    if (cp < 0x800) { o[0] = 0xC0 | (cp >> 6); o[1] = 0x80 | (cp & 0x3F); return 2; }
    if (cp < 0x10000) { o[0] = 0xE0 | (cp >> 12); o[1] = 0x80 | ((cp >> 6) & 0x3F); o[2] = 0x80 | (cp & 0x3F); return 3; }
    o[0] = 0xF0 | (cp >> 18); o[1] = 0x80 | ((cp >> 12) & 0x3F); o[2] = 0x80 | ((cp >> 6) & 0x3F); o[3] = 0x80 | (cp & 0x3F);
    return 4;
}

// «&amp;» → «&» тощо; *p — на «&». Повертає довжину розібраної сутності (0 — не сутність)
static size_t entity(const char *p, const char *end, char *o, size_t *on) {
    static const struct { const char *n; unsigned cp; } kNamed[] = {
        { "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' }, { "apos", '\'' }, { "nbsp", ' ' },
        { "laquo", 0xAB }, { "raquo", 0xBB }, { "mdash", 0x2014 }, { "ndash", 0x2013 }, { "hellip", 0x2026 },
        { "rsquo", 0x2019 }, { "lsquo", 0x2018 }, { "ldquo", 0x201C }, { "rdquo", 0x201D }, { "bdquo", 0x201E },
    };
    const char *semi = memchr(p, ';', end - p < 12 ? end - p : 12);
    if (!semi) return 0;
    unsigned cp = 0;
    if (p[1] == '#') {
        cp = (p[2] == 'x' || p[2] == 'X') ? strtoul(p + 3, NULL, 16) : strtoul(p + 2, NULL, 10);
        if (!cp || cp > 0x10FFFF) return 0;
    } else {
        size_t n = semi - p - 1;
        for (size_t i = 0; i < sizeof(kNamed) / sizeof(kNamed[0]) && !cp; i++)
            if (strlen(kNamed[i].n) == n && !memcmp(p + 1, kNamed[i].n, n)) cp = kNamed[i].cp;
        if (!cp) return 0;
    }
    *on = putUtf8(o, cp);
    return semi - p + 1;
}

// Без CDATA, тегів і сутностей (двічі: у RSS HTML буває закодовано «&lt;p&gt;»), пробіли — одним.
// Не влазить — обрізати по слову з «…»
static void cleanText(const char *s, const char *e, char *out, size_t size) {
    size_t cap = e - s + 1;
    char *tmp = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM);
    if (!tmp || !size) { if (size) out[0] = 0; free(tmp); return; }
    // 1: CDATA і сутності
    size_t n = 0;
    for (const char *p = s; p < e; ) {
        if (e - p >= 9 && !memcmp(p, "<![CDATA[", 9)) { p += 9; continue; }
        if (e - p >= 3 && !memcmp(p, "]]>", 3)) { p += 3; continue; }
        char u[4];
        size_t un, used = *p == '&' ? entity(p, e, u, &un) : 0;
        if (used) { memcpy(tmp + n, u, un); n += un; p += used; continue; }
        tmp[n++] = *p++;
    }
    // 2: теги, ще раз сутності, пробіли
    size_t o = 0;
    bool space = true, cut = false;
    for (const char *p = tmp, *te = tmp + n; p < te; ) {
        if (*p == '<') {
            const char *gt = memchr(p, '>', te - p);
            if (gt) { p = gt + 1; if (!space) { if (o + 1 < size) out[o++] = ' '; space = true; } continue; }
        }
        char u[4];
        size_t un = 1, used = *p == '&' ? entity(p, te, u, &un) : 0;
        if (!used) { u[0] = *p; used = 1; }
        bool ws = un == 1 && (u[0] == ' ' || u[0] == '\n' || u[0] == '\r' || u[0] == '\t');
        p += used;
        if (ws) { if (!space) { if (o + 1 < size) out[o++] = ' '; space = true; } continue; }
        if (o + un + 1 > size) { cut = true; break; }
        memcpy(out + o, u, un);
        o += un;
        space = false;
    }
    free(tmp);
    while (o && out[o - 1] == ' ') o--;
    if (cut) {
        // «…» — 3 байти; по слову, якщо пробіл недалеко
        while (o && o + 4 > size) { o--; while (o && (out[o] & 0xC0) == 0x80) o--; }
        size_t sp = o;
        while (sp && out[sp - 1] != ' ') sp--;
        if (sp > o / 2) o = sp - 1;
        if (o + 4 <= size) { memcpy(out + o, "\xE2\x80\xA6", 3); o += 3; }
    }
    out[o] = 0;
}

// Вміст тегу між p і end: «<tag …>» … «</tag>»; NULL — немає
static const char *tagBody(const char *p, const char *end, const char *tag, const char **bodyEnd) {
    size_t tl = strlen(tag);
    for (const char *q = p; q && q < end; ) {
        q = memchr(q, '<', end - q);
        if (!q) return NULL;
        if ((size_t)(end - q) > tl + 1 && !memcmp(q + 1, tag, tl) && (q[tl + 1] == '>' || q[tl + 1] == ' ')) {
            const char *gt = memchr(q, '>', end - q);
            if (!gt || gt[-1] == '/') return NULL;   // порожній «<tag/>»
            char close[40];
            snprintf(close, sizeof(close), "</%s>", tag);
            const char *c = strstr(gt + 1, close);
            if (!c || c > end) return NULL;
            *bodyEnd = c;
            return gt + 1;
        }
        q++;
    }
    return NULL;
}

// ---------------------------------------------------------------- дата

static int64_t daysFromCivil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + doe - 719468;
}

static time_t mkUtc(int y, int mo, int d, int h, int mi, int s, int tzMin) {
    return (time_t)(daysFromCivil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s - tzMin * 60);
}

static int tzMinutes(const char *z) {
    if (!z || !*z || *z == 'Z' || !strncmp(z, "GMT", 3) || !strncmp(z, "UT", 2)) return 0;
    if (*z != '+' && *z != '-') return 0;
    int sign = *z == '-' ? -1 : 1, hh = 0, mm = 0;
    if (sscanf(z + 1, "%2d:%2d", &hh, &mm) < 2) sscanf(z + 1, "%2d%2d", &hh, &mm);
    return sign * (hh * 60 + mm);
}

// RSS: «Sat, 12 Dec 2026 06:52:00 +0200»; Atom: «2026-12-12T06:52:00+02:00»
static time_t parseDate(const char *s) {
    static const char *const kMon = "JanFebMarAprMayJunJulAugSepOctNovDec";
    int y, mo, d, h, mi, sec = 0;
    char mon[4] = "", zone[8] = "";
    if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d%7s", &y, &mo, &d, &h, &mi, &sec, zone) >= 5)
        return mkUtc(y, mo, d, h, mi, sec, tzMinutes(zone));
    const char *c = strchr(s, ',');
    if (c) s = c + 1;
    if (sscanf(s, "%d %3s %d %d:%d:%d %7s", &d, mon, &y, &h, &mi, &sec, zone) < 5) return 0;
    const char *m = strstr(kMon, mon);
    if (!m || !mon[0]) return 0;
    return mkUtc(y, (int)(m - kMon) / 3 + 1, d, h, mi, sec, tzMinutes(zone));
}

// ---------------------------------------------------------------- завантаження

// GET з переходом за переадресацією; тіло в PSRAM (free) або NULL, причина — у err
static char *httpGet(const char *url, size_t *lenOut, char *err, size_t errSize) {
    esp_http_client_config_t cfg = { .url = url, .timeout_ms = HTTP_TIMEOUT, .buffer_size = 2048,
                                     .user_agent = "Mozilla/5.0 (compatible; Klavdia voice node)" };
    if (!strncmp(url, "https:", 6)) cfg.crt_bundle_attach = esp_crt_bundle_attach;
    esp_http_client_handle_t h = esp_http_client_init(&cfg);
    if (!h) { snprintf(err, errSize, "бракує пам'яті"); return NULL; }
    char *buf = NULL;
    int code = 0;
    for (int redir = 0; ; redir++) {
        esp_err_t oe = esp_http_client_open(h, 0);
        if (oe != ESP_OK) { snprintf(err, errSize, "з'єднання: %s", esp_err_to_name(oe)); break; }
        if (esp_http_client_fetch_headers(h) < 0) { snprintf(err, errSize, "немає відповіді"); break; }
        code = esp_http_client_get_status_code(h);
        if ((code == 301 || code == 302 || code == 303 || code == 307 || code == 308) && redir < 3) {
            esp_http_client_set_redirection(h);
            esp_http_client_close(h);
            continue;
        }
        if (code != 200) { snprintf(err, errSize, "HTTP %d", code); break; }
        size_t cap = 32 * 1024, n = 0;
        buf = heap_caps_malloc(cap + 1, MALLOC_CAP_SPIRAM);
        while (buf) {
            if (n == cap) {
                if (cap >= BODY_MAX) break;   // далі — обрізано; розбере, що встигло
                char *nb = heap_caps_realloc(buf, cap * 2 + 1, MALLOC_CAP_SPIRAM);
                if (!nb) break;
                buf = nb;
                cap *= 2;
            }
            int r = esp_http_client_read(h, buf + n, cap - n);
            if (r < 0) { free(buf); buf = NULL; snprintf(err, errSize, "обрив читання"); break; }
            if (r == 0) break;
            n += r;
        }
        if (buf) { buf[n] = 0; *lenOut = n; }
        break;
    }
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
    return buf;
}

// Записи стрічки (RSS <item> або Atom <entry>) → items; повертає кількість
static int parseFeed(const char *xml, size_t len, NewsItem *items, int max) {
    bool atom = !strstr(xml, "<item");
    const char *open = atom ? "<entry" : "<item", *close = atom ? "</entry>" : "</item>";
    int n = 0;
    for (const char *p = strstr(xml, open); p && n < max; p = strstr(p, open)) {
        const char *e = strstr(p, close);
        if (!e) break;
        const char *be;
        NewsItem *it = &items[n];
        memset(it, 0, sizeof(*it));
        const char *b = tagBody(p, e, "title", &be);
        if (b) cleanText(b, be, it->title, sizeof(it->title));
        if (!it->title[0]) { p = e; continue; }
        if ((b = tagBody(p, e, "description", &be)) || (b = tagBody(p, e, "summary", &be)))
            cleanText(b, be, it->lead, sizeof(it->lead));
        if (!it->lead[0] && (b = tagBody(p, e, "content:encoded", &be))) {
            // Опису немає — перший абзац повного тексту
            const char *pe = strstr(b, "</p>");
            cleanText(b, pe && pe < be ? pe : be, it->lead, sizeof(it->lead));
        }
        char date[48] = "";
        if ((b = tagBody(p, e, atom ? "updated" : "pubDate", &be)) ||
            (b = tagBody(p, e, "published", &be)) || (b = tagBody(p, e, "dc:date", &be)))
            snprintf(date, sizeof(date), "%.*s", (int)(be - b < 47 ? be - b : 47), b);
        it->ts = parseDate(date);
        if ((b = tagBody(p, e, atom ? "id" : "guid", &be)) || (b = tagBody(p, e, "link", &be)))
            it->id = fnv(b, be - b);
        else
            it->id = fnv(it->title, strlen(it->title));
        n++;
        p = e;
    }
    return n;
}

static int byTimeDesc(const void *a, const void *b) {
    time_t x = ((const NewsItem *)a)->ts, y = ((const NewsItem *)b)->ts;
    return x < y ? 1 : x > y ? -1 : 0;
}

// Нові записи — у кеш (вже озвучені лишаються озвученими), старі за KEEP_H — геть
static void merge(const NewsItem *in, int n) {
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 0; i < n; i++) {
        int k = 0;
        while (k < gCount && gItems[k].id != in[i].id) k++;
        if (k < gCount) {
            bool said = gItems[k].said;
            gItems[k] = in[i];
            gItems[k].said = said;
        } else if (gCount < NEWS_MAX) {
            gItems[gCount++] = in[i];
        } else {
            // Повно — замість найстарішої, якщо ця свіжіша
            int old = 0;
            for (int j = 1; j < gCount; j++) if (gItems[j].ts < gItems[old].ts) old = j;
            if (in[i].ts > gItems[old].ts) gItems[old] = in[i];
        }
    }
    time_t edge = time(NULL) - KEEP_H * 3600;
    int w = 0;
    for (int i = 0; i < gCount; i++) if (!gItems[i].ts || gItems[i].ts >= edge) gItems[w++] = gItems[i];
    gCount = w;
    qsort(gItems, gCount, sizeof(NewsItem), byTimeDesc);
    xSemaphoreGive(gMx);
}

// Адреси з налаштування: через пробіл, кому чи новий рядок
static int splitUrls(const char *s, char out[][CFG_URL_MAX], int max) {
    int n = 0;
    while (*s && n < max) {
        while (*s == ' ' || *s == ',' || *s == '\n' || *s == '\r' || *s == '\t') s++;
        size_t l = strcspn(s, " ,\n\r\t");
        if (!l) break;
        if (l < CFG_URL_MAX && (!strncmp(s, "http://", 7) || !strncmp(s, "https://", 8)))
            snprintf(out[n++], CFG_URL_MAX, "%.*s", (int)l, s);
        s += l;
    }
    return n;
}

static bool fetchAll(const char *urls) {
    char list[NEWS_URLS_MAX][CFG_URL_MAX];
    int nu = splitUrls(urls, list, NEWS_URLS_MAX);
    NewsItem *tmp = heap_caps_malloc(FEED_ITEMS * sizeof(NewsItem), MALLOC_CAP_SPIRAM);
    if (!tmp) return false;
    int okFeeds = 0, total = 0;
    char err[sizeof(gErr)] = "";
    for (int i = 0; i < nu; i++) {
        int64_t t0 = esp_timer_get_time();
        size_t len = 0;
        char e[48] = "";
        char *xml = httpGet(list[i], &len, e, sizeof(e));
        int n = xml ? parseFeed(xml, len, tmp, FEED_ITEMS) : 0;
        free(xml);
        if (n) {
            merge(tmp, n);
            okFeeds++;
            total += n;
            ESP_LOGI(TAG, "стрічка %d: %d новин, %u КБ за %lld мс", i + 1, n, (unsigned)(len / 1024),
                     (esp_timer_get_time() - t0) / 1000);
        } else {
            snprintf(err, sizeof(err), "стрічка %d: %s", i + 1, e[0] ? e : "новин не знайдено");
            ESP_LOGW(TAG, "%s", err);
        }
    }
    free(tmp);
    xSemaphoreTake(gMx, portMAX_DELAY);
    strlcpy(gErr, err, sizeof(gErr));
    if (okFeeds) {
        gFetched = time(NULL);
        gFetchedUs = esp_timer_get_time();
    }
    xSemaphoreGive(gMx);
    return okFeeds > 0;
}

// Клавдія зайнята — фонове оновлення почекає (запит на вимогу — ні)
static bool busy(void) {
    return sttBusy() || sttRecording() || spkActive(3000) || alarmRinging();
}

static void newsTask(void *arg) {
    char urls[NEWS_URLS_LEN] = "";
    int64_t next = esp_timer_get_time() + 30LL * 1000000;   // після старту — дати мережі й контролеру зібратись
    for (;;) {
        bool asked = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(30 * 1000)) > 0;
        VoiceConfig *c = configLock();
        bool changed = strcmp(urls, c->newsUrls) != 0;
        if (changed) strlcpy(urls, c->newsUrls, sizeof(urls));
        int every = c->newsMin;
        configUnlock(false);
        int64_t now = esp_timer_get_time();
        if (changed) {
            // Інші джерела — старі записи геть, забрати одразу
            xSemaphoreTake(gMx, portMAX_DELAY);
            gCount = 0;
            gFetchedUs = 0;
            gFetched = 0;
            gErr[0] = 0;
            xSemaphoreGive(gMx);
            if (now > 30LL * 1000000) next = now;
        }
        if (!asked && (now < next || busy())) continue;
        NetStatus st;
        netGetStatus(&st);
        if (!urls[0] || !st.staConnected) {
            next = now + 60LL * 1000000;
        } else {
            bool ok = fetchAll(urls);
            next = esp_timer_get_time() + (int64_t)(ok ? every * 60 : RETRY_S) * 1000000;
        }
        xEventGroupSetBits(gEv, EV_DONE);
    }
}

// ---------------------------------------------------------------- для ШІ, сторінки й консолі

int newsDescribe(char *out, size_t size, int leads, bool unsaidOnly, int max) {
    if (!size) return 0;
    out[0] = 0;
    if (max > NEWS_LIST_MAX) max = NEWS_LIST_MAX;
    time_t now = time(NULL), edge = now - NEWS_WINDOW_H * 3600;
    struct tm today;
    localtime_r(&now, &today);
    size_t o = 0;
    int n = 0;
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 0; i < gCount && n < max && o + 32 < size; i++) {
        const NewsItem *it = &gItems[i];
        if ((it->ts && it->ts < edge) || (unsaidOnly && it->said)) continue;
        char when[24] = "";
        if (it->ts) {
            struct tm t;
            localtime_r(&it->ts, &t);
            snprintf(when, sizeof(when), "%s%02d:%02d ", t.tm_yday != today.tm_yday ? "вчора " : "", t.tm_hour, t.tm_min);
        }
        gShown[n] = it->id;
        n++;
        int w = snprintf(out + o, size - o, "n%d %s%s%s\n", n, when, it->title, it->said ? " · вже казала" : "");
        if (w < 0 || (size_t)w >= size - o) { out[o] = 0; n--; break; }
        o += w;
        if ((leads == 2 || (leads == 1 && it->said)) && it->lead[0]) {
            w = snprintf(out + o, size - o, "   %s\n", it->lead);
            if (w < 0 || (size_t)w >= size - o) { out[o] = 0; break; }
            o += w;
        }
    }
    gShownN = n;
    xSemaphoreGive(gMx);
    return n;
}

void newsMarkSaid(const cJSON *ids) {
    const cJSON *e;
    int marked = 0;
    xSemaphoreTake(gMx, portMAX_DELAY);
    cJSON_ArrayForEach(e, ids) {
        const char *s = cJSON_GetStringValue(e);
        int k = s && (s[0] == 'n' || s[0] == 'N') ? atoi(s + 1) : (cJSON_IsNumber(e) ? e->valueint : 0);
        if (k < 1 || k > gShownN) continue;
        for (int i = 0; i < gCount; i++)
            if (gItems[i].id == gShown[k - 1]) { gItems[i].said = true; marked++; break; }
    }
    xSemaphoreGive(gMx);
    if (marked) printf("НОВИНИ позначено озвученими: %d\n", marked);
}

bool newsEnsureFresh(int timeoutMs) {
    VoiceConfig *c = configLock();
    bool have = c->newsUrls[0] != 0;
    int every = c->newsMin;
    configUnlock(false);
    if (!have) return false;
    xSemaphoreTake(gMx, portMAX_DELAY);
    bool fresh = gFetchedUs && esp_timer_get_time() - gFetchedUs < (int64_t)every * 2 * 60 * 1000000;
    xSemaphoreGive(gMx);
    if (fresh) return true;
    printf("НОВИНИ кеш застарий — забираю зараз\n");
    xEventGroupClearBits(gEv, EV_DONE);
    xTaskNotifyGive(gTask);
    xEventGroupWaitBits(gEv, EV_DONE, pdFALSE, pdFALSE, pdMS_TO_TICKS(timeoutMs));
    xSemaphoreTake(gMx, portMAX_DELAY);
    fresh = gFetchedUs && esp_timer_get_time() - gFetchedUs < (int64_t)every * 2 * 60 * 1000000;
    xSemaphoreGive(gMx);
    return fresh;
}

void newsGetStatus(NewsStatus *st) {
    xSemaphoreTake(gMx, portMAX_DELAY);
    st->count = gCount;
    st->fetched = gFetched;
    strlcpy(st->error, gErr, sizeof(st->error));
    xSemaphoreGive(gMx);
}

void newsFetchNow(void) {
    if (gTask) xTaskNotifyGive(gTask);
}

void newsPrint(void) {
    NewsStatus st;
    newsGetStatus(&st);
    char at[24] = "ще ні";
    if (st.fetched) {
        struct tm t;
        localtime_r(&st.fetched, &t);
        strftime(at, sizeof(at), "%d.%m %H:%M", &t);
    }
    printf("новин у кеші: %d, оновлено: %s%s%s\n", st.count, at, st.error[0] ? ", помилка: " : "", st.error);
    char *buf = heap_caps_malloc(16 * 1024, MALLOC_CAP_SPIRAM);
    if (!buf) return;
    int n = newsDescribe(buf, 16 * 1024, 0, false, NEWS_LIST_MAX);
    printf("свіжі за %d год (%d):\n%s", NEWS_WINDOW_H, n, buf);
    free(buf);
}

esp_err_t newsInit(void) {
    gItems = heap_caps_calloc(NEWS_MAX, sizeof(NewsItem), MALLOC_CAP_SPIRAM);
    gMx = xSemaphoreCreateMutex();
    gEv = xEventGroupCreate();
    if (!gItems || !gMx || !gEv) return ESP_ERR_NO_MEM;
    // Стек у PSRAM (на flash задача не пише), пріоритет нижчий за решту
    if (xTaskCreatePinnedToCoreWithCaps(newsTask, "news", 8 * 1024, NULL, 1, &gTask, 0, MALLOC_CAP_SPIRAM) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}
