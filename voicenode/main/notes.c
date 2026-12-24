// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include "notes.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "config.h"
#include "tts_cache.h"

static const char *TAG = "notes";

#define NOTES_FILE  CFG_BASE "/notes.json"
#define NOTES_TMP   CFG_BASE "/notes.tmp"

typedef struct {
    bool     used;
    uint32_t id;               // mN — не зсувається після видалення інших
    int64_t  at;               // коли записано (UTC); 0 — час ще не був відомий
    char     text[NOTES_TEXT_MAX];
} Note;

// PSRAM: 50 × ~150 Б — внутрішньої пам'яті на ноді обмаль
static Note *gList;
static uint32_t gNextId = 1;
static SemaphoreHandle_t gMx;
static volatile bool gSavePending;
static volatile time_t gClearUntil;   // чекаємо «так» на «Видалити всі пам'ятки?»

static bool timeValid(time_t t) {
    return t > 1700000000;
}

// ---------------------------------------------------------------- файл

static void saveJob(void) {
    vTaskDelay(pdMS_TO_TICKS(300));   // кілька змін поспіль — одним записом
    gSavePending = false;
    cJSON *root = cJSON_CreateObject();
    xSemaphoreTake(gMx, portMAX_DELAY);
    cJSON_AddNumberToObject(root, "next", gNextId);
    cJSON *items = cJSON_AddArrayToObject(root, "items");
    for (int i = 0; i < NOTES_MAX; i++) {
        const Note *n = &gList[i];
        if (!n->used) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "id", n->id);
        cJSON_AddNumberToObject(o, "at", (double)n->at);
        cJSON_AddStringToObject(o, "text", n->text);
        cJSON_AddItemToArray(items, o);
    }
    xSemaphoreGive(gMx);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return;
    // Через тимчасовий файл і rename — обрив живлення не лишить половину файлу
    FILE *f = fopen(NOTES_TMP, "wb");
    bool ok = f && fwrite(json, 1, strlen(json), f) == strlen(json);
    if (f) ok = (fclose(f) == 0) && ok;
    free(json);
    if (ok) {
        remove(NOTES_FILE);
        ok = rename(NOTES_TMP, NOTES_FILE) == 0;
    }
    if (!ok) ESP_LOGE(TAG, "не вдалось зберегти %s", NOTES_FILE);
}

// Запис flash — лише задачею кешу озвучення (стек у внутрішній пам'яті)
static void saveLater(void) {
    if (gSavePending) return;
    gSavePending = true;
    if (!ttsCacheRunJob(saveJob)) {
        gSavePending = false;
        ESP_LOGE(TAG, "черга запису повна — пам'ятки не збережено");
    }
}

static void load(void) {
    FILE *f = fopen(NOTES_FILE, "rb");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = len > 0 && len < 64 * 1024 ? heap_caps_malloc(len + 1, MALLOC_CAP_SPIRAM) : NULL;
    if (!buf || fread(buf, 1, len, f) != (size_t)len) { free(buf); fclose(f); return; }
    fclose(f);
    buf[len] = 0;
    cJSON *root = cJSON_Parse(buf);
    free(buf);
    cJSON *next = cJSON_GetObjectItem(root, "next");
    if (cJSON_IsNumber(next) && next->valuedouble >= 1) gNextId = (uint32_t)next->valuedouble;
    int k = 0;
    cJSON *o;
    cJSON_ArrayForEach(o, cJSON_GetObjectItem(root, "items")) {
        const char *text = cJSON_GetStringValue(cJSON_GetObjectItem(o, "text"));
        cJSON *id = cJSON_GetObjectItem(o, "id"), *at = cJSON_GetObjectItem(o, "at");
        if (k >= NOTES_MAX || !text || !cJSON_IsNumber(id)) continue;
        Note *n = &gList[k++];
        n->used = true;
        n->id = (uint32_t)id->valuedouble;
        n->at = cJSON_IsNumber(at) ? (int64_t)at->valuedouble : 0;
        strlcpy(n->text, text, sizeof(n->text));
        if (n->id >= gNextId) gNextId = n->id + 1;
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "пам'яток: %d", k);
}

esp_err_t notesInit(void) {
    gList = heap_caps_calloc(NOTES_MAX, sizeof(Note), MALLOC_CAP_SPIRAM);
    if (!gList) return ESP_ERR_NO_MEM;
    gMx = xSemaphoreCreateMutex();
    if (!gMx) return ESP_ERR_NO_MEM;
    load();
    return ESP_OK;
}

// ---------------------------------------------------------------- допоміжне

// Обрізати до max байтів, не розрізаючи літеру UTF-8; пробіли з країв — геть
static void cleanText(const char *in, char *out, size_t max) {
    while (*in == ' ') in++;
    strlcpy(out, in, max);
    size_t n = strlen(out);
    if (strlen(in) > n && n) {
        size_t s = n - 1;
        while (s && ((unsigned char)out[s] & 0xC0) == 0x80) s--;
        unsigned char lead = out[s];
        size_t len = lead < 0x80 ? 1 : lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
        if (s + len > n) n = s;
    }
    out[n] = 0;
    while (n && (out[n - 1] == ' ' || out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = 0;
}

// Індекси використаних — новіші зверху
static int sorted(int *idx) {
    int n = 0;
    for (int i = 0; i < NOTES_MAX; i++) if (gList[i].used) idx[n++] = i;
    for (int a = 1; a < n; a++)
        for (int b = a; b > 0 && gList[idx[b]].id > gList[idx[b - 1]].id; b--) {
            int t = idx[b]; idx[b] = idx[b - 1]; idx[b - 1] = t;
        }
    return n;
}

static int countUsed(void) {
    int n = 0;
    for (int i = 0; i < NOTES_MAX; i++) n += gList[i].used;
    return n;
}

// ---------------------------------------------------------------- для сторінки й ШІ

void notesList(NotesRowFn fn, void *ctx) {
    if (!gMx) return;
    int idx[NOTES_MAX];
    // Копія під м'ютексом — fn шле в мережу, тримати м'ютекс так довго не можна
    Note *copy = heap_caps_malloc(NOTES_MAX * sizeof(Note), MALLOC_CAP_SPIRAM);
    if (!copy) return;
    xSemaphoreTake(gMx, portMAX_DELAY);
    int n = sorted(idx);
    for (int k = 0; k < n; k++) copy[k] = gList[idx[k]];
    xSemaphoreGive(gMx);
    for (int k = 0; k < n; k++) fn(ctx, copy[k].id, copy[k].at, copy[k].text);
    free(copy);
}

bool notesAdd(const char *text, uint32_t *id) {
    char t[NOTES_TEXT_MAX];
    cleanText(text ? text : "", t, sizeof(t));
    if (!gMx || !t[0]) return false;
    time_t now = time(NULL);
    bool ok = false, dup = false;
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 0; i < NOTES_MAX; i++)
        if (gList[i].used && !strcmp(gList[i].text, t)) { dup = true; if (id) *id = gList[i].id; }
    for (int i = 0; i < NOTES_MAX && !dup && !ok; i++) {
        if (gList[i].used) continue;
        Note *n = &gList[i];
        n->used = true;
        n->id = gNextId++;
        n->at = timeValid(now) ? now : 0;
        strlcpy(n->text, t, sizeof(n->text));
        if (id) *id = n->id;
        ok = true;
    }
    xSemaphoreGive(gMx);
    if (ok) saveLater();
    return ok || dup;
}

bool notesEdit(uint32_t id, const char *text) {
    char t[NOTES_TEXT_MAX];
    cleanText(text ? text : "", t, sizeof(t));
    if (!gMx || !t[0]) return false;
    bool ok = false;
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 0; i < NOTES_MAX && !ok; i++)
        if (gList[i].used && gList[i].id == id) { strlcpy(gList[i].text, t, sizeof(gList[i].text)); ok = true; }
    xSemaphoreGive(gMx);
    if (ok) saveLater();
    return ok;
}

int notesDelete(const uint32_t *ids, int n) {
    if (!gMx) return 0;
    int removed = 0;
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 0; i < NOTES_MAX; i++)
        for (int k = 0; k < n && gList[i].used; k++)
            if (gList[i].id == ids[k]) { gList[i].used = false; removed++; }
    xSemaphoreGive(gMx);
    if (removed) saveLater();
    return removed;
}

static int clearAll(void) {
    xSemaphoreTake(gMx, portMAX_DELAY);
    int n = countUsed();
    for (int i = 0; i < NOTES_MAX; i++) gList[i].used = false;
    xSemaphoreGive(gMx);
    if (n) saveLater();
    return n;
}

bool notesAbout(const char *t) {
    // Лише очевидні фрази — вони йдуть одразу в запит пам'яті, повз контролер. Неочевидні («де паспорт?»,
    // «перенеси…») вирішує основний запит гачком memo. Без першої літери — фраза часто з великої
    static const char *kWords[] = { "агад", "ам'ят", "амʼят", "ам’ят", "анотуй", "апиш", "абудь", "озич",
                                    "оклав", "оклала", "віддав", "віддала", "овернул", "ої справ", "о я мав",
                                    "о я мала", "о мені треба",
                                    // список покупок і «надішли в Telegram» — теж запит пам'яті (kTg)
                                    "окупк", "агазин", "елеграм", "elegram", "hopping list", "rocer",
                                    // англійською
                                    "emind", "emember", "note", "orget", "rite down", "o-do", "lent ", "orrow" };
    for (size_t i = 0; i < sizeof(kWords) / sizeof(kWords[0]); i++)
        if (strstr(t, kWords[i])) return true;
    return false;
}

void notesDescribe(char *out, size_t size) {
    size_t o = 0;
    out[0] = 0;
    if (!gMx) return;
    time_t now = time(NULL);
    struct tm t;
    if (timeValid(now)) {
        localtime_r(&now, &t);
        o += snprintf(out + o, size - o, "Сьогодні %04d-%02d-%02d. ", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
    }
    int idx[NOTES_MAX];
    xSemaphoreTake(gMx, portMAX_DELAY);
    int n = sorted(idx);
    if (o < size) o += snprintf(out + o, size - o, "Пам'ятки (id, коли записано, текст; новіші перші):");
    for (int k = 0; k < n && o < size; k++) {
        const Note *m = &gList[idx[k]];
        char when[48] = "дата невідома";
        if (m->at) {
            time_t at = m->at;
            localtime_r(&at, &t);
            snprintf(when, sizeof(when), "%04d-%02d-%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);
        }
        o += snprintf(out + o, size - o, "%s m%lu %s «%s»", k ? ";" : "", (unsigned long)m->id, when, m->text);
    }
    if (!n && o < size) o += snprintf(out + o, size - o, " немає");
    if (o < size) o += snprintf(out + o, size - o, ".\n");
    xSemaphoreGive(gMx);
}

// ---------------------------------------------------------------- дії ШІ

static long noteId(const cJSON *a) {
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(a, "id"));
    return id && id[0] == 'm' ? atol(id + 1) : -1;
}

static bool textOf(uint32_t id, char *out, size_t size) {
    bool found = false;
    xSemaphoreTake(gMx, portMAX_DELAY);
    for (int i = 0; i < NOTES_MAX && !found; i++)
        if (gList[i].used && gList[i].id == id) { strlcpy(out, gList[i].text, size); found = true; }
    xSemaphoreGive(gMx);
    return found;
}

bool notesAction(const cJSON *a, bool *handled, bool *askClear, char *msg, size_t msgSize) {
    const char *op = cJSON_GetStringValue(cJSON_GetObjectItem(a, "do"));
    *handled = op && !strncmp(op, "note_", 5);
    *askClear = false;
    if (!*handled) return false;
    bool en = cfgReplyEn();
    if (!gMx) { snprintf(msg, msgSize, "пам'ятки не запустились"); return false; }

    if (!strcmp(op, "note_add")) {
        const char *tx = cJSON_GetStringValue(cJSON_GetObjectItem(a, "text"));
        char t[NOTES_TEXT_MAX];
        cleanText(tx ? tx : "", t, sizeof(t));
        if (!t[0]) { snprintf(msg, msgSize, "%s", en ? "nothing to remember was said" : "не сказано, що запам'ятати"); return false; }
        if (!notesAdd(t, NULL)) {
            snprintf(msg, msgSize, en ? "the list is full: %d notes" : "пам'яток уже %d — більше немає місця", NOTES_MAX);
            return false;
        }
        snprintf(msg, msgSize, "%s", t);
        return true;
    }
    if (!strcmp(op, "note_edit")) {
        long id = noteId(a);
        const char *tx = cJSON_GetStringValue(cJSON_GetObjectItem(a, "text"));
        if (id <= 0 || !notesEdit((uint32_t)id, tx)) {
            snprintf(msg, msgSize, "%s", en ? "no such note" : "такої пам'ятки немає");
            return false;
        }
        char t[NOTES_TEXT_MAX];
        textOf((uint32_t)id, t, sizeof(t));
        snprintf(msg, msgSize, "%s", t);
        return true;
    }
    if (!strcmp(op, "note_off")) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(a, "id"));
        if (id && !strcmp(id, "all")) {
            xSemaphoreTake(gMx, portMAX_DELAY);
            int n = countUsed();
            xSemaphoreGive(gMx);
            if (!n) { snprintf(msg, msgSize, "%s", en ? "there are no notes" : "пам'яток немає"); return false; }
            // Усі одразу — лише після «так» (notesClearReply)
            gClearUntil = time(NULL) + NOTES_CLEAR_S;
            *askClear = true;
            snprintf(msg, msgSize, en ? "Delete all %d notes? Say yes or no." : "Видалити всі пам'ятки (%d)? Скажіть «так» або «ні».", n);
            return true;
        }
        long num = noteId(a);
        char t[NOTES_TEXT_MAX];
        uint32_t u = (uint32_t)num;
        if (num <= 0 || !textOf(u, t, sizeof(t)) || !notesDelete(&u, 1)) {
            snprintf(msg, msgSize, "%s", en ? "no such note" : "такої пам'ятки немає");
            return false;
        }
        snprintf(msg, msgSize, "%s", t);
        return true;
    }
    snprintf(msg, msgSize, "невідома дія пам'яток «%s»", op);
    return false;
}

bool notesClearReply(const char *text, char *reply, size_t size) {
    if (!gMx || !gClearUntil) return false;
    bool fresh = time(NULL) <= gClearUntil;
    gClearUntil = 0;
    if (!fresh) return false;
    bool en = cfgReplyEn();
    static const char *kNo[] = { "Ні", "ні", "No", "no", "е треба", "е видаля", "касу", "ancel", NULL };
    static const char *kYes[] = { "Так", "так", "Yes", "yes", "идаля", "идали", "чисти", "Звісно", "звісно", NULL };
    for (const char *const *w = kNo; *w; w++) {
        bool start = !strcmp(*w, "Ні") || !strcmp(*w, "ні") || !strcmp(*w, "No") || !strcmp(*w, "no");
        if (start ? !strncmp(text, *w, strlen(*w)) : strstr(text, *w) != NULL) {
            snprintf(reply, size, "%s", en ? "OK, I kept the notes." : "Добре, пам'ятки лишаються.");
            printf("ПАМ'ЯТКИ очищення скасовано\n");
            return true;
        }
    }
    for (const char *const *w = kYes; *w; w++) {
        if (!strstr(text, *w)) continue;
        int n = clearAll();
        snprintf(reply, size, en ? "Deleted all notes: %d." : "Видалила всі пам'ятки: %d.", n);
        printf("ПАМ'ЯТКИ очищено: %d\n", n);
        return true;
    }
    return false;
}

void notesPrint(void) {
    if (!gMx) { printf("пам'ятки не запустились\n"); return; }
    int idx[NOTES_MAX];
    xSemaphoreTake(gMx, portMAX_DELAY);
    int n = sorted(idx);
    printf("Пам'яток: %d з %d\n", n, NOTES_MAX);
    for (int k = 0; k < n; k++) {
        const Note *m = &gList[idx[k]];
        char when[20] = "—";
        if (m->at) {
            struct tm t;
            time_t at = m->at;
            localtime_r(&at, &t);
            strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &t);
        }
        printf("  m%-3lu %s — %s\n", (unsigned long)m->id, when, m->text);
    }
    xSemaphoreGive(gMx);
}
