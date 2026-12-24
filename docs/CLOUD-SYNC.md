# Cloud sync, Telegram, weather

> Українською: [uk/CLOUD-SYNC.md](uk/CLOUD-SYNC.md)

Implementation — `controller_s3/cloudsync.cpp`, `controller_s3/notification.cpp`, `controller_s3/securityApi.cpp`.
**All of this is optional** — without tokens the controller works fully on the local network.

---

## 1. Google Apps Script

### Server code
The Apps Script code is in [`apps-script/domovyk/`](../apps-script/domovyk/) (see its
[README](../apps-script/domovyk/README.md)):

| Folder | Role |
|---|---|
| `apps-script/domovyk/shell/` | A small shell bound to your copy of the template spreadsheet: `doGet`/`doPost`, `api()` for the pages, trigger wrappers, the loader, signature check (`ecdsa.js`), the menu and the setup wizard |
| `apps-script/domovyk/cloud/` | All the logic and pages, delivered as a signed bundle: the endpoint the controller pushes to (`network.js`), the command queue (`commands.js`), history in a Google Sheet (`data.js`), Telegram (`telegram.js`), the watchdog, the energy manager |

The shell downloads the bundle from the GitHub release, checks its ECDSA signature and SHA-256, and runs it;
the code never rewrites itself.

### Purpose
The controller has no public IP. Instead of its own server it talks to a **Google Apps Script Web App** that
works as a mailbox:
- the controller **pushes** its state (upload);
- the script **collects commands** from the remote pages and Telegram;
- the controller **picks up the commands** in the answer to the same POST.

### Settings
`security_settings.json → GoogleToken` — the Apps Script deployment id (part of the URL
`/macros/s/<GoogleToken>/exec`). An empty token → sync is off. A new deployment changes the `/exec` URL —
then `GoogleToken` has to be updated.

### Transport
- The `ESP_SSLClient` library (`https://github.com/mobizt/ESP_SSLClient`) on top of `WiFiClient`.
- `ssl_client.setInsecure()` — the certificate is not checked.
- `setBufferSizes(3072, 1024)` — a larger RX buffer for Google's long 302 redirect URL.
- `executeGoogleRequest()` follows the redirect chain `script.google.com` → `script.googleusercontent.com`
  **by hand**.
- The call is **blocking** → `wifiClientBusy = true` for its whole duration.
- **ESP32-S3 from 2.1.10:** the snapshot does not hold the loop while Apps Script processes it (22.12: median 4.2 s,
  up to 11.5 s; the loop used to stand ~6 s every minute). Only the TLS connections and the writes block (~1 s each):
  POST → `CLOUD_WAIT_REPLY`, then every loop pass (at most once per 100 ms) only checks whether the reply has come,
  then redirect + GET + commands to the file. `wifiClientBusy` stays `true` the whole time: other HTTPS exchanges,
  a new BMS session, `sdfill`, the command ACK and OTA wait; the rest of the loop runs, and `/api/apps/status` is
  served (`cloudWaitingReply()`). Every 10 min a `[Cloud]` summary line goes to the log (tag CORE): exchanges, mean
  duration, how long the loop stood; a separate line if it stood > 3 s. The command ACK stays blocking (rare, short).

### Cycle (`processCloudSync()` → `sendPostToGoogle()`)
```mermaid
sequenceDiagram
    participant ESP as Controller (ESP32-S3)
    participant GAS as Apps Script

    Note over ESP: every 60 s (CLOUD_SYNC_INTERVAL), if the largest heap block ≥ 12 KB
    ESP->>ESP: wifiClientBusy = true
    ESP->>ESP: writeCloudPayload() → length count (CountClient)
    ESP->>GAS: POST /macros/s/<token>/exec (JSON state snapshot)
    GAS-->>ESP: 302 → googleusercontent.com
    ESP->>GAS: GET (following the redirect)
    GAS-->>ESP: 200 + body = array of commands
    ESP->>ESP: saveChunkedResponseToFile() → /google_commands.json
    ESP->>ESP: ssl_client.stop(); wifiClientBusy = false
```

### Payload (upload) — `writeCloudPayload()`
```jsonc
{
  "controllerId": "AA:BB:CC:DD:EE:FF",       // Wi-Fi MAC
  "fwVersion": "2.0.1 Dec 18 2026 16:34:03",
  "name": "Main",                             // from controllers.json by local IP
  "status":    { ... },   // writeStatusJson  — system statuses
  "values":    { ... },   // writeValuesJson  — value cache (ValueEntry)
  "controls":  { ... },   // writeControlsJson — control cache (ControlEntry)
  "scheduler": { ... }    // writeSchedulerJson — schedule events
}
```
Built **as a stream** into a `Print&`; the length is counted by a first pass through `CountClient` (an empty
`Print` that only counts bytes).

### Commands (download) — `processGoogleCommands()`
`/google_commands.json` is checked every 10 s. Format:
```jsonc
{ "commands": [
  { "id": "<cmdId>", "type": "set_control",   "payload": { "key": <uint32>, "value": { "state": 1 } } },
  { "id": "<cmdId>", "type": "save_scheduler", "payload": { ...scheduler.json... } },
  { "id": "<cmdId>", "type": "save_settings",  "payload": { "night_start": 23, "night_end": 8, "lat": .., "lon": .. } }
]}
```
| `type` | Action | Handler |
|---|---|---|
| `set_control` | `setControlValue(key, state)` | `data.cpp` |
| `save_scheduler` | `saveSchedulerJson(payload)` | `schedularAPI.cpp` |
| `save_settings` | `saveSettingsFromJson(payload)` | `cloudsync.cpp` |
| `fetch_forecast` | `saveForecastRequest(payload)` → `/forecast_req.json` | `cloudsync.cpp` |

**`fetch_forecast` (since 1.1.64)** — the Open-Meteo forecast for the energy manager, fetched by the
controller.
- **Why.** From Google Apps Script, Open-Meteo often answers 429: the daily limit is counted per IP, and
  Google's IPs are shared. From the home IP the limit is our own.
- **Format.** `payload = { "urls": ["http://api.open-meteo.com/…", …], "sig": "<arrays signature>" }`. The
  cloud builds the URLs. Only `http://api.open-meteo.com/` is allowed, up to 4 URLs.
- **Execution.** The command itself only stores the request. The HTTP request is made by a separate loop step,
  `processForecastFetch()`: commands are parsed under the SD lock (BUG-33), and that is no place for it.
  - Plain HTTP without TLS: the data is public, and TLS costs ~40 KB of contiguous memory.
  - Free memory is checked before the request (≥ 20 KB largest block).
  - Every answer goes to a separate file, is checked for valid JSON by a streaming parse, and only then goes
    into `/forecast.json` (a failed request — `null`).
  - If no request succeeded — retry in 5 minutes.
- **Sending.** `writeCloudPayload()` adds the field `"forecast": {sig, results:[…]}` to the snapshot. After an
  accepted POST the file is deleted. `doPost` stores the forecast in `forecast_raw_<controllerId>` (hourly
  part only) and removes the field from the snapshot, because the `last_status` value is limited to ~9 KB.

After processing, `/google_ack.json` is created:
```jsonc
{ "type": "ack", "results": [ { "id": "<cmdId>", "status": "ok" | "error" } ] }
```
`/google_commands.json` is deleted.

### Acknowledgement — `sendGoogleCommandAck()`
Every 10 s: if `/google_ack.json` exists → POST its contents to the same URL → on success the file is
deleted. The next block of commands is not processed until the previous ACK has been sent.

### Low memory protection
The exchange is skipped if `heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < HEAP_SSL_BLOCK` (12 KB,
`debug_log.h`); after a skip for memory it retries in 10 s (`CLOUD_LOWMEM_RETRY_MS`).

### Reading values from outside (cloud 1.2.10+, `readApi.js`)
Another Google script — for example community notifications running in a different Google account, which
cannot use this project as a library — can read a few values once a minute without any control rights:
`POST` to the cloud deployment `{"type":"read_values","key":"<key>"}` → `{"result":"ok","values":[{"controller",
"key","label","value","valid","ageMin"}]}` (from the latest snapshot; `ageMin` — minutes since it arrived).
The key is separate from the controller and builder keys (those can switch relays); only its SHA-256 is stored.
Only the values ticked on the settings page ("Reading values from outside": tick, "Create key" — the URL and the
key are shown once, "Turn off access") are returned, up to 20.

---

## 2. Telegram

`controller_s3/notification.cpp` + `securityCfg.telegramToken` / `telegramChatId`.

- `loadTelegramConfig()` — reads the token/chatId from `security_settings.json`.
- `tgEnqueue(text)` — a queue of `TG_QUEUE_SIZE = 5` messages.
- `telegramProcess()` is called at the start of every `loop()` (outside the `switch`), but **not** while
  `wifiClientBusy`.
- Minimum interval between messages — `TG_SEND_INTERVAL = 3000 ms`.
- `urlEncode()` for the text; HTTPS through `WiFiClientSecure`.
- The messages come from the notification state machine (`updateNotification` → the app's
  `alertText`/`normalText`) and from system events (230 V mains, RCD, restart).

---

## 3. Weather

Both the local `index.html` and the Google page take the weather forecast **straight from Open-Meteo** in the
browser (no key, from the viewer's own IP, so Google's shared IP limit does not apply); the city is found with
the Open-Meteo geocoder. The solar forecast for the energy manager is fetched by the controller on the
`fetch_forecast` command (above); if it is missing, the cloud tries Open-Meteo directly, then a saved forecast
no older than a day, otherwise plans without sun. Below the hourly temperatures the Google page shows the energy
manager's hourly solar forecast (kWh per hour, with its calibration). Since 1.1.94 there is no weather key.
Coordinates come from `settings.json` (`lat`/`lng`, fields `id:3`/`id:4`). Used by apps with
`view: "weather"` (outdoor temperature, solar panels) and for night mode / daylight calculation.

---

## 4. Security settings (`security_settings.json`)

```c
struct SecuritySettings {
  String wifiSSID, wifiPassword;
  String otaPin;              // PIN for the UI and OTA
  String telegramChatId, telegramToken;
  String GoogleToken;         // Apps Script deployment
};
```
API: `GET/POST /api/security/settings` (`securityApi.cpp`), page `settings.html`. Loaded by
`loadSecuritySettings()` in `setup()`.

> **Secret.** This file, `GoogleToken`, `telegramToken` and the ESP-NOW LMK keys are real credentials of a
> house. Never put them into commits, issues, chats, external services or documentation examples.
