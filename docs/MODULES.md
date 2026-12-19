# Module reference (`controller_s3/`)

> Українською: [uk/MODULES.md](uk/MODULES.md)

> **Controller: ESP32-S3, firmware 2.x (`controller_s3/`).** There is no SD card: configs, web pages, sounds
> and logs live in LittleFS in the module's flash (7.9 MB partition). Many names still say "SD" for historical
> reasons (`sd_manager`, `SdLock`, `sdReplaceFile`, `/api/sdfill/*`) — read them as "the file system".
> Version numbers 1.1.x below refer to the earlier ESP32 firmware the 2.x line grew from.

The `controller_s3.ino` sketch includes four grouping headers: `core.h`, `drivers.h`, `web.h`, `app.h`. All modules
are listed below by group.

---

## Core (`core.h`)

| Module | Purpose | Key functions |
|---|---|---|
| `sd_manager` | LittleFS mount (the historical name), helpers that read JSON arrays element by element, atomic writes | `initSD`, `parseJsonArrayFromFile`, `saveControllers` |
| `data` | Value cache (`ValueEntry cache[100]`) and control cache (`ControlEntry`), key/hash system, loading `settings.json` | `setValue`/`getValue`, `setControlValue`/`getControlValue`, `makeKey`, `makeDataKey`, `hash32`, `appIdHash`, `HandleControlsCache`, `loadSettings` |
| `time_manager` | NTP sync, day/night mode, boiler and watering schedules, pump run-time control | `SyncInternetTime`, `isNightHours`, `isTimeValid`, `handleBoilerSchedule`, `checkPumpTime` |
| `rtc` | External RTC over I²C (`RTClib`), time without the internet | `rtcInit`, `rtcLoadToSystem`, `rtcSaveFromSystem`, `rtcPeriodicSync` |
| `wifi_manager` | Network scan and selection, FTP; network liveness check (1.1.100): ping of the router every 30 s from the loop (raw socket, no task); 6 failures in a row while Wi-Fi reports connected → Wi-Fi reconnect, 6 more → restart; does nothing until the router has answered at least once | `Get_networks`, `setupftp`, `netCheckTick` |
| `notification` | Notification state machine by alert id, Telegram queue, trigger limits | `updateNotification`, `processNotifications`, `tgEnqueue`, `telegramProcess`, `loadTelegramConfig` |
| `audio_notify` | Queue and playback of WAV notifications from flash (I²S, MAX98357A) | `audioEnqueue`, `audioNotifyLoop`, `isAudioRunning` |
| `log` | History CSV logs (rooms, apps), 5-day retention | `loggerTick`, `logRoomsToSD`, `cleanupOldLogs`, `restoreLogState` |
| `debug_log` | Tag-based diagnostic logging (Serial + file), mask in `debug_settings.json`. Lines collect in a 2 KB RTC buffer (survives a crash and `ESP.restart()`) and are written to flash in batches from the loop: every 30 s, when the buffer is ¾ full, and when 230 V disappears. Loop watchdog (1.1.99): the Task WDT watches only idle CPU0, so a `loop()` silent for 120 s is restarted by a separate top-priority task (not `esp_timer`: its task shares Wi-Fi timers and stalls with them); the last completed `HEAP_STEP` step goes to the log after boot; 5 min without a full pass of the normal mode (the loop spins but breaks early — audio, `wifiClientBusy`) — also a restart with the reason; the watchdog task itself is under the hardware Task WDT | `debugLog`, `initDebugLogBuffer`, `debugLogTick`, `debugLogFlush`, `loadDebugSettings`, `saveDebugSettings`, `isLogEnabled`, `heapOkForHeavyTask`, `heapReportTick`, `rtcCrc32`, `loopWatchStart`/`Beat`/`Step` |
| `heap_guard` | Protection against heap fragmentation: largest block < 32 KB for 20 minutes in a row → restart at a safe moment; the first one in 6 hours is silent (no Telegram), a repeated one reports a likely leak. The mark is kept in RTC memory. Emergency tier (1.1.99): largest block < 2 KB for 2 min — restart at once (4 KB since 1.1.100: at ~2.3 KB the network was already dead). | `heapGuardInit`, `heapGuardTick`, `heapGuardSilentBoot`, `heapGuardRepeatCount`, `heapGuardRestarts24h`, `heapGuardMedian` |
| `memory_status` | Memory status for the "add" pages: value cache slots (used / reserved from `devices.json` + `solar_state`), a traffic light from the heap median and restarts, `GET /api/system/memory`. On the pages — `memstatus.js` | `cacheSlotsUsed`, `cacheSlotsReserved`, `memoryStatusInvalidate`, `memoryLevel`, `setupMemoryApi` |
| `linkstat` | Link quality of wireless devices, in RAM only (up to 40, nothing in files): RSSI of the last 8 ESP-NOW packets / BLE tag adverts / BMS connections, when last heard, missed ESP-NOW polls (last 16) | `linkRssi`, `linkPollSent`, `linkAnswered`, `linkAlive`, `writeLinkStatsJson` |
| `web_static` | Files over HTTP one at a time (1.1.99): site static from `/web` and JSON files of the API wait in a queue without opening the file; ETag + 304; 503 after 30 s or with more than 12 waiting; low-memory guard (503 for any request when heap is nearly exhausted) |
| `battmon` | Battery sensors (1.1.98): devices with `battThr` in `devices.json`, voltage from `val1`; below the threshold — a Telegram message once a day and the `battLow` count for the main page | `battMonTick`, `battMonInvalidate`, `battMonLowCount` |
| `cloudsync` | Exchange with Google Apps Script every 60 s (included directly from `controller_s3.ino`): state snapshot, commands and ACK, the redirect chain through `ESP_SSLClient`, the `wifiClientBusy` flag; the Open-Meteo forecast over HTTP from the controller's own IP on a cloud command | `processCloudSync`, `writeCloudPayload`, `processGoogleCommands`, `sendGoogleCommandAck`, `processForecastFetch` |
| `extdata` | External REST devices: `/api/data`, choosing packet fields (`rest_map.json`), token, sample | `setupRestApi`, `processRestData`, `restConfigInvalidate`, `restParamInfo` |

---

## Drivers (`drivers.h`)

| Module | Purpose | Key functions |
|---|---|---|
| `espnow_manager` | ESP-NOW network: encrypted `EspNowPacketV3` packets, polling, relays, Rx/Tx queue, node management | `espnowInit`, `sendPoll`, `sendRelay`, `handlePolling`, `processEspNowPackets`, `sendPacketV3`, `upsertNode(Str)` |
| `EspNowCrypto` | Encrypting/decrypting the ESP-NOW payload (stream cipher, LMK key + nonce), AES-128-CTR for OTA, CRC16 | `encryptPayload`, `decryptPayload`, `aesCtrCrypt`, `generateNonce`, `crc16` |
| `node_ota` | OTA of ESP-NOW nodes: OTA/INFO slots in RAM, receiving the .bin (marker, MD5), one-time token, `fw` in devices.json, `/api/node/*` API | `setupNodeOtaApi`, `nodeOtaLoop`, `nodeOtaOnRx`, `nodeOtaOnInfo` |
| `improv` | Improv Wi-Fi over the "UART" USB port: the "Flash" page (ESP Web Tools) passes the network and password right after flashing; a copy of Wi-Fi in NVS | `improvLoop`, `wifiCredsFromNvs`, `wifiConfigured` |
| `sdfill` | Filling and repairing the files from a signed release: `manifest.json` + `manifest.sig` (ECDSA P-256), SHA-256 of every file, paths from a list built into the firmware; user configs are only created from a template, never overwritten. An empty file system → fill mode without BLE/cloud/apps | `sdFillInit`, `sdFillTick`, `sdFillStart`, `sdFillSetupMode`, `sdFillStatusJson` |
| `provision` | Candidate queues (ESP/DS/RS485/BLE), the provisioning window, building device entries from type templates | `enqueue*Candidate`, `processCandidateQueue`, `startProvisioning`, `ensureSystemDevices`, `buildDeviceFromType` |
| `bmsble` | Reading the inverter BMS over BLE (`NimBLE`), `BMS_*` state machine, frame parsing, CRC; parameters `SOC` (byte 173) and `temp` — battery temperature, the maximum of sensors T1/T2 (bytes 162/164, int16 LE × 0.1 °C); on start it adds `temp` to BMS devices provisioned before 1.1.51 | `initBmsBle`, `processAllBms`, `getLastBmsSoc`, `GetBMSstate` |
| `BLEtags` | Detecting BLE presence tags (present/away) | `readBlePresence`, `processBlePresence` |
| `ds` | DS18B20 over OneWire (GPIO 4), non-blocking conversion, bus scan | `processDsBus`, `scanDsSensors`, `dsReadSingle` |
| `kwsRS485` | KWS energy meters over RS485/Modbus (`ModbusMaster`), any number (the ceiling is the cache slots), one polled per call, paused while a sound plays; relay switching | `initKwsBus`, `readKws`, `queueKwsSwitch`, `switchKws`, `scanKwsCandidates` |
| `io` | Status/error LEDs, mains detector, `delayElapsed`/`blinkLed` | `setupStatusLed`, `blinkLed`, `setupmainsdetector` |
| `extcontrol` | Sending commands to an external control service (HTTP), queue | `sendRemoteCommand`, `QRemoteCommand`, `processRemoteCommands` |
| `mainsmonitor` | 230 V / RCD detector logic with debounce, reading GPIO | `processMainsLogic`, `readGPIO` |
| `measurement` | Room/status/control structures, temperature filtering (median + EMA), run-hour counter | `filterTemperature`, `updateSensorValue`, `handlemains`, `median` |

---

## Web (`web.h`)

| Module | Purpose | Key functions |
|---|---|---|
| `web_server` | `ESPAsyncWebServer`: registers all `/api/*`, static files, mDNS, OTA, PIN authentication, path guard filters, history, settings | `setupWebServer`, `startMDNS`, `setupOTAAsync`, `checkUiAuth`, `staticGuard`, `handleGetSettings`/`handleSaveSettings`, `isInternetAvailable` |
| `server_applications` | Apps API: catalogue, list, status, cache dump, history; the `handleAppByType` dispatcher + the `handlers[]` table; streaming JSON helpers | `setupApplicationApi`, `handleAppByType`, `handleAppStatus`, `writeStatusJson`/`writeValuesJson`/`writeControlsJson` |
| `server_device_provision` | Devices and provisioning API: node list, scan, status, adding/removing devices and candidates | `SetupDeviceAPI`, `setupProvisionListApi`, `SetupProvisionAddAPI`, `SetupDeviceSaveAPI`, `SetupDeviceDeleteAPI` |
| `schedularAPI` | Scheduler API + running scheduled events | `setupScheduarAPI`, `handleScheduler`, `saveSchedulerJson`, `writeSchedulerJson` |
| `voice_ota` | OTA of the Klavdia voice node: the image is put on the controller (`update.html`), the node fetches it itself; on the ESP32-S3 the 2.3 MB image does not fit in flash — update Klavdia from her own page | `setupVoiceOtaApi` |
| `securityApi` | Security settings API (Wi-Fi, PIN, tokens) — `security_settings.json` | `securityApiSetup`, `loadSecuritySettings`, `saveSecuritySettings` |

> Some endpoints are also registered directly in `web_server.cpp` (diagnostics, logs, file system, history,
> controllers) — the full list is in [HTTP-API.md](HTTP-API.md).

---

## Apps (`app.h`)

Every app has its own `struct *State`, a `std::vector<*State>` in memory, a `*Dirty` flag for reloading
from `apps.json`, `process*Logic()` in the loop and `handle*()` that serialises its state for the API.

| Module | `typeId` | Logic |
|---|---|---|
| `appvaluecontrol` | `value_control` | Alarm by conditions (since 1.1.110): up to 4 "input — comparison — threshold", all (AND) or any (OR), alarm/normal delays, a "no data" message; the old `hlimit`/`llimit` format is read as "any". Used for doors, boiler pressure, inverter battery, tags, etc. An optional output `controls.output` (since 1.1.68) mirrors the alarm (`preset.invert` — the opposite), a command is sent only when the state changes. For `view: "card"` it returns `meta` (a row per input with a link to the chart, output state; old format — value and limits) — the card shows only that |
| `apptimecontrol` | `time_control_value` | Notifies when a device (e.g. a pump) runs longer than `time` minutes without a break |
| `appcarCharger` | `charger` | Controls the EV charging relay; estimates SOC from power/temperature, ETA forecast (`forecastRemaSOC`), a delay for the grid to settle, start retries |
| `appthermostat` | `thermostat` | Thermostat with day/night hysteresis (`dhlimit/dllimit/nhlimit/nllimit`); controls the valve and the boiler (NC heads: open = powered; when the boiler is idle all valves are closed; the valve is optional — `controls.valve = 0` ("None" in `application.html`): the room only switches the boiler on, and after a restart its heat request is restored from the saved boiler state); grouping (`group.id`); weather compensation `weather` — limits from the outdoor temperature smoothed over 12 h; airing — a button on the `index.html` card (`POST /api/thermostat/airing`): for 15 min the room does not ask for heat and the valve is closed, the state is in RAM only (`airingUntil`), pressing again cancels it; the end of airing is announced through the `alert` block (Telegram and sound; cancelled by hand — silently, `dropNotification`); "I'm cold" — a button in the same place (`POST /api/thermostat/warm`, by voice — the `warm` action of the voice node): the room asks for heat (valve and boiler) outside its limits until it warms up by +1 °C from the moment of the press (not above 24 °C), 60 min pass, the sensor is silent for 10 min, it is cancelled, airing starts or the thermostat is switched off; after that — hysteresis from the current temperature; RAM only (`warmUntil`, `warmTo`) |
| `appsolar` | `solar_state` | Estimates panel power: `power = design_power * clamp(measured_current / max_ref_current, 0, 1.2)`; total energy |
| `appdevicecontrol` | `device_control` | A simple manual relay switch (watering, boiler) without a sensor |
| `appdetector` | `event_detector` | Event detector: an event is a packet arriving from the sensor (the input parameter's `lastSuccessTs` changed), the value does not matter. The "event" state lasts `holdTime` s after the last packet; `alert` as in `value_control`. The card is always `online` — an event sensor is silent most of the time |

---

## Entry point

| File | Contents |
|---|---|
| `controller_s3.ino` | `setup()` + `loop()` with the state machine (see [ARCHITECTURE.md](ARCHITECTURE.md)) |
| `version.h` | `FW_NAME`, `FW_VERSION`, `FW_BUILD_DATE` |
| `opermodes.h` | `enum OperationMode`, mode timing constants |
| `core_queue.h` | Template ring queue `Queue<T, N>` (ISR-safe) |
| `partitions.csv` | Partition table: 2 × 4 MB app (OTA) + 7.9 MB LittleFS |
