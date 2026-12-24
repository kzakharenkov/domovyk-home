# Хмарна синхронізація, Telegram, погода

> English: [../CLOUD-SYNC.md](../CLOUD-SYNC.md)

Реалізація — `controller_s3/cloudsync.cpp`, `controller_s3/notification.cpp`, `controller_s3/securityApi.cpp`.
**Уся інтеграція опціональна** — без токенів контролер повноцінно працює локально.

---

## 1. Google Apps Script

### Серверний код
Код Apps Script — у репозиторії, тека [`apps-script/domovyk/`](../../apps-script/domovyk/):

| Тека | Роль |
|---|---|
| `apps-script/domovyk/` | Схема для нових користувачів (і публічного репозиторію): оболонка `shell/` у шаблонній таблиці + підписаний пакет `cloud/` (зведено з двох попередніх). Опис — [`apps-script/domovyk/README.md`](../../apps-script/domovyk/README.md). |


### Призначення
Контролер не має публічного IP. Замість власного сервера він спілкується з
**Google Apps Script Web App**, який виступає поштовою скринькою:
- контролер **push-ить** свій стан (upload);
- скрипт **накопичує команди** від зовнішнього застосунку;
- контролер **забирає команди** у відповіді на той самий POST.

### Налаштування
`security_settings.json → GoogleToken` — ідентифікатор деплою Apps Script
(частина URL `/macros/s/<GoogleToken>/exec`). Порожній токен → синхронізація вимкнена.

### Транспорт
- Бібліотека `ESP_SSLClient` (`https://github.com/mobizt/ESP_SSLClient`) поверх `WiFiClient`.
- `ssl_client.setInsecure()` — без перевірки сертифіката.
- `setBufferSizes(3072, 1024)` — збільшений RX-буфер під довгий URL 302-редіректу Google.
- `executeGoogleRequest()` **вручну** відпрацьовує ланцюг редіректів
  `script.google.com` → `script.googleusercontent.com`.
- Виклик **блокуючий** → на весь час `wifiClientBusy = true`.
- **ESP32-S3 з 2.1.10:** знімок не тримає цикл, поки Apps Script його обробляє (22.12: медіана 4,2 с, до 11,5 с;
  раніше цикл стояв ~6 с щохвилини). Блокують лише TLS-з'єднання й запис (~1 с кожне): POST → `CLOUD_WAIT_REPLY`,
  далі на кожному проході циклу (не частіше ніж раз на 100 мс) — лише перевірка, чи прийшла відповідь, потім
  переадресація + GET + команди у файл. `wifiClientBusy` увесь час `true`: інші HTTPS-обміни, нова сесія BMS,
  `sdfill`, ACK команд і OTA чекають; решта циклу працює, `/api/apps/status` віддається (`cloudWaitingReply()`).
  Раз на 10 хв у журнал (тег CORE) — рядок `[Cloud]`: обміни, середня тривалість, скільки стояв цикл; окремий рядок,
  якщо стояв > 3 с. ACK команд лишився блокуючим (рідкий і короткий).

### Цикл (`processCloudSync()` → `sendPostToGoogle()`)
```mermaid
sequenceDiagram
    participant ESP as Контролер (ESP32-S3)
    participant GAS as Apps Script

    Note over ESP: кожні 60 с (CLOUD_SYNC_INTERVAL), якщо largest heap ≥ 12 КБ
    ESP->>ESP: wifiClientBusy = true
    ESP->>ESP: writeCloudPayload() → підрахунок довжини (CountClient)
    ESP->>GAS: POST /macros/s/<token>/exec (JSON-знімок стану)
    GAS-->>ESP: 302 → googleusercontent.com
    ESP->>GAS: GET (за редіректом)
    GAS-->>ESP: 200 + тіло = масив команд
    ESP->>ESP: saveChunkedResponseToFile() → /google_commands.json
    ESP->>ESP: ssl_client.stop(); wifiClientBusy = false
```

### Payload (upload) — `writeCloudPayload()`
```jsonc
{
  "controllerId": "AA:BB:CC:DD:EE:FF",       // MAC Wi-Fi
  "fwVersion": "2.0.1 Dec 18 2026 16:34:03",
  "name": "Основний",                         // з controllers.json за локальним IP
  "status":    { ... },   // writeStatusJson  — системні статуси
  "values":    { ... },   // writeValuesJson  — кеш значень (ValueEntry)
  "controls":  { ... },   // writeControlsJson — кеш керувань (ControlEntry)
  "scheduler": { ... }    // writeSchedulerJson — події розкладу
}
```
Формується **потоково** у `Print&`; довжина рахується попереднім проходом
через `CountClient` (порожній `Print`, що лише лічить байти).

### Команди (download) — `processGoogleCommands()`
Перевірка `/google_commands.json` кожні 10 с. Формат:
```jsonc
{ "commands": [
  { "id": "<cmdId>", "type": "set_control",   "payload": { "key": <uint32>, "value": { "state": 1 } } },
  { "id": "<cmdId>", "type": "save_scheduler", "payload": { ...scheduler.json... } },
  { "id": "<cmdId>", "type": "save_settings",  "payload": { "night_start": 23, "night_end": 8, "lat": .., "lon": .. } }
]}
```
| `type` | Дія | Обробник |
|---|---|---|
| `set_control` | `setControlValue(key, state)` | `data.cpp` |
| `save_scheduler` | `saveSchedulerJson(payload)` | `schedularAPI.cpp` |
| `save_settings` | `saveSettingsFromJson(payload)` | `cloudsync.cpp` |
| `fetch_forecast` | `saveForecastRequest(payload)` → `/forecast_req.json` | `cloudsync.cpp` |

**`fetch_forecast` (з 1.1.64)** — прогноз Open-Meteo для енергоменеджера через контролер.
- **Навіщо.** З Google Apps Script Open-Meteo часто відповідає 429: добовий ліміт рахується на
  IP, а IP у Google спільні. З домашньої IP ліміт наш власний.
- **Формат.** `payload = { "urls": ["http://api.open-meteo.com/…", …], "sig": "<підпис масивів>" }`.
  URL будує хмара. Дозволено лише `http://api.open-meteo.com/`, до 4 URL.
- **Виконання.** Сама команда лише записує запит. HTTP виконує окремий крок циклу
  `processForecastFetch()`: команди розбираються під SD-замком (BUG-33), і робити це там не можна.
  - Звичайний HTTP без TLS: дані публічні, а TLS коштує ~40 КБ суцільної пам'яті.
  - Перед запитом перевіряється вільна пам'ять (≥ 20 КБ найбільшого блоку).
  - Кожна відповідь пишеться в окремий файл, перевіряється на коректний JSON потоковим розбором і
    лише потім іде в `/forecast.json` (невдалий запит — `null`).
  - Жоден запит не вдався — повтор через 5 хв.
- **Відправка.** `writeCloudPayload()` дописує в знімок поле `"forecast": {sig, results:[…]}`.
  Після прийнятого POST файл видаляється. `doPost` зберігає прогноз у
  `forecast_raw_<controllerId>` (лише погодинна частина) і прибирає поле зі знімка, бо ліміт
  значення `last_status` ~9 КБ.

Після обробки формується `/google_ack.json`:
```jsonc
{ "type": "ack", "results": [ { "id": "<cmdId>", "status": "ok" | "error" } ] }
```
`/google_commands.json` видаляється.

### Підтвердження — `sendGoogleCommandAck()`
Кожні 10 с: якщо є `/google_ack.json` → POST його вмісту на той самий URL →
при успіху файл видаляється. Наступний блок команд не обробляється, поки
попередній ACK не відправлено.

### Захист від нестачі пам'яті
Обмін пропускається, якщо `heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < HEAP_SSL_BLOCK`
(12 КБ, `debug_log.h`); пропуск через пам'ять — повтор через 10 с (`CLOUD_LOWMEM_RETRY_MS`).

### Читання значень ззовні (хмара з 1.2.10, `readApi.js`)
Інший скрипт Google — наприклад, повідомлення громади в іншому акаунті Google, який не може підключити цей
проєкт як бібліотеку, — раз на хвилину читає кілька значень без права керування: `POST` на розгортання хмари
`{"type":"read_values","key":"<ключ>"}` → `{"result":"ok","values":[{"controller","key","label","value","valid",
"ageMin"}]}` (з останнього знімка; `ageMin` — хвилин від його приходу). Ключ — окремий від ключів контролера й
конструктора (ті можуть керувати реле); зберігається лише SHA-256. Віддаються лише значення, позначені на сторінці
налаштувань («Читання значень ззовні»: відмітити, «Створити ключ» — адреса й ключ показуються один раз,
«Вимкнути доступ»), до 20.

---

## 2. Telegram

`controller_s3/notification.cpp` + `securityCfg.telegramToken` / `telegramChatId`.

- `loadTelegramConfig()` — читання токена/chatId із `security_settings.json`.
- `tgEnqueue(text)` — черга `TG_QUEUE_SIZE = 5` повідомлень.
- `telegramProcess()` викликається на початку кожного `loop()` (поза `switch`),
  але **не** поки `wifiClientBusy`.
- Мін. інтервал між повідомленнями — `TG_SEND_INTERVAL = 3000 мс`.
- `urlEncode()` для тексту; HTTPS через `WiFiClientSecure`.
- Джерело повідомлень — автомат сповіщень (`updateNotification` → `alertText`/`normalText`
  застосунку), а також системні події (мережа 220 В, УЗО, перезавантаження).

---

## 3. Погода

І локальна `index.html`, і Google-сторінка беруть прогноз погоди **напряму з Open-Meteo** у браузері (без ключа,
з IP глядача, тож спільний ліміт IP Google не заважає), місто — геокодером Open-Meteo. Прогноз сонця для
енергоменеджера бере контролер за командою `fetch_forecast` (вище); немає його — хмара пробує Open-Meteo напряму,
далі збережений прогноз, не старший за добу, інакше планує без сонця. Під погодинною температурою Google-сторінка
показує погодинний прогноз сонця енергоменеджера (кВт·год за годину, з калібруванням). Ключа погоди з 1.1.94 немає.
Координати — з `settings.json`
(`lat`/`lng`, поля `id:3`/`id:4`). Використовується застосунками з `view: "weather"`
(вулична температура, панелі сонця) та для нічного режиму / розрахунку світлового дня.

---

## 4. Безпекові налаштування (`security_settings.json`)

```c
struct SecuritySettings {
  String wifiSSID, wifiPassword;
  String otaPin;              // PIN для UI та OTA
  String telegramChatId, telegramToken;
  String GoogleToken;         // деплой Apps Script
};
```
API: `GET/POST /api/security/settings` (`securityApi.cpp`), сторінка `settings.html`.
Завантаження — `loadSecuritySettings()` у `setup()`.

> **Секрет.** Цей файл, `GoogleToken`, `telegramToken` і LMK-ключі ESP-NOW — реальні
> облікові дані робочого будинку. Не виносити в комміти, чат, зовнішні сервіси,
> приклади документації.
