// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include "mbedtls/sha256.h"
#include "mbedtls/ecdsa.h"
#include "sdfill.h"
#include "version.h"
#include "sd_manager.h"
#include "debug_log.h"
#include "cloudsync.h"
#include "web_server.h"
#include "securityApi.h"

// Джерело файлів — реліз версії поточної прошивки (веб-інтерфейс завжди сумісний з прошивкою).
#define SDFILL_BASE "https://raw.githubusercontent.com/kzakharenkov/domovyk-home/v" FW_VERSION "/sd/"

#define MANIFEST_PATH  "/manifest.json"   // перевірений маніфест (для швидкої перевірки на старті)
#define MANIFEST_SIG   "/manifest.sig"
#define MANIFEST_TMP   "/manifest.tmp"
#define SIG_TMP        "/manifest_sig.tmp"
#define FILE_TMP       "/sdfill.tmp"
#define MANIFEST_MAX   (32 * 1024)
#define FILE_MAX       (2 * 1024 * 1024)
#define RETRY_MS       60000
#define FILE_TRIES     3             // спроб на один файл (обрив TLS — звичайна річ), пауза FILE_PAUSE_MS
#define FILE_PAUSE_MS  3000
#define FILE_PASSES    3             // проходів по файлах, поки лишаються помилки (пауза RETRY_MS)
#define MANIFEST_TRIES 10            // помилок маніфесту поспіль при непорожньому сховищі — далі лише кнопкою / рестартом

// Публічний ключ підпису маніфесту файлів (ECDSA P-256, X9.62 без стиснення) — tools/publish/sign_release.py
static const uint8_t SD_MANIFEST_PUBKEY[65] = {
  0x04, 0x0a, 0xec, 0x6e, 0x55, 0x63, 0x08, 0xd8, 0xa0, 0x41, 0xbc, 0x09, 0x02,
  0xd9, 0xb8, 0x39, 0xe9, 0xe3, 0x5a, 0x71, 0x13, 0xaf, 0xb7, 0x03, 0xad, 0x83,
  0xf5, 0xb1, 0x86, 0xb4, 0x99, 0xa9, 0x5a, 0xe3, 0x7d, 0xcf, 0xa1, 0xf2, 0x7b,
  0xc4, 0xbd, 0x4e, 0xfc, 0x53, 0x18, 0x2e, 0x36, 0x78, 0x65, 0xf4, 0xa7, 0x07,
  0xcf, 0x45, 0x95, 0xaa, 0x5e, 0x83, 0x57, 0x94, 0xdf, 0xf0, 0x21, 0xe5, 0x23
};

enum FillState : uint8_t { FS_IDLE, FS_MANIFEST, FS_FILES, FS_DONE, FS_ERROR };
static const char* const kStateName[] = { "idle", "manifest", "files", "done", "error" };

static FillState st = FS_IDLE;
static bool fullCheck = false;     // хеші всіх файлів (після OTA, кнопкою) чи лише наявність і розмір
static bool needNet = false;       // маніфест іще треба завантажити
static int idx = 0, total = 0, fetched = 0, failed = 0;
static bool createdConfig = false; // створено конфіг із шаблону — після завершення перезапуск
static char curFile[64] = "";
static char lastError[288] = "";

// LittleFS не змонтувалась навіть з форматуванням — розмітка без розділу «spiffs» (прошито не той образ)
static const char kNoCard[] = "Флеш-пам'ять (LittleFS) не змонтована — перепрошийте контролер через USB.";
static unsigned long retryAt = 0;
static unsigned long pauseUntil = 0;  // пауза перед повтором файлу
static uint8_t fileTries = 0;         // невдалих спроб поточного файлу
static uint8_t filePasses = 0;        // проходів по файлах у цій перевірці
static uint8_t manifestFails = 0;     // помилок маніфесту поспіль
static bool retryFiles = false;       // FS_ERROR: повторити прохід по файлах (маніфест уже є)
static bool gaveUp = false;           // спроби вичерпано — чекаємо кнопки або перезапуску
static bool setupMode = false;    // повне завантаження з релізу — вся пам'ять для TLS (без BLE, хмари, застосунків)
static bool leanLimited = false;  // оновлення версії: режим наповнення не довше LEAN_MAX_MS
static unsigned long leanStart = 0;
#define LEAN_MAX_MS    600000        // 10 хв — далі звичайний режим (автоматика важливіша), спроби тривають

// ---------- шляхи ----------

// PK_KEEP — звуки: додаються, коли їх немає, але не перезаписуються (у будинку може бути власний набір)
enum PathKind : uint8_t { PK_DENY, PK_REPLACE, PK_CREATE, PK_KEEP };

// Що можна чіпати — список у прошивці, не в маніфесті (підмінений маніфест не відкриє конфіги)
static PathKind pathKind(const char* p) {
  if (!p[0] || strstr(p, "..") || p[0] == '/' || strchr(p, '\\')) return PK_DENY;
  if (!strncmp(p, "web/", 4)) return PK_REPLACE;
  if (!strncmp(p, "audio/", 6)) return PK_KEEP;
  if (!strcmp(p, "apps_catalog.json") || !strcmp(p, "device_types.json")) return PK_REPLACE;
  if (!strchr(p, '/') && strlen(p) > 5 && !strcmp(p + strlen(p) - 5, ".json")) return PK_CREATE;
  return PK_DENY;
}

static void ensureDirs(const char* sdPath) {
  char d[64];
  strlcpy(d, sdPath, sizeof(d));
  for (char* s = d + 1; *s; s++) {
    if (*s != '/') continue;
    *s = 0;
    if (!LittleFS.exists(d)) LittleFS.mkdir(d);
    *s = '/';
  }
}

// ---------- хеш і підпис ----------

static void hexOf(const uint8_t* h, char* out) {
  for (int i = 0; i < 32; i++) sprintf(out + i * 2, "%02x", h[i]);
}

static bool sha256File(const char* path, uint8_t out[32], size_t* size) {
  File f = LittleFS.open(path);
  if (!f) return false;
  mbedtls_sha256_context c;
  mbedtls_sha256_init(&c);
  mbedtls_sha256_starts(&c, 0);
  uint8_t buf[512];
  size_t n, all = 0;
  while ((n = f.read(buf, sizeof(buf))) > 0) { mbedtls_sha256_update(&c, buf, n); all += n; }
  f.close();
  mbedtls_sha256_finish(&c, out);
  mbedtls_sha256_free(&c);
  if (size) *size = all;
  return true;
}

// DER-підпис ECDSA-SHA256 ключем релізів над готовим хешем (маніфест файлів, образ прошивки — fwsign.cpp)
bool releaseSignatureOk(const uint8_t hash[32], const uint8_t* sig, size_t sl) {
  if (sl < 8 || sl > 72) return false;
  mbedtls_ecdsa_context ctx;
  mbedtls_ecdsa_init(&ctx);
  bool ok = mbedtls_ecp_group_load(&ctx.MBEDTLS_PRIVATE(grp), MBEDTLS_ECP_DP_SECP256R1) == 0 &&
            mbedtls_ecp_point_read_binary(&ctx.MBEDTLS_PRIVATE(grp), &ctx.MBEDTLS_PRIVATE(Q),
                                          SD_MANIFEST_PUBKEY, sizeof(SD_MANIFEST_PUBKEY)) == 0 &&
            mbedtls_ecdsa_read_signature(&ctx, hash, 32, sig, sl) == 0;
  mbedtls_ecdsa_free(&ctx);
  return ok;
}

static bool verifySignature(const char* manifest, const char* sigPath) {
  uint8_t hash[32];
  if (!sha256File(manifest, hash, nullptr)) return false;
  File f = LittleFS.open(sigPath);
  if (!f) return false;
  uint8_t sig[80];
  size_t sl = f.read(sig, sizeof(sig));
  f.close();
  return sl < sizeof(sig) && releaseSignatureOk(hash, sig, sl);
}

// ---------- завантаження ----------

// GET <база><шлях> у tmp-файл у флеші; SHA-256 рахується на льоту. Блокуюче — під wifiClientBusy
static bool download(const char* rel, const char* tmp, size_t maxSize, uint8_t hash[32], size_t* got) {
  if (!heapOkForHeavyTask()) {
    snprintf(lastError, sizeof(lastError), "замало пам'яті для TLS");
    return false;
  }
  String url = String(SDFILL_BASE) + rel;
  wifiClientBusy = true;
  WiFiClientSecure client;
  // Цілісність гарантує підпис маніфесту й хеш кожного файлу; TLS — лише транспорт
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(15000);
  bool ok = false;
  if (http.begin(client, url)) {
    int code = http.GET();
    int len = http.getSize();
    if (code != 200) {
      snprintf(lastError, sizeof(lastError), "%s: HTTP %d", rel, code);
    } else if (len > (int)maxSize) {
      snprintf(lastError, sizeof(lastError), "%s: завеликий", rel);
    } else {
      File f = LittleFS.open(tmp, FILE_WRITE);
      if (!f) {
        if (!storageMounted()) strlcpy(lastError, kNoCard, sizeof(lastError));
        else snprintf(lastError, sizeof(lastError), "не вдалося створити %s у флеші (вільно %u КБ)",
                      tmp, (unsigned)((LittleFS.totalBytes() - LittleFS.usedBytes()) >> 10));
      } else {
        mbedtls_sha256_context c;
        mbedtls_sha256_init(&c);
        mbedtls_sha256_starts(&c, 0);
        WiFiClient* s = http.getStreamPtr();
        uint8_t buf[1024];
        size_t all = 0;
        unsigned long last = millis();
        while (http.connected() && (len < 0 || all < (size_t)len) && all <= maxSize) {
          size_t avail = s->available();
          if (!avail) {
            if (millis() - last > 15000) break;
            delay(2);
            continue;
          }
          int n = s->readBytes(buf, avail > sizeof(buf) ? sizeof(buf) : avail);
          if (n <= 0) break;
          if (f.write(buf, n) != (size_t)n) { all = maxSize + 1; break; }
          mbedtls_sha256_update(&c, buf, n);
          all += n;
          last = millis();
        }
        f.close();
        mbedtls_sha256_finish(&c, hash);
        mbedtls_sha256_free(&c);
        *got = all;
        ok = (len < 0 || all == (size_t)len) && all <= maxSize;
        if (!ok) snprintf(lastError, sizeof(lastError), "%s: обірвано", rel);
      }
    }
    http.end();
  } else {
    snprintf(lastError, sizeof(lastError), "%s: немає з'єднання", rel);
  }
  wifiClientBusy = false;
  if (!ok) LittleFS.remove(tmp);
  return ok;
}

static void fail(const char* why) {
  if (why) strlcpy(lastError, why, sizeof(lastError));
  debugLog(LOG_CORE, "[FS] наповнення: помилка — %s", lastError);
  st = FS_ERROR;
  retryFiles = false;
  retryAt = millis() + RETRY_MS;
  // Оновлення версії: маніфест не взявся (релізу ще немає — HTTP 404, немає мережі) — не тримаємо
  // будинок без застосунків до кінця LEAN_MAX_MS, одразу звичайний режим; спроби тривають
  if (setupMode && leanLimited) {
    setupMode = false;
    debugLog(LOG_CORE, "[FS] файли не оновлено — звичайний режим одразу, спроби тривають");
  }
  // HTTP 404 — релізу цієї версії немає (локальна збірка): відповідь остаточна, а кожна спроба — TLS,
  // що фрагментує пам'ять (04.12 повтор опустив найбільший блок до 412 Б). Далі лише кнопкою / рестартом
  if (!sdFillWebMissing() && strstr(lastError, "HTTP 404")) {
    gaveUp = true;
    debugLog(LOG_CORE, "[FS] наповнення: релізу цієї версії немає (404) — повтори вимкнено до кнопки або перезапуску");
    return;
  }
  // Порожнє сховище — пробуємо без кінця (без файлів контролер однаково не працює); інакше — до MANIFEST_TRIES
  if (!sdFillWebMissing() && ++manifestFails >= MANIFEST_TRIES) {
    gaveUp = true;
    debugLog(LOG_CORE, "[FS] наповнення: %d помилок поспіль — далі лише кнопкою або після перезапуску", manifestFails);
  }
}

// Невдача з поточним файлом: ще спроба через паузу або — до наступного файлу
static void fileFailed() {
  if (++fileTries < FILE_TRIES) {
    idx--;                                   // той самий запис маніфесту ще раз
    pauseUntil = millis() + FILE_PAUSE_MS;
    return;
  }
  fileTries = 0;
  failed++;
}

// Поле "version" маніфесту (на початку файлу) дорівнює want
static bool manifestVersionIs(const char* path, const char* want) {
  char ver[16] = "";
  File f = LittleFS.open(path);
  if (f) {
    char head[64];
    size_t n = f.readBytes(head, sizeof(head) - 1);
    head[n] = 0;
    f.close();
    const char* v = strstr(head, "\"version\":\"");
    if (v) { v += 11; const char* e = strchr(v, '"'); if (e && e - v < (int)sizeof(ver)) { memcpy(ver, v, e - v); ver[e - v] = 0; } }
  }
  return ver[0] && !strcmp(ver, want);
}

// Маніфест і підпис — у tmp, перевірка, тоді заміна робочих
static void stepManifest() {
  uint8_t h[32];
  size_t n;
  if (!download("manifest.sig", SIG_TMP, 256, h, &n)) { fail(nullptr); return; }
  if (!download("manifest.json", MANIFEST_TMP, MANIFEST_MAX, h, &n)) { fail(nullptr); return; }
  if (!verifySignature(MANIFEST_TMP, SIG_TMP)) {
    LittleFS.remove(MANIFEST_TMP);
    LittleFS.remove(SIG_TMP);
    fail("підпис маніфесту неправильний — файли не беру");
    return;
  }
  // Справжній, але старий маніфест (відкат на версію з відомою вадою) — не беремо: версія = прошивці
  if (!manifestVersionIs(MANIFEST_TMP, FW_VERSION)) {
    LittleFS.remove(MANIFEST_TMP);
    LittleFS.remove(SIG_TMP);
    fail("маніфест іншої версії — файли не беру");
    return;
  }
  {
    SdLock sdGuard;
    sdReplaceFile(SIG_TMP, MANIFEST_SIG);
    sdReplaceFile(MANIFEST_TMP, MANIFEST_PATH);
  }
  debugLog(LOG_CORE, "[FS] маніфест %s: підпис правильний", FW_VERSION);
  manifestFails = 0;
  needNet = false;
  idx = 0;
  st = FS_FILES;
}

// Один запис маніфесту за прохід
static void stepFile() {
  char path[64] = "", sha[65] = "";
  long size = -1;
  int count = 0;
  bool okParse = parseJsonArrayFromFile(MANIFEST_PATH, "files", [&](const String& obj) {
    if (count++ != idx) return;
    StaticJsonDocument<256> d;
    if (deserializeJson(d, obj)) return;
    strlcpy(path, d["path"] | "", sizeof(path));
    strlcpy(sha, d["sha256"] | "", sizeof(sha));
    size = d["size"] | -1L;
  });
  if (!okParse) { fail("збережений маніфест не читається"); return; }
  total = count;
  if (idx >= count) {
    if (failed > 0 && ++filePasses < FILE_PASSES) {
      // Лишились незавантажені файли — ще прохід через хвилину, у тому самому режимі (без перезапуску)
      debugLog(LOG_CORE, "[FS] прохід %d: помилок %d — повтор через %d с", filePasses, failed, RETRY_MS / 1000);
      st = FS_ERROR;
      retryFiles = true;
      retryAt = millis() + RETRY_MS;
      return;
    }
    st = FS_DONE;
    debugLog(LOG_CORE, "[FS] наповнення завершено: завантажено %d, помилок %d", fetched, failed);
    if (createdConfig || setupMode) {
      // Конфіги з шаблонів (settings, apps…) читаються лише на старті
      SdLock sdGuard;
      saveSecuritySettings();   // Wi-Fi з NVS — у новий security_settings.json
      requestRestart(2000);
    }
    return;
  }
  idx++;
  PathKind kind = pathKind(path);
  if (kind == PK_DENY || strlen(sha) != 64 || size < 0) return;

  char sdPath[66];
  snprintf(sdPath, sizeof(sdPath), "/%s", path);
  bool exists = LittleFS.exists(sdPath);
  if ((kind == PK_CREATE || kind == PK_KEEP) && exists) return;   // конфіг і звуки користувача — не перезаписувати
  if (exists) {
    File f = LittleFS.open(sdPath);
    size_t cur = f ? f.size() : 0;
    if (f) f.close();
    if ((long)cur == size && !fullCheck) return;
    if ((long)cur == size) {
      uint8_t h[32];
      char hex[65];
      if (sha256File(sdPath, h, nullptr)) { hexOf(h, hex); if (!strcmp(hex, sha)) return; }
    }
  }
  if (needNet || WiFi.status() != WL_CONNECTED) return;

  strlcpy(curFile, path, sizeof(curFile));
  uint8_t h[32];
  size_t got = 0;
  char hex[65];
  if (!download(path, FILE_TMP, FILE_MAX, h, &got)) { fileFailed(); return; }
  hexOf(h, hex);
  if (strcmp(hex, sha) || (long)got != size) {
    LittleFS.remove(FILE_TMP);
    snprintf(lastError, sizeof(lastError), "%s: хеш не збігається", path);
    debugLog(LOG_CORE, "[FS] %s", lastError);
    fileFailed();
    return;
  }
  fileTries = 0;
  ensureDirs(sdPath);
  {
    SdLock sdGuard;
    sdReplaceFile(FILE_TMP, sdPath);
  }
  fetched++;
  if (kind == PK_CREATE) createdConfig = true;
}

// ---------- публічне ----------

bool sdFillWebMissing() {
  return !LittleFS.exists(SD_DIR_WEB "/index.html");
}

bool sdFillSetupMode() {
  return setupMode;
}

// Збережений маніфест — цієї версії прошивки (і є підпис)
static bool manifestIsCurrent() {
  return manifestVersionIs(MANIFEST_PATH, FW_VERSION) && LittleFS.exists(MANIFEST_SIG);
}

void sdFillStart(bool full) {
  if (st == FS_MANIFEST || st == FS_FILES) return;
  fullCheck = full;
  idx = total = fetched = failed = 0;
  fileTries = filePasses = manifestFails = 0;
  retryFiles = gaveUp = false;
  lastError[0] = curFile[0] = 0;
  // Кнопка «Перевірити файли»: маніфест цієї версії з правильним підписом уже збережено — беремо його,
  // з мережі лише файли, яких бракує або що не збігаються (і без 404, поки реліз локальний)
  if (manifestIsCurrent() && verifySignature(MANIFEST_PATH, MANIFEST_SIG)) {
    needNet = false;
    st = FS_FILES;
  } else {
    needNet = true;
    st = FS_MANIFEST;
  }
  debugLog(LOG_CORE, "[FS] перевірка файлів (%s, маніфест %s)", full ? "з хешами" : "наявність",
           needNet ? "з мережі" : "збережений");
}

void sdFillInit() {
  setupMode = sdFillWebMissing();
  leanLimited = false;
  leanStart = millis();
  if (setupMode) debugLog(LOG_CORE, "[FS] файлів немає — режим наповнення (BLE, хмара й застосунки — після перезапуску)");
  // Версія збереженого маніфесту ≠ прошивці (чистий контролер, OTA) — повна перевірка з мережі
  if (!manifestIsCurrent()) {
    // Нова версія (OTA, «Update» з сайту): файли з GitHub — у режимі наповнення, але обмежено в часі
    if (!setupMode) {
      setupMode = leanLimited = true;
      debugLog(LOG_CORE, "[FS] нова версія %s — оновлення файлів (до 10 хв без BLE, хмари й застосунків)", FW_VERSION);
    }
    sdFillStart(true);
    return;
  }
  // Та сама версія — без мережі: наявність і розміри за збереженим (і перевіреним) маніфестом
  if (!verifySignature(MANIFEST_PATH, MANIFEST_SIG)) { sdFillStart(true); return; }
  fullCheck = false;
  needNet = false;
  idx = total = fetched = failed = 0;
  st = FS_FILES;
}

void sdFillTick() {
  if (wifiClientBusy) return;   // обмін з хмарою ще триває (з 2.1.10 цикл під час нього не стоїть)
  if (setupMode && leanLimited && millis() - leanStart > LEAN_MAX_MS) {
    setupMode = false;   // main.ino запустить BLE і решту; завантаження триває у звичайному режимі
    debugLog(LOG_CORE, "[FS] файли не оновлено за 10 хв — звичайний режим, спроби тривають");
  }
  switch (st) {
    case FS_MANIFEST:
      // Флеш не змонтувався на старті — пробуємо ще раз;
      // вдалось — перезапуск, бо налаштування на старті не прочитались
      if (!storageMounted()) {
        if (initSD()) { debugLog(LOG_CORE, "[FS] флеш змонтовано — перезапуск"); requestRestart(1000); st = FS_IDLE; break; }
        strlcpy(lastError, kNoCard, sizeof(lastError));
        st = FS_ERROR;
        retryAt = millis() + RETRY_MS;
        break;
      }
      if (WiFi.status() == WL_CONNECTED) stepManifest();
      break;
    case FS_FILES:
      if ((long)(millis() - pauseUntil) < 0) break;
      stepFile();
      break;
    case FS_ERROR:
      if (gaveUp || (long)(millis() - retryAt) < 0) break;
      if (retryFiles) {          // маніфест уже перевірений — лише файли, які ще не збігаються
        retryFiles = false;
        idx = failed = fileTries = 0;
        st = FS_FILES;
      } else {
        st = FS_MANIFEST;
        needNet = true;
      }
      break;
    default:
      break;
  }
}

void sdFillStatusJson(Print& out) {
  out.printf("{\"state\":\"%s\",\"idx\":%d,\"total\":%d,\"fetched\":%d,\"failed\":%d,\"version\":\"%s\"",
             kStateName[st], idx, total, fetched, failed, FW_VERSION);
  out.print(",\"file\":\"");
  out.print(curFile);
  out.print("\",\"error\":\"");
  for (const char* p = lastError; *p; p++) { if (*p == '"' || *p == '\\') out.print('\\'); out.print(*p); }
  bool m = storageMounted();
  out.printf("\",\"sdType\":%u,\"sdMB\":%llu,\"sdUsedMB\":%llu", m ? 1u : 0u,
             m ? (unsigned long long)LittleFS.totalBytes() >> 20 : 0ULL,
             m ? (unsigned long long)LittleFS.usedBytes() >> 20 : 0ULL);
  // Імена полів sd* — ті самі, що в main/ (там sdMB — розмір SD-карти, розділ буває меншим); тут усе —
  // розділ LittleFS. Розмір розділу й вільне місце — окремо
  out.printf(",\"sdPartMB\":%llu,\"sdFreeMB\":%llu",
             m ? (unsigned long long)LittleFS.totalBytes() >> 20 : 0ULL,
             m ? (unsigned long long)(LittleFS.totalBytes() - LittleFS.usedBytes()) >> 20 : 0ULL);
  out.print(",\"webMissing\":");
  out.print(sdFillWebMissing() ? "true" : "false");
  out.print("}");
}

// Вбудована сторінка: поки немає веб-інтерфейсу (чистий контролер) — прогрес і помилки
const char SDFILL_PAGE[] PROGMEM = R"HTML(<!doctype html><html lang=uk><head><meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1"><title>Domovyk — підготовка</title>
<style>body{font:16px system-ui,sans-serif;max-width:560px;margin:40px auto;padding:0 16px;color:#222}
h1{font-size:22px}.bar{height:12px;background:#eee;border-radius:6px;overflow:hidden}
.bar i{display:block;height:100%;background:#2a7;width:0}.err{color:#b00}.m{color:#666;font-size:14px}
button{font:inherit;padding:8px 16px;margin-top:12px}</style></head><body>
<h1>Domovyk готує файли у пам'яті контролера</h1>
<p id=t>Контролер завантажує веб-сторінки, звуки й шаблони налаштувань і перевіряє цифровий підпис кожного файлу.</p>
<div class=bar><i id=b></i></div><p id=s class=m></p><p id=e class=err></p>
<button id=r hidden onclick="fetch('/api/sdfill/start',{method:'POST'}).then(u)">Повторити</button>
<script>
function u(){fetch('/api/sdfill/status').then(r=>r.json()).then(j=>{
const p=j.total?Math.round(100*j.idx/j.total):0;document.getElementById('b').style.width=p+'%';
document.getElementById('s').textContent=(j.total?'Файл '+j.idx+' з '+j.total+(j.file?': '+j.file:''):'Маніфест версії '+j.version+'…')+(j.fetched?' · завантажено '+j.fetched:'');
document.getElementById('e').textContent=j.error?('Помилка: '+j.error+(j.state=='error'?' — повтор за хвилину.':'')):'';
document.getElementById('r').hidden=j.state!='error';
if(j.state=='done'&&!j.webMissing){document.getElementById('t').textContent='Готово — перезапуск і відкриття сторінки…';setTimeout(()=>location.href='/',8000);return}
setTimeout(u,1500)}).catch(()=>setTimeout(u,3000))}
u();
</script></body></html>)HTML";
