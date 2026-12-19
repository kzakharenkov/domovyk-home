# Збірка та прошивка

> English: [../BUILD-FLASH.md](../BUILD-FLASH.md)

Найпростіше — кнопка «Прошити» на сторінці контролера на сайті (https://domovyk.spilno.pro): вона прошиває
випущену прошивку з браузера й передає контролеру ваш Wi-Fi. Цей документ — для самостійної збірки.

## 1. Платформа

- **Модуль:** ESP32-S3-DevKitC-1 **N16R8** (16 МБ флеш, 8 МБ PSRAM octal), Wi-Fi + Bluetooth LE
- **Фреймворк:** Arduino, ядро ESP32 **`esp32:esp32@3.0.7`** — збірку перевірено саме з цією версією
- **Скетч:** `controller_s3/controller_s3.ino`; версія прошивки — `controller_s3/version.h` (2.x)
- **Параметри плати** зафіксовано в `controller_s3/sketch.yaml` (FQBN з усіма опціями меню Tools: флеш 16 МБ,
  QIO, PSRAM OPI, власна розмітка). В Arduino IDE задайте те саме вручну: плата «ESP32S3 Dev Module», Flash Size
  16MB, PSRAM «OPI PSRAM», Partition Scheme «Custom».
- **Розмітка** — `controller_s3/partitions.csv` (ядро бере її з теки скетчу): два розділи програми по 4 МБ для
  OTA і розділ LittleFS 7,9 МБ під усі файли — конфіги, веб-сторінки, звуки, журнали. SD-карти немає.
- **Bluetooth:** у ядрі має бути `CONFIG_BT_ENABLED` (перевірка `#error` у скетчі); прошивка використовує стек NimBLE.

## 2. Зовнішні бібліотеки

| Бібліотека | Для чого |
|---|---|
| `ArduinoJson` (v6, `StaticJsonDocument`) | Усі конфіги, API, знімок для хмари |
| `ESPAsyncWebServer` + `AsyncTCP` | Веб-сервер |
| `NimBLE-Arduino` (`NimBLEDevice`) | BMS, мітки присутності, датчики LYWSD |
| `ModbusMaster` | Лічильники KWS по RS-485 |
| `OneWire` | DS18B20 |
| `RTClib` (Adafruit) | Годинник DS3231 по I²C |
| `ESP_SSLClient` (mobizt) | HTTPS до Google Apps Script (ланцюг редиректів) |
| `ESP8266Audio` (Earle Philhower) | Голосові сповіщення WAV через I²S |

Вбудовані в ядро ESP32: `WiFi`, `WiFiClientSecure`, `HTTPClient`, `ESPmDNS`, `Update`, `LittleFS`, `Preferences`,
`Wire`, `esp_now`, `esp_wifi`, `HardwareSerial`, `freertos/*`.

```bash
arduino-cli core install esp32:esp32@3.0.7
arduino-cli lib install "ArduinoJson@6.17.3" "NimBLE-Arduino@2.2.3" "ModbusMaster" "OneWire" "RTClib" "ESP8266Audio@2.4.1"
# ESPAsyncWebServer + AsyncTCP і ESP_SSLClient — з GitHub (lib install --git-url або вручну в ~/Arduino/libraries)
```

## 3. Карта GPIO

| GPIO | Призначення |
|---|---|
| 21 / 10 | Світлодіоди «стан» / «помилка» |
| 47 | DS18B20 OneWire |
| 41 / 39 / 40 | RS-485 DE+RE / RX / TX (`HardwareSerial`, 9600 8N1) |
| 2 / 42 | I²C SDA / SCL — годинник DS3231 |
| 3 / 8 / 1 | I²S BCLK / LRC / DOUT — підсилювач MAX98357A |
| 17 / 18 | Детектори 230 В: мережа (L1) / після УЗО; LOW — напруга є |
| 9 / 4 | Входи L2 / L3 — детектори 230 В або будь-який сигнал «є / немає»; LOW — є |
| 11 | Реле сухих контактів, HIGH — увімкнено |
| 12, 13 / 6, 7, 15, 16, 5, 14 | Вільні GPIO на роз'ємах J5 / J6 плати |

Плата — `hardware/controller-s3` (див. `hardware/README.uk.md`). Сам DevKitC-1 уже працює як контролер: годинник,
звук, RS-485 і детектори можна додати пізніше.

## 4. Збірка

```bash
arduino-cli compile --output-dir controller_s3/build controller_s3     # FQBN — із sketch.yaml
```

`controller_s3/build_opt.h` додає `-fcheck-new` до кожного файлу C++, разом із бібліотеками: разом із
`nothrow_new.cpp` (`operator new` повертає `nullptr` замість винятку) з'єднання, прийняте з вичерпаним heap,
AsyncTCP / ESPAsyncWebServer закривають, а не викликають `abort()`. Зміна файлу перезбирає все.

## 5. Прошивка

### Перша прошивка (USB)

Підключіть DevKitC-1 роз'ємом **«UART»** (там же консоль 115200 і Improv Wi-Fi; «USB» не використовується).

```bash
arduino-cli upload -p COMx controller_s3 --input-dir controller_s3/build
```

На першому старті контролер форматує розділ LittleFS і сам завантажує веб-сторінки, звуки й шаблони конфігів
саме своєї версії з підписаного релізу GitHub (`sdfill.cpp`): кожен файл звіряється з маніфестом релізу,
підписаним ключем проєкту, а версія маніфесту має дорівнювати версії прошивки. Для цього контролеру потрібен
Wi-Fi з доступом в інтернет — введіть його одразу після прошивки на сторінці «Прошити» сайту (Improv), а PIN
задайте під час першого входу.

Для розробки є готовий образ LittleFS: `python tools/s3/build_fs_image.py --flash COMx` — сторінки з `WebPages/`,
звуки й шаблони з `sd-template/` і підписаний маніфест поточної версії, тож контролер нічого не завантажує.

### Оновлення по повітрю (OTA)

1. Зберіть прошивку й підпишіть її ключем релізів або завантажте підписаний `.bin` з релізу GitHub:
   `python tools/publish/sign_release.py firmware controller_s3/build/controller_s3.ino.bin <ключ>`.
2. Відкрийте `http://domovyk.local/update.html`, введіть PIN, завантажте `.bin`.

Контролер приймає **лише образ, підписаний ключем релізів**: наприкінці образу — трейлер 80 байт (підпис DER
ECDSA-SHA256 + `DMVKSIG1`), його перевіряють до завершення оновлення; образ для іншого чипа теж відхиляється.
Власна непідписана збірка завжди прошивається через USB, а по OTA — лише з увімкненим «Дозволити власну прошивку»
в налаштуваннях (під PIN). Прошивці через USB трейлер теж не заважає: завантажувач читає образ за довжиною з його
заголовка.

## 6. Діагностика при старті

- **Serial 115200** на роз'ємі «UART» — журнал із тегами (`=== ESP32-S3 START ===`).
- Світлодіод «стан» (GPIO 21): блимає кожні 500 мс — підключення до Wi-Fi; 1000 мс — синхронізація часу;
  2000 мс — звичайна робота. Світлодіод «помилка» (GPIO 10), 250 мс — стан `WIFI_ERROR`.
- Після 5 невдалих спроб Wi-Fi поспіль — `ESP.restart()`.
- `/api/info` повертає версію, `uptime` і `reset` (причина останнього перезапуску: `PowerOn`, `Reboot`, `Crash`,
  `WDT_Task`…).
- Керування журналом наживо — `logs.html` / `/api/log/*`, зберігається в `debug_settings.json`.

## 7. Релізи

Скомпільовані прошивки в репозиторії не зберігаються. Реліз GitHub `v<версія>` містить підписаний `.bin` для OTA,
частини для кнопки «Прошити» на сайті і в теці `sd/` — файли й підписаний маніфест, які завантажує контролер.
Піднімайте `FW_VERSION` у `controller_s3/version.h` з кожним релізом — контролер бере файли саме своєї версії.
