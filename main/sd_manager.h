// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 Kirill Zakharenkov
#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <SD.h>

#define SD_SCK  14
#define SD_MISO  27
#define SD_MOSI  13
#define SD_CS  15

typedef std::function<void(const String& objJson)> JsonObjectHandler;

// Розкладка SD: у корені лише конфіги (*.json), решта — у власних теках
#define SD_DIR_AUDIO "/audio"   // *.wav
#define SD_DIR_WEB   "/web"     // *.html, *.css
#define SD_DIR_LOGS  "/logs"    // *.csv

bool initSD();
void organizeSdFiles();

// ===== Спільний замок на файлові операції SD =====
// FatFs серіалізує окремі виклики, але НЕ захищає від видалення/перейменування
// файлу, відкритого іншою задачею (FF_FS_LOCK=0), і від двох записувачів одного
// файлу — саме це псує FAT і «губить» файли. Тому будь-яку послідовність
// «відкрив → читаю/пишу → закрив/замінив» над спільним файлом тримаємо під замком.
// Замок рекурсивний: вкладені виклики з тієї ж задачі безпечні.
// site — адреса коду для діагностики довгого утримання (див. sdUnlock)
bool sdLock(uint32_t timeoutMs = 3000, const void* site = nullptr);
void sdUnlock();

class SdLock {
public:
  // always_inline: __builtin_return_address(0) тоді — адреса повернення функції, що взяла
  // замок (для parseJsonArrayFromFile — місце її виклику). Знаходиться addr2line по .elf
  __attribute__((always_inline)) explicit SdLock(uint32_t timeoutMs = 3000)
    : _ok(sdLock(timeoutMs, __builtin_return_address(0))) {}
  ~SdLock() { if (_ok) sdUnlock(); }
  explicit operator bool() const { return _ok; }
  SdLock(const SdLock&) = delete;
  SdLock& operator=(const SdLock&) = delete;
private:
  bool _ok;
};

// Замінює path файлом tmpPath так, що робоча копія існує в кожен момент:
// старий файл іде в path.bak і видаляється лише після успішної заміни.
// sourceReadOk=false — tmp будувався з path, але прочитати path не вдалося:
// заміна скасовується, щоб не перезаписати дані порожнім списком.
bool sdReplaceFile(const char* tmpPath, const char* path, bool sourceReadOk = true);

// Старт: повертає файли з *.bak, якщо заміну обірвало перезавантаження.
void recoverSdFiles();

// Елемент масиву, який не вдалося розібрати (не вмістився в документ),
// переписуємо у вихідний файл як є, а не губимо.
inline void sdCopyRawObject(Print& out, const String& objJson, bool& first) {
  if (!first) out.print(",");
  first = false;
  out.print(objJson);
}
//bool readWiFiConfig(String &ssid, String &password);
bool loadSettings(StaticJsonDocument<4096> &doc);
//bool saveSettings(StaticJsonDocument<4096> &doc);
//void loadGeneratorMotohours();
//void saveGeneratorMotohours();
//void loadCarChargerConfig();
//extern float mainsI;       // струм зарядки
//extern float battery_kwh;  // ємність батареї (з SD)
//void loadEspNowNodesFromSD();
//bool loadCarChargerSettings(StaticJsonDocument<4096> &doc);
//bool saveCarChargerSettings(StaticJsonDocument<4096> &doc);
//void loadsolarConfigFromSD();
bool parseJsonArrayFromFile(const char* path,const char* arrayKey,JsonObjectHandler handler);
bool saveControllers(const String& json);
