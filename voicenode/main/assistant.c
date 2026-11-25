// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#include "assistant.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "cJSON.h"

#include "config.h"
#include "ctrl.h"
#include "https.h"
#include "speaker.h"
#include "stt.h"
#include "esp_heap_caps.h"
#include "alarm.h"
#include "display.h"
#include "remind.h"
#include "led.h"


#define RESP_MAX      (16 * 1024)
#define MAX_TOKENS    2000         // відповідь разом із «міркуваннями» gpt-oss (~400); бріф і стан — довгі
#define FRESH_WAIT_MS 3000         // стан контролера після WAKE — якщо ще не прийшов
#define EXTRA_MAX     (400 + REMIND_MAX * 200 + 600)   // будильники, нагадування з календарем

// Інструкція для ШІ — частинами (токени: кирилиця дорога, а безкоштовний ліміт Groq — 8 тис./хв і 200 тис./добу).
// Основа йде завжди; решта — лише коли фраза про це (askParts). Незмінна частина — перша: Groq кешує
// однаковий початок, а токени з кешу не рахуються в ліміт
static const char *kCore =
    "Ти — Клавдія, голосова помічниця розумного будинку. Фразу розпізнано автоматично, можливі помилки — тлумач "
    "за звучанням і змістом («котла година» = «котра година»). Нижче — застосунки контролера (a1…) і розклади (s1…); "
    "стан — у повідомленні користувача.\n"
    "Поверни ЛИШЕ JSON {\"actions\":[…],\"reply\":\"…\"}.\n"
    "Правила: лише id зі списку й лише дозволені дії, нічого не вигадуй. Питання про стан — відповідь з даних, "
    "actions порожній; підходять кілька застосунків (напр. «Інвертор» і «Батарея інвертора») — бери той, де є значення, "
    "«немає даних» — лише коли значення немає в жодному. Не зрозуміла або такого немає — actions порожній, коротко скажи "
    "чому. Ні команди, ні питання — actions порожній, \"listen\":true, reply: на звертання, привітання чи «е-е» — "
    "«Слухаю.», на обірвані чи безглузді слова — «Не почула, повторіть.».\n"
    "reply — одне коротке речення грамотною українською, жіночий рід, числа цифрами, без емодзі й ідентифікаторів "
    "(aN, sN, bN, rN); показники — до десятих (11.26 → 11.3), одиниці словом («градуса»). Зроблене — «Увімкнула полив "
    "газону.», «Встановила в спальні 22 градуси.»; питання — «У залі 21.5 градуса.».\n";

// Відповіді англійською (налаштування replyLang = en): розпізнавання, інструкції й контекст лишаються
// українськими — змінюється лише мова reply і текстів нагадувань
static const char *kReplyEn =
    "LANGUAGE: the \"reply\" field (and reminder \"text\") MUST be in ENGLISH, even though these instructions, "
    "the data and the user's phrase are Ukrainian. Never answer in Ukrainian. Translate the Ukrainian sample phrases "
    "above: «Немає даних.» → «No data.», «Слухаю.» → «Listening.», «Не почула, повторіть.» → «I didn't catch that, "
    "please repeat.», «Увімкнула полив газону.» → «Turned on the lawn watering.», «Встановила в спальні 22 градуси.» → "
    "«Set the bedroom to 22 degrees.», «У залі 21.5 градуса.» → «It is 21.5 degrees in the living room.», "
    "«На сьогодні нагадувань немає.» → «No reminders for today.». Translate app and room names too; keep {v}/{t} as is. "
    "One short sentence, numbers as digits, no emoji.\n";

// Команда (не запитання): дії з застосунками й розкладами
static const char *kActCtl =
    "Дії з застосунками — лише ті, що є в «можна»:\n"
    "{\"do\":\"on\"|\"off\",\"app\":\"aN\"}; {\"do\":\"set\",\"app\":\"aN\",\"setting\":\"<назва>\",\"value\":<число>};\n"
    "термостат: {\"do\":\"target\",\"app\":\"aN\",\"value\":<°C>,\"period\":\"day\"|\"night\"} — бажана температура; "
    "{\"do\":\"airing\",\"app\":\"aN\",\"on\":true|false} — провітрювання 15 хв (не гріє); "
    "{\"do\":\"warm\",\"app\":\"aN\",\"on\":true|false} — «мені холодно»: +1 градус до 60 хв, налаштування не змінюються "
    "(кімнату не названо — actions порожній, перепитай, де холодно);\n"
    "{\"do\":\"schedule\",\"id\":\"sN\",\"enabled\":true|false,\"start\":\"ГГ:ХХ\",\"end\":\"ГГ:ХХ\",\"duration\":<хв>,"
    "\"days\":[0-6, 0 — неділя]} — лише змінені поля наявного розкладу, нових не створюй.\n"
    "Неоднозначно — найімовірніше; «вимкни полив» без уточнення — вимкни всі увімкнені поливи.\n";

// Гучність, яскравість, нічник — дії самої Клавдії
static const char *kActLocal =
    "Дії самої Клавдії: {\"do\":\"volume\",\"value\":0-100|\"change\":±N} — гучність («гучніше/тихіше» — ±20); "
    "{\"do\":\"brightness\",\"value\":0-100|\"change\":±N,\"period\":\"day\"|\"night\"} — яскравість дисплея чи "
    "циферблата (period — лише якщо названо «вдень»/«вночі»; «яскравіше/тьмяніше» — ±20, «мінімальна» — 0, "
    "«максимальна» — 100); {\"do\":\"light\",\"color\":\"white\"|\"warm\"|\"red\"|\"orange\"|\"yellow\"|\"green\"|"
    "\"cyan\"|\"blue\"|\"purple\"|\"pink\",\"brightness\":1-100,\"seconds\":N} — підсвітка / нічник світлодіодом Клавдії "
    "(лише названі поля: без кольору — білий, без яскравості — на повну, без часу — 30 с; «на 2 хвилини» — 120). "
    "Про нічник у reply нічого не кажи.\n";

// Будильник і брифінг
static const char *kAlarm =
    "Будильник: {\"do\":\"alarm_set\",\"time\":\"ГГ:ХХ\",\"days\":[1,2,3,4,5]} (days — 0=нд…6=сб; без days — разовий, "
    "найближчі ГГ:ХХ); {\"do\":\"alarm_in\",\"minutes\":N}; {\"do\":\"alarm_off\",\"id\":\"bN\"|\"all\"}; "
    "{\"do\":\"alarm_stop\"} — вимкнути той, що дзвонить; {\"do\":\"alarm_snooze\",\"minutes\":N} (без числа — 10); "
    "{\"do\":\"alarm_volume\",\"value\":5..100}. Коли «БУДИЛЬНИК ЗАРАЗ ДЗВОНИТЬ»: «вимкни», «досить», «встаю» — "
    "alarm_stop, «ще трохи», «відклади» — alarm_snooze.\n"
    "Брифінг («короткий бріф», «зведення», після alarm_stop): reply до 5 коротких речень — привітання за порою доби, "
    "«Зараз ГГ:ХХ», температура надворі (вуличний датчик), прогноз на сьогодні, заряд батареї інвертора, активні "
    "тривоги коротко, нагадування з рядка «Нагадування на сьогодні попереду», якщо є.\n";

// Історія значень
static const char *kHistory =
    "Минуле: {\"do\":\"history\",\"app\":\"aN\",\"stat\":\"at\"|\"min\"|\"max\"|\"avg\",\"from\":\"РРРР-ММ-ДД ГГ:ХХ\","
    "\"to\":\"РРРР-ММ-ДД ГГ:ХХ\"} — для будь-якого aN (історія ~5 діб, крок 10 хв): at — на момент from, min/max/avg — "
    "за проміжок. У reply — {v} замість значення і {t} замість часу (напр. «Найнижча температура вночі була {v} °C о "
    "{t}.»), числа підставить пристрій. «Вночі» / «за ніч» — from і to рівно з рядка «Остання ніч»; «опівдні» — 12:00; "
    "інші дати — від «Зараз». Мінімум, максимум, середнє, «яка була» — ЗАВЖДИ history, не «немає даних»; місце не "
    "назване — вуличний датчик температури; період не названий — від 00:00 сьогодні до «Зараз».\n";

// Погода (разом із прогнозом у стані)
static const char *kWeather =
    "Погода: майбутнє — з «Прогноз погоди»; температура надворі зараз — вуличний датчик, умови зараз — рядок «Зараз» "
    "прогнозу. Дощ/сніг за шансом: ≥60% — «буде», 30–59% — «можливий», <30% — «навряд»; для частини доби — її рядок. "
    "Дня немає в прогнозі — скажи, що прогнозу немає. Вітер — у метрах за секунду.\n";

// Нагадування — лише коли фраза про них (remindAbout): ~600 токенів у кожному запиті з'їдали ліміт
static const char *kRemind =
    "Нагадування (дії):\n"
    "{\"do\":\"remind_set\",\"time\":\"ГГ:ХХ\",\"date\":\"РРРР-ММ-ДД\",\"text\":\"…\"} — нагадування (date — лише якщо "
    "день названо: «завтра», «у п'ятницю», «20-го» — дату бери з рядка «Дні» стану; без date — найближчі ГГ:ХХ); "
    "{\"do\":\"remind_in\",\"minutes\":N,\"text\":\"…\"} — через N хв («через 2 години» — 120); text — що нагадати, "
    "як сказано, з великої літери, без «нагадай»/«запиши» (напр. «Подзвонити Михайлу»); "
    "{\"do\":\"remind_off\",\"id\":\"rN\"|\"all\"} або {\"do\":\"remind_off\",\"date\":\"РРРР-ММ-ДД\"} (усі на день) — "
    "прибрати; перенести — remind_off старого + remind_set нового;\n"
    "Перелік: «що я мав зробити», «мої справи», «які нагадування», «що на завтра» — перелічи за часом "
    "нагадування з рядка «Нагадування» на названий день (не названо — сьогодні), actions порожній: «О 09:00 було — "
    "оплатити рахунок; о 13:00 буде — подзвонити Михайлу.» (прозвучало — «було», попереду — «буде»; можна до 6 "
    "речень); на цей день немає — «На сьогодні нагадувань немає.» (або «На завтра…»). Підтвердження нового "
    "нагадування складе пристрій.\n";

typedef struct { const char *body; size_t len; } BodyCtx;

static bool writeBody(void *ctx) {
    BodyCtx *b = ctx;
    return httpsWrite(b->body, b->len);
}

static char *buildRequest(const char *model, const char *rules, const char *fixed, const char *state, const char *text,
                          bool deep) {
    size_t sysLen = strlen(rules) + strlen(fixed) + 32;
    size_t usrLen = strlen(state) + strlen(text) + 64;
    char *sys = malloc(sysLen), *usr = malloc(usrLen);
    if (!sys || !usr) { free(sys); free(usr); return NULL; }
    snprintf(sys, sysLen, "%sЗастосунки:\n%s", rules, fixed);
    snprintf(usr, usrLen, "Стан:\n%s\nФраза: «%s»", state, text);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "model", model);
    cJSON *msgs = cJSON_AddArrayToObject(root, "messages");
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", "system");
    cJSON_AddStringToObject(m, "content", sys);
    cJSON_AddItemToArray(msgs, m);
    m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", "user");
    cJSON_AddStringToObject(m, "content", usr);
    cJSON_AddItemToArray(msgs, m);
    cJSON *rf = cJSON_AddObjectToObject(root, "response_format");
    cJSON_AddStringToObject(rf, "type", "json_object");
    cJSON_AddNumberToObject(root, "temperature", 0);
    cJSON_AddNumberToObject(root, "max_completion_tokens", MAX_TOKENS);
    // gpt-oss: менше «міркувань» — швидше й дешевше за токенами; текст міркувань не потрібен
    if (strstr(model, "gpt-oss")) {
        cJSON_AddStringToObject(root, "reasoning_effort", deep ? "medium" : "low");
        cJSON_AddBoolToObject(root, "include_reasoning", false);
    }

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    free(sys);
    free(usr);
    return out;
}

// Відповідь — у консоль і в reply (для озвучення)
// Власні фрази Клавдії англійською (налаштування «Відповідати англійською»)
static const char *const kEn[][2] = {
    { "Слухаю.", "Listening." },
    { "Бракує пам'яті.", "Out of memory." },
    { "Контролер не відповідає.", "The controller is not responding." },
    { "Немає зв'язку з сервісом.", "No connection to the service." },
    { "Ключ сервісу не прийнято.", "The service key was not accepted." },
    { "Сервіс повернув помилку.", "The service returned an error." },
    { "Не зрозуміла відповідь сервісу.", "I could not understand the service reply." },
};

static const char *en_(const char *uk) {
    if (!cfgReplyEn()) return uk;
    for (size_t i = 0; i < sizeof(kEn) / sizeof(kEn[0]); i++)
        if (!strcmp(kEn[i][0], uk)) return kEn[i][1];
    return uk;
}

static void answer(char *reply, size_t size, const char *fmt, const char *text) {
    snprintf(reply, size, fmt, en_(text));
    printf("ВІДПОВІДЬ «%s»\n", reply);
}

// ---------------------------------------------------------------- ліміти й запасна модель

static time_t gMainUntil;   // основна модель вичерпала ліміт — до цього часу запити йдуть запасній

// Запит до моделі. Хвилинний ліміт з коротким очікуванням (≤15 с) — чекаємо і пробуємо ще раз
// (запит ~3 800 токенів, а хвилинний ліміт Groq — кілька таких: третя команда за хвилину чекала б)
static bool askModel(const char *url, const char *model, const char *rules, const char *fixed, const char *state,
                     const char *text, bool deep, char **resp, HttpsMeta *meta) {
    *resp = NULL;
    memset(meta, 0, sizeof(*meta));
    char *req = buildRequest(model, rules, fixed, state, text, deep);
    if (!req) return false;
    BodyCtx ctx = { req, strlen(req) };
    bool conn = httpsPost(url, "application/json", ctx.len, writeBody, &ctx, RESP_MAX, resp, meta);
    int wait = atoi(meta->retryAfter);
    if (conn && meta->status == 429 && wait >= 0 && wait <= 15) {
        printf("LLM ліміт на хвилину — чекаю %d с\n", wait + 1);
        free(*resp);
        *resp = NULL;
        vTaskDelay(pdMS_TO_TICKS((wait + 1) * 1000));
        conn = httpsPost(url, "application/json", ctx.len, writeBody, &ctx, RESP_MAX, resp, meta);
    }
    free(req);
    return conn;
}

// «try again in 1h2m3.5s» / «22m44.5s» / «450ms» → секунди (з округленням угору); -1 — не знайдено
static int parseWait(const char *msg) {
    const char *p = msg ? strstr(msg, "try again in ") : NULL;
    if (!p) return -1;
    p += 13;
    double total = 0;
    bool any = false;
    while (*p) {
        char *end;
        double v = strtod(p, &end);
        if (end == p) break;
        if (!strncmp(end, "ms", 2)) { total += v / 1000; end += 2; }
        else if (*end == 'h') { total += v * 3600; end++; }
        else if (*end == 'm') { total += v * 60; end++; }
        else if (*end == 's') { total += v; end++; }
        else break;
        any = true;
        p = end;
    }
    return any ? (int)(total + 0.999) : -1;
}

// Який ліміт вичерпано (з тексту помилки Groq: «…on tokens per day (TPD)…») і коли відновиться
static void limitInfo(const char *resp, const HttpsMeta *meta, char *kind, size_t size, time_t *until) {
    cJSON *root = resp ? cJSON_Parse(resp) : NULL;
    const char *msg = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(root, "error"), "message"));
    bool day = msg && strstr(msg, "per day");
    bool minute = msg && strstr(msg, "per minute");
    bool tokens = msg && strstr(msg, "tokens per");
    snprintf(kind, size, "%sліміт %s", day ? "денний " : minute ? "хвилинний " : "",
             tokens ? "токенів" : "запитів");
    int wait = parseWait(msg);
    if (wait < 0 && meta->retryAfter[0]) wait = atoi(meta->retryAfter);
    if (wait < 0) wait = 60;
    *until = time(NULL) + wait;
    cJSON_Delete(root);
}

// Час відновлення для озвучення: «16:05» або «16:05 завтра»
static void whenText(time_t t, char *out, size_t size) {
    time_t now = time(NULL);
    t += 59;   // хвилини — угору: не обіцяти раніше, ніж відновиться
    struct tm a, b;
    localtime_r(&t, &a);
    localtime_r(&now, &b);
    if (now < 1700000000) {   // годинник ще не синхронізовано — лише тривалість
        snprintf(out, size, "%ld хв", (long)((t - now + 59) / 60));
        return;
    }
    snprintf(out, size, "%02d:%02d%s", a.tm_hour, a.tm_min, a.tm_yday != b.tm_yday ? " завтра" : "");
}

// Гучність — дія самого вузла, не контролера
static bool doVolume(const cJSON *a, char *msg, size_t msgSize) {
    VoiceConfig *c = configLock();
    int v = c->volume;
    cJSON *abs = cJSON_GetObjectItem(a, "value"), *rel = cJSON_GetObjectItem(a, "change");
    if (cJSON_IsNumber(abs)) v = abs->valueint;
    else if (cJSON_IsNumber(rel)) v += rel->valueint;
    if (v < 5) v = 5;           // зовсім без звуку — Клавдію вже не почути
    if (v > 100) v = 100;
    c->volume = v;
    configUnlock(true);
    configSaveLater();   // stt має стек у PSRAM — сам писати flash не може
    spkSetVolume(v);
    snprintf(msg, msgSize, "гучність %d", v);
    return true;
}

// Яскравість дисплея — дія самого вузла: рівень поточного періоду (або названого: day / night)
static bool doBrightness(const cJSON *a, char *msg, size_t msgSize) {
    const char *period = cJSON_GetStringValue(cJSON_GetObjectItem(a, "period"));
    bool night = period ? !strcmp(period, "night") : displayIsNight();
    VoiceConfig *c = configLock();
    int *lv = night ? &c->brightNight : &c->brightDay;
    int v = *lv;
    cJSON *abs = cJSON_GetObjectItem(a, "value"), *rel = cJSON_GetObjectItem(a, "change");
    if (cJSON_IsNumber(abs)) v = abs->valueint;
    else if (cJSON_IsNumber(rel)) v += rel->valueint;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    *lv = v;
    configUnlock(true);
    configSaveLater();
    snprintf(msg, msgSize, "яскравість %s %d", night ? "вночі" : "вдень", v);
    return true;
}

// Підставити значення й час з історії в шаблон відповіді: {v} → «11.3», {t} → «03:40»
static void fillHistory(char *reply, size_t size, double v, time_t when) {
    char val[16], tim[8], out[STT_REPLY_MAX];
    snprintf(val, sizeof(val), "%.1f", v);
    struct tm w;
    localtime_r(&when, &w);
    snprintf(tim, sizeof(tim), "%02d:%02d", w.tm_hour, w.tm_min);
    size_t o = 0;
    for (const char *p = reply; *p && o + 16 < sizeof(out); ) {
        if (!strncmp(p, "{v}", 3)) { o += snprintf(out + o, sizeof(out) - o, "%s", val); p += 3; }
        else if (!strncmp(p, "{t}", 3)) { o += snprintf(out + o, sizeof(out) - o, "%s", tim); p += 3; }
        else out[o++] = *p++;
    }
    out[o] = 0;
    strlcpy(reply, out, size);
}

// Що саме спитали в історії: stat і назва застосунку (з повідомлення ctrlHistory: «Назва» …)
static void histInfo(const cJSON *a, const char *msg, char *stat, char *label) {
    const char *st = cJSON_GetStringValue(cJSON_GetObjectItem(a, "stat"));
    strlcpy(stat, st ? st : "at", 8);
    const char *b = strstr(msg, "«"), *e = b ? strstr(b + 2, "»") : NULL;
    label[0] = 0;
    if (b && e && e - b - 2 < 95) { memcpy(label, b + 2, e - b - 2); label[e - b - 2] = 0; }
}

// Відповідь про історію, коли ШІ не дало шаблону з {v}/{t}
static void histReply(char *reply, size_t size, const char *stat, const char *label) {
    bool temp = strstr(label, "емператур") != NULL;
    if (cfgReplyEn()) {
        const char *w = !strcmp(stat, "min") ? "the lowest value" : !strcmp(stat, "max") ? "the highest value"
                      : !strcmp(stat, "avg") ? "the average" : "the value";
        if (!strcmp(stat, "avg")) snprintf(reply, size, "%s: %s is {v}%s.", label, w, temp ? " degrees" : "");
        else snprintf(reply, size, "%s: %s was {v}%s at {t}.", label, w, temp ? " degrees" : "");
        return;
    }
    const char *what = !strcmp(stat, "min") ? "найнижче значення" : !strcmp(stat, "max") ? "найвище значення"
                     : !strcmp(stat, "avg") ? "середнє значення" : "значення";
    if (!strcmp(stat, "avg"))
        snprintf(reply, size, "%s: %s {v}%s.", label, what, temp ? " градуса" : "");
    else
        snprintf(reply, size, "%s: %s {v}%s о {t}.", label, what, temp ? " градуса" : "");
}

// Нічник — світлодіод самого вузла: колір (невідомий — білий, і про це сказати), яскравість, час (до 10 хв).
// note — що озвучити (порожньо — нічник мовчить: світло і є відповіддю)
#define LIGHT_SEC_DEF 30
#define LIGHT_SEC_MAX 600
static bool doLight(const cJSON *a, char *msg, size_t msgSize, char *note, size_t noteSize) {
    static const struct { const char *name, *ua; uint8_t r, g, b; } kColors[] = {
        { "white", "білий", 255, 255, 255 },   { "warm", "теплий білий", 255, 160, 60 },
        { "red", "червоний", 255, 0, 0 },       { "orange", "помаранчевий", 255, 100, 0 },
        { "yellow", "жовтий", 255, 200, 0 },    { "green", "зелений", 0, 255, 0 },
        { "cyan", "блакитний", 0, 200, 255 },   { "blue", "синій", 0, 0, 255 },
        { "purple", "фіолетовий", 160, 0, 255 }, { "pink", "рожевий", 255, 60, 140 },
    };
    const char *col = cJSON_GetStringValue(cJSON_GetObjectItem(a, "color"));
    size_t ci = 0;
    bool known = !col;
    for (size_t i = 0; col && i < sizeof(kColors) / sizeof(kColors[0]); i++)
        if (!strcmp(col, kColors[i].name)) { ci = i; known = true; break; }
    if (!known) snprintf(note, noteSize, "Такого кольору не знаю — увімкнула білий.");
    cJSON *br = cJSON_GetObjectItem(a, "brightness"), *sec = cJSON_GetObjectItem(a, "seconds");
    int pct = cJSON_IsNumber(br) ? br->valueint : 100;
    int s = cJSON_IsNumber(sec) && sec->valueint > 0 ? sec->valueint : LIGHT_SEC_DEF;
    if (s > LIGHT_SEC_MAX) s = LIGHT_SEC_MAX;
    if (!ledNight(kColors[ci].r, kColors[ci].g, kColors[ci].b, pct, s)) {
        snprintf(msg, msgSize, "світлодіода немає");
        return false;
    }
    snprintf(msg, msgSize, "нічник %s, %d%%, %d с", kColors[ci].ua, pct < 1 ? 1 : pct > 100 ? 100 : pct, s);
    return true;
}

// Будильник дзвонить, і фраза — «вимкни / досить / встаю…» (не «відклади»): ШІ на тестах то
// забувало бріф, то не розуміло, що вимикати, — тож без ШІ
static bool isAlarmStop(const char *t) {
    static const char *kStop[] = { "имкн", "осить", "стаю", "топ", "ихо", "амовкни", "ипни", "окей", "добре" };
    if (strstr(t, "ідклад") || strstr(t, "ще ")) return false;
    for (size_t i = 0; i < sizeof(kStop) / sizeof(kStop[0]); i++)
        if (strstr(t, kStop[i])) return true;
    return false;
}

// У фразі лише звертання («Клавдія.», «Клавдіє!») — без слів, крім слова активації
static bool onlyAddress(const char *t) {
    char w[64];
    while (*t) {
        size_t n = strcspn(t, " ,.!?;:-");
        if (n) {
            if (n >= sizeof(w)) return false;
            memcpy(w, t, n);
            w[n] = 0;
            if (!strstr(w, "лавді") && !strstr(w, "ЛАВДІ")) return false;
        }
        t += n;
        if (*t) t++;
    }
    return true;
}

// Мала літера для кирилиці UTF-8 (А–Я, Є, І, Ї, Ґ) і ASCII — для пошуку ключових слів
static void lowerUa(const char *in, char *out, size_t size) {
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && o + 3 < size; ) {
        if (p[0] == 0xD0 && p[1] >= 0x90 && p[1] <= 0x9F) { out[o++] = 0xD0; out[o++] = p[1] + 0x20; p += 2; }
        else if (p[0] == 0xD0 && p[1] >= 0xA0 && p[1] <= 0xAF) { out[o++] = 0xD1; out[o++] = p[1] - 0x20; p += 2; }
        else if (p[0] == 0xD0 && (p[1] == 0x84 || p[1] == 0x86 || p[1] == 0x87)) { out[o++] = 0xD1; out[o++] = p[1] + 0x10; p += 2; }
        else if (p[0] == 0xD2 && p[1] == 0x90) { out[o++] = 0xD2; out[o++] = 0x91; p += 2; }
        else if (*p >= 'A' && *p <= 'Z') { out[o++] = *p++ + 32; }
        else out[o++] = *p++;
    }
    out[o] = 0;
}

static bool hasAny(const char *t, const char *const *w) {
    for (; *w; w++) if (strstr(t, *w)) return true;
    return false;
}

// Запитання (а не команда): закінчується «?» або починається питальним словом, і немає слів-команд.
// Для запитання ШІ не отримує переліку дій і налаштувань — це найбільша частина запиту
static bool isQuestion(const char *t) {
    // Наказовий спосіб: «чи увімкнений полив?», «чи закриті двері?» — це запитання, тож не «увімк», «закри»
    static const char *const kCmd[] = { "увімкни", "вимкни", "включи", "виключи", "постав", "встанови", "зміни",
        "зроби", "збільш", "зменш", "підніми", "опусти", "провітри", "холодно", "тепліше", "прохолодніше", "запусти",
        "зупини", "відкрий", "закрий", "заряджай", "полий", "переведи", "додай", "прибери", "скасуй", "вмикай",
        "вимикай", NULL };
    static const char *const kAsk[] = { "як", "яка", "який", "яке", "які", "скільки", "чи", "де", "коли", "котра",
        "котрий", "що", "чому", "хто", "яким", "якою", NULL };
    if (hasAny(t, kCmd)) return false;
    size_t n = strlen(t);
    while (n && (t[n - 1] == ' ' || t[n - 1] == '.')) n--;
    if (n && t[n - 1] == '?') return true;
    const char *w = t;
    while (*w == ' ' || *w == ',') w++;
    size_t wl = strcspn(w, " ,.!?");
    for (const char *const *q = kAsk; *q; q++) if (strlen(*q) == wl && !strncmp(w, *q, wl)) return true;
    return false;
}

bool assistantHandle(const char *text, char *reply, size_t replySize, bool *listen) {
    reply[0] = 0;
    *listen = false;
    // Лише «Клавдія» — слухаємо далі без запиту до ШІ (запит — ~3 800 токенів ліміту)
    if (onlyAddress(text)) {
        *listen = true;
        answer(reply, replySize, "%s", "Слухаю.");
        return true;
    }
    if (alarmRinging() && isAlarmStop(text)) {
        cJSON *a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "do", "alarm_stop");
        bool handled;
        char msg[96];
        alarmAction(a, &handled, msg, sizeof(msg));
        cJSON_Delete(a);
        printf("ДІЯ ✓ %s (без ШІ) — далі бріф\n", msg);
        return assistantHandle("короткий бріф", reply, replySize, listen);
    }
    char url[CFG_URL_MAX], model[CFG_MODEL_MAX], fb[CFG_MODEL_MAX];
    VoiceConfig *c = configLock();
    strlcpy(url, c->llmUrl, sizeof(url));
    strlcpy(model, c->llmModel, sizeof(model));
    strlcpy(fb, c->llmFallback, sizeof(fb));
    bool act = c->ctrlActions;
    configUnlock(false);

    if (!ctrlWaitFresh(FRESH_WAIT_MS)) printf("ASK стан контролера не оновився вчасно — беру попередній\n");

    char *fixed = NULL, *state = NULL;
    bool weather = ctrlAboutWeather(text) || alarmRinging();
    if (weather) printf("ASK про погоду — додаю прогноз\n");
    // Які частини інструкції потрібні цій фразі
    char low[STT_TEXT_MAX * 2];
    lowerUa(text, low, sizeof(low));
    static const char *const kLocalW[] = { "гучн", "голосн", "тихіш", "яскрав", "тьмян", "дисплей", "екран",
        "циферблат", "підсвіт", "нічник", "ліхтарик", "світлодіод", NULL };
    static const char *const kAlarmW[] = { "будильн", "розбуд", "збуд", "встаю", "відклад", "досить", "бріф",
        "зведен", NULL };
    static const char *const kHistW[] = { "мінім", "максим", "найниж", "найвищ", "найтепл", "найхолод", "середн",
        "була", "було", "був ", "були", "вчора", "ночі", "за ніч", "опівдні", "зранку", "вранці", "звечора", "годину тому",
        "годин тому", "історі", NULL };
    bool question = isQuestion(low);
    bool brief = alarmRinging() || strstr(low, "бріф") || strstr(low, "зведен");
    bool full = remindAbout(text);
    bool local = hasAny(low, kLocalW), alarm = brief || hasAny(low, kAlarmW), hist = hasAny(low, kHistW);
    printf("ASK %s%s%s%s%s%s\n", question ? "запитання" : "команда", local ? ", Клавдія" : "", alarm ? ", будильник" : "",
           hist ? ", історія" : "", full ? ", нагадування" : "", weather ? ", погода" : "");
    size_t rl = strlen(kCore) + strlen(kActCtl) + strlen(kActLocal) + strlen(kAlarm) + strlen(kHistory) +
                strlen(kWeather) + strlen(kRemind) + 2 * strlen(kReplyEn) + 1;
    char *rules = heap_caps_malloc(rl, MALLOC_CAP_SPIRAM);
    if (!rules) {
        answer(reply, replySize, "%s", "Бракує пам'яті.");
        return false;
    }
    bool en = cfgReplyEn();
    snprintf(rules, rl, "%s%s%s%s%s%s%s%s%s", en ? kReplyEn : "", kCore, question ? "" : kActCtl, local ? kActLocal : "",
             alarm ? kAlarm : "", hist ? kHistory : "", weather ? kWeather : "", full ? kRemind : "", en ? kReplyEn : "");
    // reasoning_effort: low — для простого запитання (менше токенів); medium — для команди, історії й погоди
    // (на low модель не викликала history — «Немає даних», а дощ 80 % називала «можливим»)
    bool deep = !question || hist || weather;
    if (!ctrlDescribe(&fixed, &state, weather, !question)) {
        free(rules);
        answer(reply, replySize, "%s", "Контролер не відповідає.");
        return false;
    }
    // Будильники й нагадування — у стан (їх знає лише нода). Повний список нагадувань — лише коли
    // фраза про них (Q13: 30 нагадувань у кожному запиті з'їли б ліміт токенів), інакше — кількість
    char *extra = heap_caps_malloc(EXTRA_MAX, MALLOC_CAP_SPIRAM);
    if (extra) {
        alarmDescribe(extra, 400);
        size_t el = strlen(extra);
        remindDescribe(extra + el, EXTRA_MAX - el, full, brief);
        size_t sl = strlen(state);
        char *st2 = heap_caps_realloc(state, sl + strlen(extra) + 1, MALLOC_CAP_SPIRAM);
        if (st2) { strcpy(st2 + sl, extra); state = st2; }
        free(extra);
    }
    // Основна модель вичерпала ліміт — до його відновлення одразу запасна (без марного запиту).
    // Про перехід Клавдія каже один раз — на початку відповіді, якою він стався
    time_t now = time(NULL);
    bool haveFb = fb[0] && strcmp(fb, model);
    bool useFb = haveFb && gMainUntil > now;
    char note[256] = "", mainKind[48] = "";
    char *resp = NULL;
    HttpsMeta meta;
    bool conn = false;
    if (!useFb) {
        conn = askModel(url, model, rules, fixed, state, text, deep, &resp, &meta);
        if (conn && meta.status == 429) {
            limitInfo(resp, &meta, mainKind, sizeof(mainKind), &gMainUntil);
            char at[32];
            whenText(gMainUntil, at, sizeof(at));
            printf("LLM %s: вичерпано %s, відновиться ~%s\n", model, mainKind, at);
            if (haveFb) {
                snprintf(note, sizeof(note), "Вичерпано %s основної моделі, відновиться о %s, поки відповідаю запасною. ", mainKind, at);
                useFb = true;
                free(resp);
                resp = NULL;
            }
        } else if (conn && meta.status == 200) {
            gMainUntil = 0;
        }
    }
    if (useFb) {
        printf("LLM запасна модель %s\n", fb);
        conn = askModel(url, fb, rules, fixed, state, text, deep, &resp, &meta);
    }
    free(fixed);
    free(rules);
    free(state);

    if (!conn) {
        free(resp);
        answer(reply, replySize, "%s", "Немає зв'язку з сервісом.");
        return false;
    }

    bool ok = false, briefAfter = false;
    cJSON *root = meta.status == 200 ? cJSON_Parse(resp) : NULL;
    if (meta.status == 429) {
        // Вичерпано й останню доступну модель: який ліміт і коли відновиться
        char kind[48], at[32], mainAt[32];
        time_t until;
        limitInfo(resp, &meta, kind, sizeof(kind), &until);
        whenText(until, at, sizeof(at));
        printf("LLM %s: вичерпано %s, відновиться ~%s\n", useFb ? fb : model, kind, at);
        if (useFb && gMainUntil > now) {
            whenText(gMainUntil, mainAt, sizeof(mainAt));
            if (cfgReplyEn())
                snprintf(reply, replySize, "Both AI models are out of quota: the main one is back at %s, the backup at %s.",
                         mainAt, at);
            else
                snprintf(reply, replySize, "Вичерпано ліміти обох моделей: основна відновиться о %s, запасна — о %s.",
                         mainAt, at);
        } else if (cfgReplyEn()) {
            snprintf(reply, replySize, "The AI quota is used up; it will be back at %s.", at);
        } else {
            snprintf(reply, replySize, "Вичерпано %s, відновиться о %s.", kind, at);
        }
        printf("ВІДПОВІДЬ «%s»\n", reply);
        note[0] = 0;
    } else if (meta.status == 401) {
        printf("LLM ключ не прийнято (401)\n");
        answer(reply, replySize, "%s", "Ключ сервісу не прийнято.");
    } else if (!root) {
        printf("LLM помилка %d: %.300s\n", meta.status, resp ? resp : "");
        answer(reply, replySize, "%s", "Сервіс повернув помилку.");
    } else {
        cJSON *usage = cJSON_GetObjectItem(root, "usage");
        cJSON *cached = cJSON_GetObjectItem(cJSON_GetObjectItem(usage, "prompt_tokens_details"), "cached_tokens");
        printf("LLM %.1f с%s, токенів: запит %d (з кешу %d), відповідь %d; залишок %ld запитів/добу, %ld токенів/хв\n",
               meta.seconds, meta.reused ? " (з'єднання вже було)" : "",
               cJSON_GetObjectItem(usage, "prompt_tokens") ? cJSON_GetObjectItem(usage, "prompt_tokens")->valueint : -1,
               cJSON_IsNumber(cached) ? cached->valueint : 0,
               cJSON_GetObjectItem(usage, "completion_tokens") ? cJSON_GetObjectItem(usage, "completion_tokens")->valueint : -1,
               meta.remainRequests, meta.remainTokens);

        cJSON *choice = cJSON_GetArrayItem(cJSON_GetObjectItem(root, "choices"), 0);
        cJSON *content = cJSON_GetObjectItem(cJSON_GetObjectItem(choice, "message"), "content");
        cJSON *ans = cJSON_IsString(content) ? cJSON_Parse(content->valuestring) : NULL;
        cJSON *said = cJSON_GetObjectItem(ans, "reply");
        cJSON *actions = cJSON_GetObjectItem(ans, "actions");
        *listen = cJSON_IsTrue(cJSON_GetObjectItem(ans, "listen"));

        if (!ans) {
            printf("LLM відповідь не JSON: %.300s\n", cJSON_IsString(content) ? content->valuestring : "");
            answer(reply, replySize, "%s", "Не зрозуміла відповідь сервісу.");
        } else {
            // Дії: кожну перевіряє й виконує ctrl.c; невдалі — замінюють відповідь ШІ (Q17)
            char msg[256], failed[512] = "";
            bool haveHist = false;
            double histV = 0;
            time_t histT = 0;
            char histStat[8] = "at", histLabel[96] = "";
            int n = 0, bad = 0;
            bool stopped = false;   // вимкнули будильник, що дзвонив, — далі бріф
            int nLight = 0;         // дії «нічник»: коли лише вони — відповідь мовчки (світло і є відповіддю)
            char lightNote[96] = "";
            // Нагадування: підтвердження складає пристрій з того, що справді записано (день, час,
            // текст) — так одразу чути, якщо Whisper чи ШІ щось перекрутили
            char remSet[STT_REPLY_MAX / 2] = "";
            int remOps = 0, remOff = 0;
            cJSON *a;
            cJSON_ArrayForEach(a, actions) {
                n++;
                const char *op = cJSON_GetStringValue(cJSON_GetObjectItem(a, "do"));
                double hv = 0;
                time_t ht = 0;
                // «Вночі» / «за ніч» — межі останньої ночі бере пристрій: ШІ на тестах брало від опівночі
                // до зараз, хоч межі ночі були в стані готовим рядком
                if (op && !strcmp(op, "history") && (strstr(text, "ноч") || strstr(text, "ніч"))) {
                    cJSON_DeleteItemFromObject(a, "night");
                    cJSON_AddBoolToObject(a, "night", true);
                }
                bool alarmOp = false, remOp = false;
                bool alarmOk = alarmAction(a, &alarmOp, msg, sizeof(msg));
                bool remOk = !alarmOp && remindAction(a, &remOp, msg, sizeof(msg));
                if (alarmOp && alarmOk && op && !strcmp(op, "alarm_stop") && strstr(msg, "вимкнено")) stopped = true;
                if (remOp) {
                    remOps++;
                    if (remOk && strcmp(op, "remind_off")) {
                        size_t l = strlen(remSet);
                        snprintf(remSet + l, sizeof(remSet) - l, "%s%s", l ? "; " : "", msg);
                    } else if (remOk) remOff++;
                }
                bool done = alarmOp ? alarmOk
                          : remOp ? remOk
                          : op && !strcmp(op, "history") ? (ctrlHistory(a, &hv, &ht, msg, sizeof(msg)) &&
                                                             (haveHist = true, histV = hv, histT = ht,
                                                              histInfo(a, msg, histStat, histLabel), true))
                          : op && !strcmp(op, "volume") ? doVolume(a, msg, sizeof(msg))
                          : op && !strcmp(op, "light")  ? (nLight++, doLight(a, msg, sizeof(msg), lightNote, sizeof(lightNote)))
                          : op && !strcmp(op, "brightness") ? doBrightness(a, msg, sizeof(msg))
                                                        : ctrlExecute(a, !act, msg, sizeof(msg));
                printf("ДІЯ %s %s\n", done ? "✓" : "✗", msg);
                if (!done) {
                    bad++;
                    size_t l = strlen(failed);
                    snprintf(failed + l, sizeof(failed) - l, "%s%s", l ? "; " : "", msg);
                }
            }
            if (bad) {
                snprintf(reply, replySize, cfgReplyEn() ? "Failed: %s." : "Не вдалося: %s.", failed);
                printf("ВІДПОВІДЬ «%s»\n", reply);
            } else {
                strlcpy(reply, cJSON_IsString(said) ? said->valuestring : "", replySize);
                if (haveHist) {
                    // ШІ мало писати {v}/{t}; запасна модель вписувала числа сама (і хибні: «3.6 о 08:35»
                    // замість 3.4 о 06:21) — тоді речення складає пристрій
                    if (!strstr(reply, "{v}")) {
                        histReply(reply, replySize, histStat, histLabel);
                        printf("ІСТОРІЯ ШІ не поставило {v} — відповідь пристрою\n");
                    }
                    fillHistory(reply, replySize, histV, histT);
                }
                if (remSet[0]) {
                    // Лише нагадування — відповідь пристрою; були й інші дії — вона перед відповіддю ШІ
                    char llm[STT_REPLY_MAX];
                    strlcpy(llm, n > remOps ? reply : "", sizeof(llm));
                    snprintf(reply, replySize, "%s: %s.%s%s",
                             cfgReplyEn() ? (remOff ? "Reminder moved" : "Reminder set") : (remOff ? "Перенесла" : "Записала"),
                             remSet,
                             llm[0] ? " " : "", llm);
                }
                // Лише нічник — мовчки (вночі голос будить інших); невідомий колір — сказати про білий
                if (nLight && n == nLight) {
                    strlcpy(reply, lightNote, replySize);
                } else if (lightNote[0] && strlen(reply) + strlen(lightNote) + 2 < replySize) {
                    strcat(reply, " ");
                    strcat(reply, lightNote);
                }
                printf("ВІДПОВІДЬ «%s»%s\n", reply, n && !act ? " (керування вимкнено — лише перевірка)" : "");
            }
            ok = bad == 0;
            briefAfter = ok && stopped;
        }
        cJSON_Delete(ans);
    }
    cJSON_Delete(root);
    free(resp);
    // Перехід на запасну модель — на початку відповіді
    if (note[0]) {
        size_t nl = strlen(note), rl = strlen(reply);
        if (nl + rl < replySize) {
            memmove(reply + nl, reply, rl + 1);
            memcpy(reply, note, nl);
        }
    }
    // Після «вимкни» будильника — ранковий бріф: правило в інструкції ШІ ігнорувало (відповідало
    // лише «Вимкнула будильник.»), тож окремий запит «короткий бріф»
    if (briefAfter) {
        printf("БУДИЛЬНИК вимкнено голосом — бріф\n");
        return assistantHandle("короткий бріф", reply, replySize, listen);
    }
    return ok;
}
