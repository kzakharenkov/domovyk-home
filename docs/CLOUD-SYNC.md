# Хмарна синхронізація, Telegram, погода

Реалізація — `main/cloudsync.cpp`, `main/notification.cpp`, `main/securityApi.cpp`.
**Уся інтеграція опціональна** — без токенів контролер повноцінно працює локально.

---

## 1. Google Apps Script

### Серверний код
Код Apps Script — у репозиторії, тека [`apps-script/`](../apps-script/)
(витягнутий через `clasp clone`, див. [`apps-script/README.md`](../apps-script/README.md)):

| Тека | Роль |
|---|---|
| `apps-script/cloudless/` | Основний проєкт: `doPost` — ендпойнт, куди push-ить контролер (`network.js`), черга команд (`commands.js`), історія в Google Sheet (`data.js`), Telegram (`telegram.js`), watchdog. Опубліковано як бібліотеку. |
| `apps-script/cloudless-private/` | Приватний веб-фронтенд; використовує `cloudless` як бібліотеку через проксі `server*()` в `api.js`. |

> `clasp deploy` (новий deployment) змінює URL `/exec` → тоді треба оновити
> `GoogleToken` у `security_settings.json`. Для звичайних змін — `clasp redeploy`.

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

### Цикл (`processCloudSync()` → `sendPostToGoogle()`)
```mermaid
sequenceDiagram
    participant ESP as ESP32
    participant GAS as Apps Script

    Note over ESP: кожні 60 с (CLOUD_SYNC_INTERVAL), якщо largest heap ≥ 25 КБ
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
  "fwVersion": "1.1.26 Aug 31 2026 14:06:00",
  "name": "Основний",                         // з controllers.json за локальним IP
  "weatherToken": "...",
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
Усі три операції (`sendPostToGoogle`, `processGoogleCommands`, `sendGoogleCommandAck`)
пропускаються, якщо `heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 25000`.

---

## 2. Telegram

`main/notification.cpp` + `securityCfg.telegramToken` / `telegramChatId`.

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

`securityCfg.WeatherToken` передається у cloud-payload (`weatherToken`) — фактичний
запит погоди виконує **Apps Script**, а не контролер. Координати — з `settings.json`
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
  String WeatherToken;
};
```
API: `GET/POST /api/security/settings` (`securityApi.cpp`), сторінка `settings.html`.
Завантаження — `loadSecuritySettings()` у `setup()`.

> **Секрет.** Цей файл, `GoogleToken`, `telegramToken` і LMK-ключі ESP-NOW — реальні
> облікові дані робочого будинку. Не виносити в комміти, чат, зовнішні сервіси,
> приклади документації.
