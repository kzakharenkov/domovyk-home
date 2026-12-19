# Architecture

> Українською: [uk/ARCHITECTURE.md](uk/ARCHITECTURE.md)

> **Controller: ESP32-S3, firmware 2.x (`controller_s3/`).** There is no SD card: configs, web pages, sounds
> and logs live in LittleFS in the module's flash (7.9 MB partition). Many names still say "SD" for historical
> reasons (`sd_manager`, `SdLock`, `sdReplaceFile`, `/api/sdfill/*`) — read them as "the file system".
> Version numbers 1.1.x below refer to the earlier ESP32 firmware the 2.x line grew from.

## 1. Overview

The controller firmware is a single ESP32-S3 program built around a **cooperative loop** (`loop()`), with no
separate FreeRTOS tasks for application logic. Every subsystem is a **non-blocking state machine** driven
by `millis()` timers.

```
                         ┌───────────────────────────────────────────┐
                         │                 ESP32-S3                   │
                         │                                           │
   Sensors ──────────────┤  Drivers → Value cache (RAM) → Apps        │
   (DS/BLE/KWS/GPIO/      │       ▲            │              │        │
    ESP-NOW)              │       │            ▼              ▼        │
                         │   LittleFS      Web server    Control       │
                         │  (configs,       /api/*       (relays,      │
                         │   UI, logs)        │          valves)       │
                         │       │            │              │        │
                         └───────┼────────────┼──────────────┼────────┘
                                 │            │              │
                          Cloud sync     Local UI      ESP-NOW / RS485
                        (Google Apps   (domovyk.local)  outgoing commands
                         Script, TG)
```

### 1.1. Why files and not RAM

The ESP32-S3 has **little internal RAM**: once Wi-Fi, BLE (NimBLE), the TLS stack and AsyncTCP are up, little
contiguous heap is left, and it fragments quickly. So the project deliberately **does not keep state in
memory**:

- All configuration, device registries, apps, schedules and logs live in files in flash (LittleFS)
  (`*.json`, `*.csv`) and are **read on demand**.
- Only small structures stay in memory: the value cache `ValueEntry cache[100]`, the control cache, parsed
  app keys (`std::vector<*State>`), queues (Telegram, audio, ESP-NOW Rx, provisioning candidates).
- Large JSON files are never loaded whole into a `JsonDocument`; they are walked element by element with
  `parseJsonArrayFromFile()` (see §1.2).
- Web API responses are **streamed** into a `Print&` instead of being built as a string.
- Cloud sync and Telegram check `heap_caps_get_largest_free_block()` first and skip the iteration if the
  block is below 12 KB (`HEAP_SSL_BLOCK`).

### 1.2. `parseJsonArrayFromFile()` — streaming JSON

`controller_s3/sd_manager.cpp`. Instead of `deserializeJson(doc, file)` for the whole file, this helper finds an
array by key and calls a callback **for each element separately**, passing only that element's text:

```c
parseJsonArrayFromFile("/devices.json", "devices", [&](const String& objJson) {
    StaticJsonDocument<1024> doc;          // a document for ONE element, not for the file
    if (deserializeJson(doc, objJson)) return;
    // handle one device
});
```

Only one small object is in memory at a time. `apps.json`, `devices.json`, `scheduler.json`,
`device_types.json` and `provision.json` are all processed this way.

> **Trade-off.** The implementation reads the file byte by byte and accumulates the object with
> `String +=`, so frequent calls (every second in `HandleControlsCache`, on every ESP-NOW packet in
> `processEspNowPacket`) load the SPI bus and fragment the heap themselves. Hot logic should cache parsed
> data in RAM and not re-read the file on every iteration.

## 2. Life cycle — the state machine

`controller_s3/opermodes.h` defines `enum OperationMode`. Transitions happen in `controller_s3.ino::loop()`:

```mermaid
stateDiagram-v2
    [*] --> BOOT
    BOOT --> CONNECT_TO_WIFI : setup() done
    CONNECT_TO_WIFI --> SYNC_TIME : Wi-Fi connected, ESP-NOW initialised
    CONNECT_TO_WIFI --> WIFI_ERROR : 15 s timeout
    WIFI_ERROR --> CONNECT_TO_WIFI : 5 s pause (error counter++)
    WIFI_ERROR --> [*] : error_count > 5 → ESP.restart()
    SYNC_TIME --> NORMAL_MODE : NTP/RTC, mDNS, web server, BLE started
    NORMAL_MODE --> CONNECT_TO_WIFI : Wi-Fi lost, AP visible
    NORMAL_MODE --> WIFI_ERROR : Wi-Fi lost, AP not visible
```

### `setup()`
1. `Serial.begin(115200)`, `setupStatusLed()`, `setupmainsdetector()`
2. `initSD()` — mounts LittleFS (formats an empty partition on the first start)
3. `loadDebugSettings()` — log tag mask
4. `rtcInit(21, 19)` — external RTC over I²C
5. `loadSettings()`, `loadSecuritySettings()`, `initNotifications()`, `initAudioNotify()`, `initKwsBus()`
6. `ensureSystemDevices()` — makes sure the system entries exist in `devices.json` (230 V mains, BMS, etc.)
7. `clearAllCache()` → go to `CONNECT_TO_WIFI`

### `SYNC_TIME`
- `isInternetAvailable()` → `SyncInternetTime()` (NTP); on failure — `rtcLoadToSystem()`
- Successful NTP → `rtcSaveFromSystem()`
- `startMDNS(mdnsHostname)` (setting id 5, `domovyk` by default), `setupWebServer()`, `initBmsBle()` (BLE
  starts **only after** Wi-Fi)

### `NORMAL_MODE` — call order in the loop
```
telegramProcess()            // Telegram message queue (outside the switch)
audioNotifyLoop()            // WAV playback; while playing, the rest of the loop is skipped
processCloudSync()           // every 60 s, blocking HTTPS (wifiClientBusy)
sdFillTick()                 // filling the flash from the release: one file per pass
mdnsTick()                   // network name, discovery of other controllers
processNotifications()       // notification state machine by app alert id
rtcPeriodicSync()
cleanupOldLogs()             // 5-day retention
processCandidateQueue()      // provisioning queue for new devices
── Drivers ──
processDsBus()               // DS18B20 (non-blocking conversion)
processAllBms()              // BMS over BLE (BMS_* state machine)
loggerTick()                 // history to CSV every 5 min
readBlePresence()            // presence tags
readKws()                    // KWS energy meters over RS485
HandleControlsCache()        // sync the desired relay state
readGPIO()                   // 230 V mains / RCD
processRestData()            // packets from external REST devices
handlePolling()              // polling ESP-NOW nodes
processEspNowPackets()       // parsing incoming ESP-NOW packets
nodeOtaLoop()                // OTA of ESP-NOW nodes
processGoogleCommands()      // running commands from the cloud
sendGoogleCommandAck()       // sending the ACK
processForecastFetch()       // Open-Meteo forecast for the energy manager (on a cloud command)
── Apps ──
processChargerLogic()
handleScheduler()
processValueStateLogic()
processTimeValuesLogic()
processthermoStateLogic()
processsolarStateLogic()
processDetectorLogic()
```

## 3. The `wifiClientBusy` flag

`controller_s3/cloudsync.cpp` sets `wifiClientBusy = true` before a blocking HTTPS request to Google (the
`ESP_SSLClient` library is synchronous). While it is `true`:
- `loop()` in `NORMAL_MODE` returns right after `processCloudSync()` (`if (wifiClientBusy) break;`);
- the web server answers `429` on `/` and some endpoints.

Any new blocking network code **must** set and clear this flag.

## 4. Data flow from sensor to UI

1. A **driver** reads a physical value (e.g. `readKws()` → meter voltage).
2. It computes the key: `key = makeKey(makeDataKey("RS485", "1"), "voltage")`.
3. `setValue(key, value)` → updates `cache[]`, sets `online = true` and `lastSuccessTs`.
4. An **app** (e.g. `charger`) reads `getValue(key, v)` in its `process*Logic()`, applies its logic and,
   if needed, calls `setControlValue(controlKey, state)`.
5. **`HandleControlsCache()`** delivers the desired relay state to the physical device (ESP-NOW / RS485),
   with retries and an error counter.
6. The **web server**, on `/api/apps/status`, serialises the app state: `handleAppByType()` → the matching
   `handle*()` builds JSON from the cache.
7. **Cloud sync** packs the same state in `writeCloudPayload()` and POSTs it to Google.

## 5. Notifications

`controller_s3/notification.cpp`:
- Every app has an `alert` with a unique `id` (see `apps.json`).
- `updateNotification(id, condition)` is a conditional trigger; the state machine keeps the flags
  `NF_ALERT | NF_TEXT_SENT | NF_AUDIO_SENT` so nothing is sent twice.
- Text → Telegram queue (`TG_QUEUE_SIZE = 5`, interval `TG_SEND_INTERVAL = 3000` ms).
- Sound → audio queue (`AUDIO_QUEUE_SIZE = 3`), WAV playback from flash.
- The `alert.night` flag — notify only at night (the limits are in `settings.json`).

## 6. Logging

`controller_s3/debug_log.cpp` — a tag-based system (`enum LogTag`, a bit mask, about 20 tags: `LOG_CORE`,
`LOG_ESPNOW`, `LOG_CHARGER`, `LOG_GOOGLE`, …).
- Output goes to `Serial` and to a file in flash at the same time (`loggerCfg.serialEnabled` /
  `sdEnabled`).
- The mask is stored in `/debug_settings.json` and managed through `/api/log/*` and `logs.html`.
- History (room temperatures, app state) → `/rooms.csv`, `/log.csv`, retention
  `LOG_RETENTION_DAYS = 5`.

## 7. Limits and invariants

| Parameter | Value | Source |
|---|---|---|
| Max parameters in the cache | 100 | `MAX_VALUES` (`data.h`) |
| KWS meters | no limit, one polled per pass | `kwsRS485.cpp` |
| Heating rooms | 8 | `ROOM_COUNT` (`measurement.h`) |
| Provisioning window | 180 000 ms | `PROVISION_WINDOW` (`provision.h`) |
| Cloud sync interval | 60 000 ms | `CLOUD_SYNC_INTERVAL` (`cloudsync.h`) |
| ESP-NOW node polling period | per node | `pollInterval` in `devices.json` |
| Wi-Fi timeout | 15 000 ms | `WIFI_TIMEOUT` (`controller_s3.ino`) |
| Wi-Fi errors before restart | 5 | `ERRORS_LIMIT` (`controller_s3.ino`) |

Algorithms that must never change (saved `*.json` files depend on them):
`hash32` (djb2), `makeKey`, `makeDataKey`, `appIdHash`.
