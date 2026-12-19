# Архітектура

> English: [../ARCHITECTURE.md](../ARCHITECTURE.md)

> **Контролер: ESP32-S3, прошивка 2.x (`controller_s3/`).** SD-карти немає: конфіги, веб-сторінки, звуки й
> журнали живуть у LittleFS у флеші модуля (розділ 7,9 МБ). Багато назв за історичною звичкою кажуть «SD»
> (`sd_manager`, `SdLock`, `sdReplaceFile`, `/api/sdfill/*`) — читайте їх як «файлова система».
> Версії 1.1.x нижче — попередня прошивка для ESP32, з якої виросла лінія 2.x.

## 1. Загальний огляд

SmartHome — це монолітна прошивка ESP32-S3, побудована на **кооперативному циклі**
(`loop()`) без окремих задач FreeRTOS для прикладної логіки. Кожна підсистема
реалізована як **неблокуючий скінченний автомат** із таймерами на `millis()`.

```
                         ┌───────────────────────────────────────────┐
                         │                 ESP32-S3                   │
                         │                                           │
   Датчики ──────────────┤  Драйвери → Кеш значень (RAM) → Застосунки │
   (DS/BLE/KWS/GPIO/      │       ▲            │              │        │
    ESP-NOW)              │       │            ▼              ▼        │
                         │   LittleFS     Веб-сервер    Керування     │
                         │  (конфіги,      /api/*        (реле,        │
                         │   UI, логи)        │          клапани)      │
                         │       │            │              │        │
                         └───────┼────────────┼──────────────┼────────┘
                                 │            │              │
                          Cloud sync    Локальний UI    ESP-NOW / RS485
                        (Google Apps    (domovyk.local)   вихідні команди
                         Script, TG)
```

### 1.1. Чому файли, а не ОЗП

ESP32-S3 має **мало внутрішньої оперативної пам'яті**: після ініціалізації Wi-Fi, BLE
(NimBLE), стеку TLS та AsyncTCP вільного суцільного heap лишається небагато, і він
швидко фрагментується. Тому проєкт свідомо **не тримає стан у пам'яті**:

- Уся конфігурація, реєстри пристроїв, застосунки, розклад і логи зберігаються у
  файлах у флеші (LittleFS: `*.json`, `*.csv`) і **дочитуються за потреби**.
- У пам'яті постійно живуть лише невеликі структури: кеш значень `ValueEntry
  cache[100]`, кеш керувань, розпарсені ключі застосунків (`std::vector<*State>`),
  черги (Telegram, аудіо, ESP-NOW Rx, кандидати провізії).
- Великі JSON-файли ніколи не завантажуються цілком у `JsonDocument` — вони
  проходяться поелементно через `parseJsonArrayFromFile()` (див. §1.2).
- Відповіді веб-API формуються **потоково** у `Print&`, а не збираються в рядок.
- Cloud sync і Telegram перед роботою перевіряють
  `heap_caps_get_largest_free_block()` і пропускають ітерацію, якщо блок < 12 КБ (`HEAP_SSL_BLOCK`).

### 1.2. `parseJsonArrayFromFile()` — потокова обробка JSON

`controller_s3/sd_manager.cpp`. Замість `deserializeJson(doc, file)` для всього файлу, ця
утиліта знаходить масив за ключем і викликає callback **окремо для кожного
елемента**, передаючи лише його текст:

```c
parseJsonArrayFromFile("/devices.json", "devices", [&](const String& objJson) {
    StaticJsonDocument<1024> doc;          // документ на ОДИН елемент, не на файл
    if (deserializeJson(doc, objJson)) return;
    // обробка одного пристрою
});
```

Так одночасно в пам'яті — лише один невеликий об'єкт. Через цю функцію
обробляються `apps.json`, `devices.json`, `scheduler.json`,
`device_types.json`, `provision.json`.

> **Компроміс.** Реалізація читає файл побайтово й накопичує об'єкт через
> `String +=`, тож часті виклики (щосекунди у `HandleControlsCache`, на кожен
> ESP-NOW-пакет у `processEspNowPacket`) самі навантажують SPI та фрагментують
> heap. Гаряча логіка має кешувати вже розпарсені дані в RAM і не перечитувати
> файл на кожній ітерації.

## 2. Життєвий цикл — скінченний автомат

`controller_s3/opermodes.h` визначає `enum OperationMode`. Переходи в `controller_s3.ino::loop()`:

```mermaid
stateDiagram-v2
    [*] --> BOOT
    BOOT --> CONNECT_TO_WIFI : setup() завершено
    CONNECT_TO_WIFI --> SYNC_TIME : Wi-Fi підключено, ESP-NOW ініціалізовано
    CONNECT_TO_WIFI --> WIFI_ERROR : таймаут 15 с
    WIFI_ERROR --> CONNECT_TO_WIFI : пауза 5 с (лічильник помилок++)
    WIFI_ERROR --> [*] : error_count > 5 → ESP.restart()
    SYNC_TIME --> NORMAL_MODE : NTP/RTC, mDNS, веб-сервер, BLE запущено
    NORMAL_MODE --> CONNECT_TO_WIFI : Wi-Fi втрачено, AP доступна
    NORMAL_MODE --> WIFI_ERROR : Wi-Fi втрачено, AP недоступна
```

### `setup()`
1. `Serial.begin(115200)`, `setupStatusLed()`, `setupmainsdetector()`
2. `initSD()` — монтує LittleFS (порожній розділ на першому старті форматує)
3. `loadDebugSettings()` — маска тегів логування
4. `rtcInit(21, 19)` — зовнішній RTC по I²C
5. `loadSettings()`, `loadSecuritySettings()`, `initNotifications()`, `initAudioNotify()`, `initKwsBus()`
6. `ensureSystemDevices()` — гарантує наявність системних записів у `devices.json` (мережа 220 В, BMS тощо)
7. `clearAllCache()` → перехід у `CONNECT_TO_WIFI`

### `SYNC_TIME`
- `isInternetAvailable()` → `SyncInternetTime()` (NTP); при невдачі — `rtcLoadToSystem()`
- Успішний NTP → `rtcSaveFromSystem()`
- `startMDNS(mdnsHostname)` (налаштування id 5, типово `domovyk`), `setupWebServer()`, `initBmsBle()` (BLE вмикається **лише після** Wi-Fi)

### `NORMAL_MODE` — порядок викликів у циклі
```
telegramProcess()            // черга повідомлень Telegram (поза switch)
audioNotifyLoop()            // програвання WAV; якщо грає — решта циклу пропускається
processCloudSync()           // раз на 60 с, блокуючий HTTPS (wifiClientBusy)
sdFillTick()                 // наповнення флешу з релізу: файл за прохід
mdnsTick()                   // ім'я в мережі, пошук інших контролерів
processNotifications()       // автомат сповіщень по alert-id застосунків
rtcPeriodicSync()
cleanupOldLogs()             // ретенція 5 днів
processCandidateQueue()      // черга провізії нових пристроїв
── Драйвери ──
processDsBus()               // DS18B20 (неблокуюча конверсія)
processAllBms()              // BMS по BLE (автомат BMS_*)
loggerTick()                 // запис історії у CSV кожні 5 хв
readBlePresence()            // presence-мітки
readKws()                    // лічильники KWS по RS485
HandleControlsCache()        // синхронізація бажаного стану реле
readGPIO()                   // мережа 220 В / УЗО
processRestData()            // пакети зовнішніх REST-пристроїв
handlePolling()              // опитування ESP-NOW-вузлів
processEspNowPackets()       // розбір вхідних ESP-NOW-пакетів
nodeOtaLoop()                // OTA ESP-NOW-вузлів
processGoogleCommands()      // виконання команд із хмари
sendGoogleCommandAck()       // надсилання ACK
processForecastFetch()       // прогноз Open-Meteo для енергоменеджера (за командою хмари)
── Застосунки ──
processChargerLogic()
handleScheduler()
processValueStateLogic()
processTimeValuesLogic()
processthermoStateLogic()
processsolarStateLogic()
processDetectorLogic()
```

## 3. Прапорець `wifiClientBusy`

`controller_s3/cloudsync.cpp` виставляє `wifiClientBusy = true` перед блокуючим HTTPS-запитом
до Google (бібліотека `ESP_SSLClient` синхронна). Поки він `true`:
- `loop()` у `NORMAL_MODE` виходить одразу після `processCloudSync()` (`if (wifiClientBusy) break;`);
- веб-сервер повертає `429` на `/` та частину ендпойнтів.

Будь-який новий блокуючий мережевий код **зобов'язаний** виставляти/знімати цей прапорець.

## 4. Потік даних датчик → UI

1. **Драйвер** читає фізичну величину (напр. `readKws()` → напруга лічильника).
2. Обчислює ключ: `key = makeKey(makeDataKey("RS485", "1"), "voltage")`.
3. `setValue(key, value)` → оновлює `cache[]`, ставить `online = true`, `lastSuccessTs`.
4. **Застосунок** (напр. `charger`) у своєму `process*Logic()` читає `getValue(key, v)`,
   застосовує логіку, за потреби викликає `setControlValue(controlKey, state)`.
5. **`HandleControlsCache()`** доставляє бажаний стан реле на фізичний пристрій
   (ESP-NOW / RS485), з ретраями та лічильником помилок.
6. **Веб-сервер** на запит `/api/apps/status` серіалізує стан застосунків:
   `handleAppByType()` → відповідний `handle*()` формує JSON із кешу.
7. **Cloud sync** пакує той самий стан у `writeCloudPayload()` і POST-ить у Google.

## 5. Підсистема сповіщень

`controller_s3/notification.cpp`:
- Кожен застосунок має `alert` з унікальним `id` (див. `apps.json`).
- `updateNotification(id, condition)` — умовний тригер; автомат зберігає прапорці
  `NF_ALERT | NF_TEXT_SENT | NF_AUDIO_SENT`, щоб не дублювати.
- Текст → черга Telegram (`TG_QUEUE_SIZE = 5`, інтервал `TG_SEND_INTERVAL = 3000` мс).
- Звук → черга аудіо (`AUDIO_QUEUE_SIZE = 3`), програвання WAV із флешу.
- Прапорець `alert.night` — сповіщення лише вночі (межі — `settings.json`).

## 6. Логування

`controller_s3/debug_log.cpp` — тегова система (`enum LogTag`, бітова маска, близько 20 тегів:
`LOG_CORE`, `LOG_ESPNOW`, `LOG_CHARGER`, `LOG_GOOGLE`, …).
- Вихід одночасно у `Serial` та у файл у флеші (`loggerCfg.serialEnabled` / `sdEnabled`).
- Маска зберігається у `/debug_settings.json`, керується через `/api/log/*` та `logs.html`.
- Історичні дані (температури кімнат, стан застосунків) → `/rooms.csv`, `/log.csv`,
  ретенція `LOG_RETENTION_DAYS = 5`.

## 7. Обмеження та інваріанти

| Параметр | Значення | Джерело |
|---|---|---|
| Макс. параметрів у кеші | 100 | `MAX_VALUES` (`data.h`) |
| Лічильників KWS | без ліміту, опитування по одному за прохід | `kwsRS485.cpp` |
| Кімнат опалення | 8 | `ROOM_COUNT` (`measurement.h`) |
| Вікно провізії | 180 000 мс | `PROVISION_WINDOW` (`provision.h`) |
| Інтервал cloud sync | 60 000 мс | `CLOUD_SYNC_INTERVAL` (`cloudsync.h`) |
| Період опитування ESP-NOW-вузла | свій для кожного вузла | `pollInterval` у `devices.json` |
| Таймаут Wi-Fi | 15 000 мс | `WIFI_TIMEOUT` (`controller_s3.ino`) |
| Ліміт помилок Wi-Fi до рестарту | 5 | `ERRORS_LIMIT` (`controller_s3.ino`) |

Незмінні алгоритми (від них залежать збережені `*.json`):
`hash32` (djb2), `makeKey`, `makeDataKey`, `appIdHash`.
