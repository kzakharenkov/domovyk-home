# Збірка та прошивка

## 1. Платформа

- **МК:** ESP32 (classic, dual-core, з Bluetooth Classic + BLE)
- **Фреймворк:** Arduino (`esp32:esp32` core, Espressif)
- **Скетч:** `main/main.ino` (тека `main/` = ім'я скетчу)
- **Bluetooth:** прошивка вимагає увімкнених `CONFIG_BT_ENABLED` та
  `CONFIG_BLUEDROID_ENABLED` у конфігурації core (перевірка `#error` у `main.ino`).
  Використовується NimBLE (стек `NimBLEDevice`), тож у налаштуваннях плати достатньо
  партиції з увімкненим BLE.
- Розмір скомпільованого образу — ~1.76 МБ (`main/main.ino.esp32.bin`), тож потрібна
  партиційна схема з app-розділом ≥ 1.9 МБ (напр. «Minimal SPIFFS (1.9MB APP)» або
  «Huge APP (3MB)»). SPIFFS/LittleFS не використовується — усі дані на SD.

> Параметри плати для `arduino-cli` зафіксовано в `main/sketch.yaml` (FQBN з усіма
> опціями меню Tools). Збірка перевірена з ESP32 core `esp32:esp32@3.0.7`.
> В Arduino IDE ті самі параметри задаються вручну в меню Tools.

## 2. Зовнішні бібліотеки

| Бібліотека | Використання |
|---|---|
| `ArduinoJson` (v6, `StaticJsonDocument`) | Усі конфіги, API, cloud payload |
| `ESPAsyncWebServer` | Веб-сервер |
| `AsyncTCP` | Транспорт для веб-сервера (ESP32) |
| `NimBLE-Arduino` (`NimBLEDevice`) | BMS, presence-мітки, датчики LYWSD |
| `ModbusMaster` | Лічильники KWS по RS485 |
| `OneWire` | DS18B20 |
| `RTClib` (Adafruit) | Зовнішній RTC по I²C |
| `ESP_SSLClient` (mobizt) | HTTPS до Google Apps Script (ланцюг редіректів) |
| `Firmata` / `FirmataMarshaller` / `FirmataParser` | (присутні в include-графі; периферія) |

Вбудовані в ESP32 core: `WiFi`, `WiFiClientSecure`, `HTTPClient`, `ESPmDNS`,
`Update`, `SD`, `Wire`, `esp_now`, `esp_wifi`, `HardwareSerial`, `freertos/*`.

Встановлення через `arduino-cli`:
```bash
arduino-cli core install esp32:esp32
arduino-cli lib install "ArduinoJson" "NimBLE-Arduino" "ModbusMaster" "OneWire" "RTClib"
# ESPAsyncWebServer + AsyncTCP та ESP_SSLClient — з GitHub (lib install --git-url або вручну в ~/Arduino/libraries)
```

## 3. Розподіл GPIO

| GPIO | Призначення |
|---|---|
| 2 | Status LED (вбудований) |
| 4 | DS18B20 OneWire (`WATER_BOILER_PIN`) |
| 5 | RS485 DE/RE (`MAX485_DE`) |
| 12 | Error LED |
| 13 | SD MOSI |
| 14 | SD SCK |
| 15 | SD CS |
| 16 | RS485 RX (`SerialRS485` = `HardwareSerial(1)`, 9600 8N1) |
| 17 | RS485 TX |
| 19 | RTC I²C SCL |
| 21 | RTC I²C SDA |
| 27 | SD MISO |
| 32 | Детектор мережі 220 В (`MAINS_PIN`) |
| 33 | Детектор УЗО (`UZO_PIN`) |
| DAC/I²S | Аудіо-сповіщення (WAV) |

## 4. Збірка

### Arduino IDE
1. Встановити ESP32 core через Boards Manager.
2. Встановити бібліотеки (розділ 2).
3. Відкрити `main/main.ino`.
4. Плата: **ESP32 Dev Module** (або відповідна), Partition Scheme з APP ≥ 1.9 МБ,
   Flash Size 4 МБ.
5. Sketch → Export Compiled Binary (створює `main.ino.esp32.bin` для OTA).

### arduino-cli
```bash
arduino-cli compile --output-dir main/ main   # FQBN береться з main/sketch.yaml
```

## 5. Прошивка

### Перше прошивання (USB)
```bash
arduino-cli upload -p COM3 --fqbn esp32:esp32:esp32 main
```

### Підготовка SD-карти
1. Відформатувати microSD у FAT32.
2. Скопіювати **весь вміст** `SD card/` у корінь карти разом із теками `web/`, `audio/`,
   `logs/`. (Якщо скласти все пласко в корінь — прошивка сама розкладе файли при старті.)
3. Відредагувати `security_settings.json` (Wi-Fi SSID/пароль, `otaPin`, за потреби
   `telegramToken`/`telegramChatId`, `GoogleToken`, `WeatherToken`).
4. За потреби — `controllers.json` (ім'я ↔ IP), `settings.json` (координати, нічний режим).
5. Вставити карту до подачі живлення. Без SD прошивка зупиняється в `setup()`.

### OTA-оновлення
1. Зібрати новий `main.ino.esp32.bin`.
2. Відкрити `http://domovyk.local/update.html`.
3. Ввести PIN (`otaPin`) → `POST /api/auth/ota`.
4. Завантажити `.bin`. У `NORMAL_MODE` головний цикл зупиняється на час OTA
   (`if (otaAuthorized) break;`).

## 6. Діагностика під час запуску

- **Serial 115200** — лог із тегами (`=== ESP32 START ===`).
- Індикація Status LED (GPIO 2):
  - блимання 500 мс — підключення до Wi-Fi;
  - 1000 мс — синхронізація часу;
  - 2000 мс — нормальна робота.
- Error LED (GPIO 12) 250 мс — стан `WIFI_ERROR`.
- Після 5 невдалих спроб Wi-Fi поспіль — `ESP.restart()`.
- Керування логами наживо — `logs.html` / `/api/log/*`, зберігається в `debug_settings.json`.

## 7. Git

- Гілка за замовчуванням — `main`.
- `main.ino.esp32.bin` **закомічено** навмисно (артефакт для OTA) — оновлювати разом
  зі зміною `FW_VERSION` у `main/version.h`.
- Комітити/пушити — лише на явне прохання.
- `security_settings.json` наразі в репозиторії з робочими значеннями — **не додавати
  нові секрети**, розглянути винесення у `.gitignore` + шаблон `*.example`.
