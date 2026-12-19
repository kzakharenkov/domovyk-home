// SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
// SPDX-License-Identifier: GPL-3.0-or-later
#include <ArduinoJson.h>
#include "driver/gpio.h"
#include "measurement.h"
#include "espnow_manager.h"
#include <ModbusMaster.h>
#include "drivers.h"

#include "debug_log.h"
#include "sd_manager.h"

static bool fsMounted = false;

bool storageMounted() { return fsMounted; }

static SemaphoreHandle_t sdMutex = nullptr;

// Хто й скільки тримав замок: змінює лише задача-власник (замок рекурсивний)
#define SD_LOCK_SLOW_MS 1000
static uint8_t sdLockDepth = 0;
static uint32_t sdLockSince = 0;
static const void* sdLockSite = nullptr;

bool sdLock(uint32_t timeoutMs, const void* site) {
  if (!sdMutex) return true;   // до initSD() працює лише одна задача
  if (xSemaphoreTakeRecursive(sdMutex, pdMS_TO_TICKS(timeoutMs)) != pdTRUE) return false;

  if (sdLockDepth++ == 0) {
    sdLockSince = millis();
    sdLockSite = site;
  }
  return true;
}

void sdUnlock() {
  if (!sdMutex) return;

  if (sdLockDepth && --sdLockDepth == 0) {
    uint32_t held = millis() - sdLockSince;
    if (held >= SD_LOCK_SLOW_MS)
      debugLog(LOG_CORE, "[FS] замок %u мс, %s, site=%p",
               (unsigned)held, pcTaskGetName(nullptr), sdLockSite);
  }

  xSemaphoreGiveRecursive(sdMutex);
}

bool sdReplaceFile(const char* tmpPath, const char* path, bool sourceReadOk) {
  SdLock lock;
  if (!lock) return false;

  if (!sourceReadOk && LittleFS.exists(path)) {
    LittleFS.remove(tmpPath);
    debugLog(LOG_CORE, "[FS] %s: джерело не прочитано, запис скасовано", path);
    return false;
  }

  // порожній tmp — запис не вдався (немає місця / збій), робочий файл не чіпаємо
  File t = LittleFS.open(tmpPath, FILE_READ);
  if (!t) return false;
  size_t tmpSize = t.size();
  t.close();
  if (tmpSize == 0) {
    LittleFS.remove(tmpPath);
    debugLog(LOG_CORE, "[FS] %s: порожній tmp, запис скасовано", path);
    return false;
  }

  // LittleFS: rename атомарно замінює наявний файл — проміжний «.bak» не потрібен (і не вміщався:
  // образ від mklittlefs обмежує ім'я 32 символами, «NOTIFY_BOILER_PRESSURE_LOW.wav.bak» — 34, 13.12)
  if (LittleFS.rename(tmpPath, path)) return true;

  char bak[144];
  if (snprintf(bak, sizeof(bak), "%s.bak", path) >= (int)sizeof(bak)) return false;

  bool hadOld = LittleFS.exists(path);
  if (hadOld) {
    if (LittleFS.exists(bak)) LittleFS.remove(bak);
    if (!LittleFS.rename(path, bak)) {
      debugLog(LOG_CORE, "[FS] Не вдалося замінити %s (bak)", path);
      return false;                       // старий файл лишився на місці
    }
  }

  if (LittleFS.rename(tmpPath, path)) {
    if (hadOld) LittleFS.remove(bak);
    return true;
  }

  if (hadOld) LittleFS.rename(bak, path);       // повертаємо старий
  debugLog(LOG_CORE, "[FS] Не вдалося замінити %s", path);
  return false;
}

void recoverSdFiles() {
  const uint8_t BATCH    = 8;
  const uint8_t NAME_LEN = 64;
  char names[BATCH][NAME_LEN];

  uint8_t n = 0;

  File root = LittleFS.open("/");
  if (!root) return;

  File file;
  while (n < BATCH && (file = root.openNextFile())) {
    const char* name  = file.name();
    const char* slash = name ? strrchr(name, '/') : nullptr;
    if (slash) name = slash + 1;

    size_t len = name ? strlen(name) : 0;
    if (!file.isDirectory() && len > 4 && len < NAME_LEN &&
        !strcmp(name + len - 4, ".bak")) {
      strlcpy(names[n++], name, NAME_LEN);
    }
    file.close();
  }
  root.close();

  for (uint8_t i = 0; i < n; i++) {
    char bak[NAME_LEN + 2];
    char path[NAME_LEN + 2];
    snprintf(bak, sizeof(bak), "/%s", names[i]);
    strlcpy(path, bak, sizeof(path));
    path[strlen(path) - 4] = 0;           // без ".bak"

    if (LittleFS.exists(path)) {
      LittleFS.remove(bak);                      // заміна завершилась, bak зайвий
    } else if (LittleFS.rename(bak, path)) {
      Serial.printf("[FS] Відновлено %s із резервної копії\n", path);
    }
  }
}

bool initSD() {
  if (!sdMutex) sdMutex = xSemaphoreCreateRecursiveMutex();

  // formatOnFail: порожній (новий) розділ форматується сам — далі sdfill докачає файли
  fsMounted = LittleFS.begin(true, FS_MOUNT, 10, "spiffs");
  if (fsMounted) {
    debugLog(LOG_CORE, "[FS] LittleFS OK: %u КБ, зайнято %u КБ",
             (unsigned)(LittleFS.totalBytes() >> 10), (unsigned)(LittleFS.usedBytes() >> 10));
  } else {
    debugLog(LOG_CORE, "[FS] LittleFS не змонтовано — розділ «spiffs» у розмітці?");
  }
  return fsMounted;
}

// Тека призначення для файлу з кореня за розширенням (nullptr — лишається в корені)
static const char* sdDirForFile(const char* name) {
  const char* ext = strrchr(name, '.');
  if (!ext) return nullptr;

  if (!strcasecmp(ext, ".wav"))  return SD_DIR_AUDIO;
  if (!strcasecmp(ext, ".html")) return SD_DIR_WEB;
  if (!strcasecmp(ext, ".css"))  return SD_DIR_WEB;
  if (!strcasecmp(ext, ".csv"))  return SD_DIR_LOGS;
  return nullptr;
}

// Переносить звуки, сторінки й логи з кореня у власні теки.
// Викликається при кожному старті ДО першого запису логів: і мігрує стару
// розкладку, і підбирає файли, які людина поклала в корінь. Якщо файл є в
// обох місцях — перемагає кореневий (він свіжіший).
void organizeSdFiles() {
  const uint8_t BATCH    = 8;
  const uint8_t NAME_LEN = 64;
  char names[BATCH][NAME_LEN];

  LittleFS.mkdir(SD_DIR_AUDIO);
  LittleFS.mkdir(SD_DIR_WEB);
  LittleFS.mkdir(SD_DIR_LOGS);

  uint16_t moved = 0;

  // Імена збираємо пачками, а перейменовуємо вже після закриття теки —
  // міняти записи FAT під час обходу не можна.
  while (true) {
    File root = LittleFS.open("/");
    if (!root) return;

    uint8_t n = 0;
    File file;
    while (n < BATCH && (file = root.openNextFile())) {
      const char* name  = file.name();
      const char* slash = name ? strrchr(name, '/') : nullptr;
      if (slash) name = slash + 1;

      if (name && !file.isDirectory() && sdDirForFile(name) &&
          strlen(name) < NAME_LEN) {
        strlcpy(names[n++], name, NAME_LEN);
      }
      file.close();
    }
    root.close();

    if (n == 0) break;

    uint8_t ok = 0;
    for (uint8_t i = 0; i < n; i++) {
      char src[NAME_LEN + 2];
      char dst[NAME_LEN + 10];
      snprintf(src, sizeof(src), "/%s", names[i]);
      snprintf(dst, sizeof(dst), "%s/%s", sdDirForFile(names[i]), names[i]);

      if (LittleFS.exists(dst)) LittleFS.remove(dst);
      if (LittleFS.rename(src, dst)) ok++;
      else Serial.printf("[FS] Не вдалося перенести %s\n", src);
    }

    moved += ok;
    if (ok == 0) break;   // нічого не зрушило — не крутимось вічно
  }

  if (moved) debugLog(LOG_CORE, "[FS] Перенесено файлів у теки: %u", moved);
}





bool saveControllers(const String& json)
{
    LittleFS.remove("/controllers.json");

    File f =
        LittleFS.open(
            "/controllers.json",
            FILE_WRITE);

    if (!f)
        return false;

    f.print(json);

    f.close();

    return true;
}

// Потоковий розбір JSON-масиву: викликає handler для кожного об'єкта окремо,
// щоб не тримати в пам'яті весь файл/документ.
bool parseJsonArrayFromFile(const char* path,
                           const char* arrayKey,
                           JsonObjectHandler handler)
{
    // Тримаємо замок на весь обхід: поки файл відкритий, інша задача
    // не повинна його замінити (див. SdLock у sd_manager.h).
    SdLock sdGuard;
    if (!sdGuard) return false;

    File file = LittleFS.open(path);
    if (!file) return false;

    // ===== BOM skip =====
    if (file.peek() == 0xEF) {
        file.read(); file.read(); file.read();
    }

    // Патерн ключа масиву будуємо ОДИН раз, а не на кожен байт.
    String keyPattern;
    keyPattern.reserve(strlen(arrayKey) + 3);
    keyPattern = "\"";
    keyPattern += arrayKey;
    keyPattern += "\"";

    String keyBuffer;
    keyBuffer.reserve(40);

    String objBuffer;
    objBuffer.reserve(512);   // росте в 1 алокацію, а не по 16 байт

    bool foundArray = false;
    bool inArray = false;
    bool inString = false;
    bool done = false;

    int braceLevel = 0;
    char prev = 0;

    // Читаємо блоками, а не по одному байту.
    uint8_t buf[64];
    int n;

    while (!done && (n = file.read(buf, sizeof(buf))) > 0) {

        for (int bi = 0; bi < n && !done; bi++) {

            char c = (char)buf[bi];

            // ===== STRING CONTROL =====
            if (c == '"' && prev != '\\') {
                inString = !inString;
            }
            prev = c;

            // ===== FIND KEY =====
            if (!foundArray) {

                keyBuffer += c;

                if (keyBuffer.length() > 32)
                    keyBuffer.remove(0, keyBuffer.length() - 32);

                if (keyBuffer.indexOf(keyPattern) >= 0) {
                    foundArray = true;
                }

                continue;
            }

            // ===== FIND '[' =====
            if (!inArray) {
                if (!inString && c == '[') {
                    inArray = true;
                }
                continue;
            }

            // ===== END ARRAY =====
            if (!inString && c == ']' && braceLevel == 0) {
                done = true;
                continue;
            }

            // ===== OBJECT START =====
            if (!inString && c == '{') {
                braceLevel++;

                if (braceLevel == 1) {
                    objBuffer = "{";   // ємність зберігається
                    continue;
                }
            }

            // ===== OBJECT BODY =====
            if (braceLevel > 0) {
                objBuffer += c;
            }

            // ===== OBJECT END =====
            if (!inString && c == '}') {
                braceLevel--;

                if (braceLevel == 0 && objBuffer.length() > 0) {

                    handler(objBuffer);   // 🔥 CALLBACK

                    objBuffer = "";   // ємність зберігається (reserve 512)
                }
            }
        }
    }

    file.close();
    return true;
}
