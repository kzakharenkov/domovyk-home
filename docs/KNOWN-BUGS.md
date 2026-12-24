# Known bugs

> Українською, з повною історією кожного дефекту: [uk/KNOWN-BUGS.md](uk/KNOWN-BUGS.md)

> **Controller: ESP32-S3, firmware 2.x (`controller_s3/`).** There is no SD card: configs, web pages, sounds
> and logs live in LittleFS in the module's flash (7.9 MB partition). Many names still say "SD" for historical
> reasons (`sd_manager`, `SdLock`, `sdReplaceFile`, `/api/sdfill/*`) — read them as "the file system".
> Version numbers 1.1.x below refer to the earlier ESP32 firmware the 2.x line grew from.

This file lists the defects found in the controller and node firmware. **Open** issues are described in full;
**fixed** ones are kept as one line each, because their history explains a lot of the code (the full
write-ups, with logs and measurements, are in the Ukrainian version). Every fix changes behaviour on a real
house, so each one is made as a separate change and tested on a device.

Severity: **High** — wrong control of equipment, a restart or lost data; **Medium** — a feature does not work
or works unreliably; **Low** — cosmetic or a rare edge case.

---

## Open

### BUG-1 (High) — the `time_control_value` app did nothing (fixed in 1.1.111 / 2.0.3)

Fixed 2026-12-19 in both `main/` and `controller_s3/`. The reload condition changed too: `apps.json` is read only
after the apps change (`TimeValueStateDirty`), not every 10 s while no app of this type exists; a failed read is
retried. The description below is history.

`controller_s3/apptimecontrol.cpp`, `processTimeValuesLogic()`:

```cpp
    ensureTimeValueStatesLoaded;      // ❌ missing ()
    if (TimeValueStates.empty()) return;
```

Without the parentheses the function name decays to a pointer and the statement has no effect; the function
is never called. `TimeValueStates` stays empty, so the "pump runs longer than N minutes" notifications
(`NOTIFY_PUMP_OVERRUN.wav` + Telegram) are never sent, and `/api/apps/status` always shows these cards as
`OFFLINE`. All other `app*` modules call their `ensure…Loaded()` correctly.

**Fix:** `ensureTimeValueStatesLoaded();`. It was left on purpose: the fix switches on logic that has never
run, so first check the `time_control_value` entries in `apps.json` (`inputs` key, `preset.time`) to avoid
false alarms. **Test:** keep the input above 0.5 longer than `preset.time` minutes → one notification; back to
0 → the condition resets; the card shows `OK`/`WARN`, not `OFFLINE`.

### BUG-2 (Low) — wrong BLE device classification by name

`controller_s3/bmsble.cpp`, `scanBleDevices()`: `name.find(LOG_BMS)` — `LOG_BMS` is a log tag enum (64), so this
looks for the character `'@'`. It was meant to be `name.find("BMS")`. Effect: during provisioning a BLE BMS
whose name has `BMS` but not `JK` (e.g. "DalyBMS") becomes a generic tag (type 103) instead of a BMS
(type 102).

### BUG-6 (High) — charging and `closeModal` code commented out on `index.html`

`WebPages/index.html`, a `/* … */` block around lines 1465–1542 holds the only definitions of `startCharge()`,
`stopCharging()`, `sendChargeCommand()` (and earlier `closeModal()`). It looks commented out by accident; it
should be uncommented and tested in a browser rather than deleted. See also BUG-34.

### BUG-14 (Medium) — the V3 XOR encryption is weak

`encryptPayload()` XORs the payload with a repeating 16-byte LMK and a nonce sent in the clear. With known
plaintext (`signature = 0xBEEF`, zero fields) the key can be recovered from one captured packet. The Wi-Fi
password in the OTA packet already uses AES-128-CTR (`aesCtrCrypt`); the rest of the protocol should move to
it too. This is a protocol change — all nodes have to be reflashed at the same time.

### BUG-15 (High, hardware risk) — node power during the restart after OTA

After `Update.end()` the node calls `ESP.restart()`, and the bootloader (eboot) copies the new image into place
**before `setup()`**. During the reset the self-hold power pin (`POWER_PIN`, GPIO 12 on VER3) is not driven.
If the power switch opens, the update is not applied; if power disappears in the middle of the copy, the node
is bricked and can only be recovered over UART. Test on the bench **with UART at hand** whether power holds
through `ESP.restart()`; if not — fix it in hardware (RC on the switch gate / a pull-up) or do not update such
nodes over OTA. The always-powered thermostat (VER1) is not affected.

### BUG-23 (Low) — `paramType` and the "changed" threshold come from the key's low byte

`getParam(key)` = `key & 0xFF` (`data.cpp`). The parameter key is a `makeKey()` hash, so for DS, BLE, KWS etc.
the "type" is random: `paramType` in `/api/values/list` and the `getThresholdByKey()` threshold (the `changes`
flag) are effectively arbitrary. For REST parameters the type now comes from `rest_map.json`, the threshold
does not yet. A full fix needs the type stored in `devices.json` or in `ValueEntry`.

### BUG-34 (Medium) — the start/stop charging buttons on `index.html` call missing endpoints

`sendChargeCommand()` sends `POST /api/charge/start` `{soc, index}` and `POST /api/charge/stop`, but the
firmware has no such handlers: the buttons get 404 and the user sees "Charging error". The working path, used
by the app window and the voice node: `POST /api/settings/set {"id":…, "SOC":…}` (for `charger` only) +
`POST /api/controls/set {key, value:1}`.

### BUG-35 (High?) — `/controllers.json` corrupted bit by bit on one SD card

On one controller the file differed from its copy by single bits (`7b→3b`, `6f→7f`, `6d→7d`, `81→01`), the
same every time — not a transfer error. Most likely SD card wear or a write during a power cut. Rewrite the
file from the controllers page and check the card. Automatic repair of SD files from the signed release
(`sdfill.cpp`) covers pages and sounds, but not user configs.

### Remaining parts of fixed bugs

- **BUG-18:** the root cause of heap fragmentation is not found; `heap_guard` restarts the controller at a
  safe moment if the largest block stays below 32 KB for 20 minutes.
- **BUG-20:** `/api/provision/scan` with a KWS address makes a Modbus request (up to 2 s) straight in
  `async_tcp`, in parallel with KWS polling in the loop on the same `SerialRS485`.
- **BUG-24:** other streamed responses that can exceed 1460 bytes (app catalogue, `handleAppDisplay`,
  schedule, provisioning) still grow the `AsyncResponseStream` buffer one `print` at a time; move them to
  `sendJsonStream()` when needed.
- **BUG-29:** `restoreLogState()` reads the whole `log.csv` byte by byte at start (~7 s in `setup()`); reading
  the tail would be enough.
- **BUG-30:** polling a slow KWS meter still blocks `loop()` for the Modbus request (up to 2 s).
- **BUG-11:** `debug_*.csv` archives are not cleaned automatically.

---

## Fixed

| Bug | Severity | What happened | Fixed in |
|---|---|---|---|
| BUG-3 | Low | `WeatherToken` was not saved through `POST /api/security/settings` | 1.1.89 |
| BUG-4 | Low | `String` objects passed to `%s` in `debugLog()` (undefined behaviour) | clean-up 2026-09 |
| BUG-5 | — | Dead commented code referencing a non-existent `boilerState` | clean-up 2026-09 |
| BUG-7 | High | The endless BLE presence scan blocked connecting to the BMS — a self-sustaining deadlock | 2026-09 |
| BUG-8 | High | The BMS link starved during blocking TLS to Google, NimBLE clients leaked until a reboot; BMS now has priority over cloud sync, a persistent client and a "nuclear" BLE stack restart after 4 failures | 2026-09 |
| BUG-9 | Medium | ESP-NOW relay boards are active-low; the controller now inverts the value on the wire only (logical `1 = ON` everywhere) | 1.1.x, NC valve heads 1.1.40 |
| BUG-10 | High | An empty `token` passed authorisation until the first PIN login after a restart | 1.1.30 |
| BUG-11 | Medium | Log archives were never deleted (name length check did not match `DDMMYYa.csv`) | 1.1.30 |
| BUG-12 | High | Files and entries disappeared from the SD card: non-atomic replace, empty list written on a failed read, silently dropped elements, two tasks writing one file. Now `sdReplaceFile()` with `.bak`, `SdLock`, `sdCopyRawObject()` | 1.1.31 |
| BUG-13 | Medium | ESP-NOW forwarding through `viaId` sent packets to the wrong MAC, and nodes did not forward answers back | 1.1.32 + node firmware |
| BUG-16 | High | Serving a node image read the SD card from AsyncTCP without `SdLock` and crashed the controller | 1.1.35 |
| BUG-17 | High | An undelivered relay command was dropped forever after 5 tries, while `controls.json` was rewritten every second | 1.1.36 |
| BUG-18 | High | A fragmented heap silently blocked Telegram and, through it, sound. Sound no longer waits for Telegram, memory waits are logged, `heap_guard`, notifications survive restarts in RTC memory, `apps.json` is no longer re-read on every pass | 1.1.37–1.1.39 |
| BUG-19 | High | After a restart the boiler stayed on: room heat requests lived only in RAM. Now restored from saved valve/boiler state; the first pass always sends the boiler state | 1.1.43 |
| BUG-20 | High | Starting provisioning restarted the controller: the page fired parallel requests, each buffering its whole answer in the heap | 1.1.44 |
| BUG-21 | Medium | False "tag lost" after BMS polling; per-tag `absentMin` and `pollInterval` added | 1.1.45 |
| BUG-22 | Medium | `/api/data` read a non-terminated buffer and knew only 9 hard-coded fields; replaced by `extdata.cpp` with user-chosen paths | 1.1.46 |
| BUG-24 | High | The main page was empty: `/api/apps/status` was cut off when the stream buffer could not grow; now `sendJsonStream()` with a size hint and `503 LOW_MEMORY` instead of a truncated answer | 1.1.49–1.1.50 |
| BUG-25 | High | A "mixed" thermostat group switched the boiler off without the UI showing it | 1.1.50 |
| BUG-26 | High | `async_tcp` watchdog restart while saving apps (waiting for `SdLock` up to 3 s); now 500 ms, `503` and retries on the page — partly | 1.1.50 |
| BUG-27 | Low | `/api/fs/delete` always answered `ok`; now 404/500 with a reason | 1.1.53 |
| BUG-28 | Medium | Today's chart "started at the restart" — thinning counted all lines, not the requested key's | 1.1.55 |
| BUG-29 | High | Charts in the afternoon restarted the controller: the whole `log.csv` was parsed in one `async_tcp` call; now a chunked response under a short `SdLock` | 1.1.56 |
| BUG-30 | High | Cards on `index.html` vanished every ~30 s: Modbus polling under the SD lock, and an empty status on a busy lock | 1.1.57–1.1.58 |
| BUG-31 | High | KWS meters stayed "unavailable" after mains came back: back-to-back Modbus requests; now a 100 ms bus gap | 1.1.60 |
| BUG-32 | High | An outdoor node changed its own key and went silent: the provisioning button shared GPIO0 with I²C SDA. New `SOLAR` variant, the new key is kept in RAM until the controller confirms it | node 1.0.8–1.0.11 |
| BUG-33 | High | KWS relay retries held the SD lock 4.4 s every minute; the controller hung during a node OTA. Retries now run after the file walk; `/logs/*` is served in chunks under the lock | 1.1.63 |
| BUG-36 | High | An interrupted controller OTA hung it until a power cycle; now a 2-minute OTA watchdog and `503 LOW_MEMORY` below 30 KB | 1.1.71 |

---

## Historical notes (not bugs)

- `google_commands.json` may contain an Apps Script parse error message — it is a temporary buffer, not a
  config, and is deleted after processing.
- Some debug lines still have an extra `\n` in the format (`debugLog` adds its own). Cosmetic.
