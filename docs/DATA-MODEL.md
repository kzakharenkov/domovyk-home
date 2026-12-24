# Data model

> Українською: [uk/DATA-MODEL.md](uk/DATA-MODEL.md)

> **Controller: ESP32-S3, firmware 2.x (`controller_s3/`).** There is no SD card: configs, web pages, sounds
> and logs live in LittleFS in the module's flash (7.9 MB partition). Many names still say "SD" for historical
> reasons (`sd_manager`, `SdLock`, `sdReplaceFile`, `/api/sdfill/*`) — read them as "the file system".
> Version numbers 1.1.x below refer to the earlier ESP32 firmware the 2.x line grew from.

## 0. Principle: files are the storage, RAM is only a working cache

The ESP32-S3 has **little internal RAM** (tens of KB of free contiguous heap, and it fragments). So the data model
is built like this:

| Lives in files (LittleFS) | Lives in RAM (permanently) |
|---|---|
| Device registries, types, ESP-NOW nodes, provisioning candidates | `ValueEntry cache[100]` — sensor values |
| Apps (`apps.json`), catalogue, schedule | `ControlEntry` — desired control state |
| All configs, security settings | Parsed app keys: `std::vector<*State>` + `*Dirty` flags |
| History / diagnostic logs (CSV) | Queues: Telegram (5), audio (3), ESP-NOW Rx (5), candidates |

Rules for the code:

- Large files (`apps.json`, `devices.json`, `scheduler.json`) are **never loaded whole** into a
  `JsonDocument`. Process them element by element with `parseJsonArrayFromFile()`.
- `StaticJsonDocument` — small (≤ 2048 bytes), for **one** element, not for a file; check `.overflowed()`.
- API responses are streamed into a `Print&` (helpers in `server_applications.h`).
- Writes are atomic: `*.tmp` → `sdReplaceFile(tmp, path)`; a read → rewrite → replace cycle runs under
  `SdLock`.

### `parseJsonArrayFromFile(path, key, callback)`

`controller_s3/sd_manager.cpp`. Finds an array in the file by key (`"apps"`, `"devices"`, `"events"`, …) and calls
`callback(const String& objJson)` **for each array object separately** — only one small element is in
memory at a time instead of the whole file and the whole parsed document. This is the main way configs are
read in the project.

> **Trade-off:** the implementation reads the file byte by byte (`file.read()`) and builds the object with
> `String +=`, so frequent calls (every second / on every ESP-NOW packet) load the SPI bus and fragment the
> heap. In hot paths, cache the parsed data in RAM (as the `app*` modules do) instead of re-reading the file
> on every iteration.

## 1. Keys

All sensor values and controls are addressed by 32-bit keys. The keys are **deterministic** and
**hard-coded** in the saved `*.json` files — the algorithms must not change.

### `hash32(str)` — djb2
```c
uint32_t h = 5381;
while (*str) h = ((h << 5) + h) + (uint8_t)(*str);   // h*33 + c
```

### `makeDataKey(interface, addr)` — device key
- For `interface == "ESP"` the address is normalised (`normalizeMac`), then djb2 over the string.
- Example in `devices.json`: `"kws_1"` → `devkey: 3981579151`.

### `makeKey(deviceKey, paramName)` — parameter key
```c
uint32_t h = hash32(paramName);
return deviceKey ^ (h + 0x9e3779b9 + (deviceKey << 6) + (deviceKey >> 2));
```
Example: `kws_1` + `"voltage"` → `1521133756` (see `devices.json → params.voltage`).

### `appIdHash(app["id"])` — app key
djb2 over the app's `id` string (e.g. `"charger_1779971210690"`). Used as the key for storing values
**computed** by the app (e.g. panel power, SOC forecast) back into the cache with `setValue(appHash, value)`.

---

## 2. RAM caches

### `ValueEntry cache[MAX_VALUES = 100]` (`data.h`)
| Field | Type | Description |
|---|---|---|
| `key` | `uint32_t` | parameter key |
| `value` | `float` | last value |
| `valid` | `bool` | at least one valid value has been received |
| `changes` | `bool` | the value changed since the last read |
| `online` | `bool` | the source is alive right now |
| `failCount` | `uint8_t` | consecutive failed polls |
| `lastSuccessTs` | `uint32_t` | `millis()` of the last success |

API: `getOrCreateEntry`, `getEntry`, `setValue`, `getValue`, `markFail`, `processValueTimeout`,
`clearAllCache`, `hasChanges`/`clearChanges`.

Slots (`memory_status.cpp`): every parameter in a device's `params` in `devices.json` and every
`solar_state` app (it writes under `appHash`) takes one entry. Reserved = their sum, but not less than the
entries actually used. `/api/provision/add` refuses to add a device if there are fewer free slots than
parameters in its type (507). An overflow in `getOrCreateEntry` is written to the `CORE` log once every
10 minutes (earlier the parameter silently disappeared).

### `ControlEntry` — control cache
| Field | Description |
|---|---|
| `key` | control key (from `devices.json → controls.*`) |
| `value` | desired state (`0`/`1`, …) |
| `failCount` | failed delivery attempts |
| `lastSuccessTs` | time of confirmation |

API: `setControlValue`, `getControlValue`, `getControlEntry`, `incrementControlFail`, `clearControlEntry`,
`acknowledgeControl`, `HandleControlsCache`. Persistence — `/controls.json` (`saveControl`, `loadControl`,
`parseControl`, `deleteControl`).

### `ParamType` (`data.h`)
| Value | Parameter type |
|---|---|
| 1 | temperature |
| 2 | voltage |
| 3 | current |
| 4 | power |
| 5 | switch (0/1) |
| 6 | percent |

---

## 3. Files

> The file system root corresponds to `sd-template/` in the repository (clean configs for a new controller).

Card layout (since firmware 1.1.30):

| Folder | Contents |
|---|---|
| `/` | `*.json` configs only |
| `/web/` | `*.html` pages and `common.css` — the site root |
| `/audio/` | `*.wav` sounds |
| `/logs/` | all `*.csv` |

On every start `organizeSdFiles()` (`sd_manager.cpp`) creates these folders and moves files from the root
into them by extension (`.wav` → `/audio`, `.html`/`.css` → `/web`, `.csv` → `/logs`). If a file exists
both in the root and in the folder, the root one wins. So the firmware migrates a card with the old flat
layout by itself, and a page uploaded to the root is picked up after a reboot.

### 3.1. Web interface (`/web/`)
`index.html`, `application.html`, `chart.html`, `scheduler.html`, `settings.html`, `provisioning.html`,
`logs.html`, `diagnostics.html`, `json-editor.html`, `charge_schedule.html`, `ftp.html`, `update.html`,
`common.css`, `iconpicker.js`; icons without internet — `fa.css`, `fa-solid.woff2`, `fa-search.js`, `fa-LICENSE.txt` (Font Awesome Free 6.5.0 solid, generated by `tools/icons/build_fa.py`, since 1.1.108). The source is `WebPages/` (a flat folder). URLs in the browser do not contain `/web/`:
`http://domovyk.local/index.html`.

### 3.2. Audio notifications (`/audio/*.wav`)
`BOOT.wav`, `MAINS_RECOVER.wav`, `NOTIFY_NO_MAINS.wav`, `NOTIFY_UZO.wav`, `NOTIFY_BAT_LOW.wav`,
`NOTIFY_BOILER_TEMP_HIGH.wav`, `NOTIFY_BOILER_PRESSURE_LOW.wav`, `NOTIFY_PUMP_OVERRUN.wav`, `NOTIFY_CAT.wav`,
`carhome.wav`, `car_complete.wav`, `charge_complete.wav`, `AIRING_DONE.wav` (end of airing, Klavdia's voice —
`voicenode/tools/tts_wav.py`). Format — WAV mono 16-bit 16 kHz. On the app card (`application.html`) the
file is chosen from the `/audio/*.wav` list (`GET /api/audio/list`), ▶ plays it on the controller. Paths are
set in `apps.json → alert.alertAudio / normalAudio` as `/audio/NOTIFY_UZO.wav`. The firmware
(`audioEnqueue`) takes only the file name from this value and always looks for it in `/audio/`, so old
entries like `/NOTIFY_UZO.wav` work too.

### 3.3. Device registry

#### `device_types.json` — type templates
```jsonc
{
  "id": 2, "type": "KWS Meter", "interface": "RS485", "pollInterval": 60000,
  "params":   [ { "name": "voltage", "paramType": 2 }, { "name": "power", "paramType": 4 } ],
  "controls": [ { "name": "pswitch" } ]
}
```
Interfaces: `DS`, `RS485`, `ESP`, `REST`, `GPIO`, `BLE`.
System types (`"system": true`): `100 Rest server`, `101 Mains monitor`.
Others: `102 BMS_monitor` (`SOC`, `temp` — battery temperature), `103 BLETag`, `104 LYWSD` (Xiaomi
temperature/humidity), `105 REST device` (an external REST device added through provisioning; the type has
no parameters — they are chosen on `rest.html`).

#### `devices.json` — provisioned devices
```jsonc
{
  "id": "kws_1", "interface": "RS485", "devicetype": 2, "addr": "1",
  "devkey": 3981579151, "pollInterval": 60000,
  "params":   { "voltage": 1521133756, "temp": 1207786104, "power": 3547042593 },
  "controls": { "pswitch": 425940332 },
  "application": 0
}
```
ESP nodes also have `nodeid`, `viaId` (repeater, 0 — direct) and `lmk` (hex encryption key — **a
secret**).

Link quality (RSSI, when last heard, missed polls) is not written to files — RAM only (`linkstat`, up to 40
devices, ~32 bytes each), `/api/link/stats`.
BLE presence tags (`devicetype` 103) have an optional `absentMin`: how many minutes the tag may be silent
before the presence counter `status` (3 → 0) starts to drop; missing or 0 — it drops at once (one step per
`pollInterval`, 15 s by default). It is set on the device card in `provisioning.html`.
Battery sensors (1.1.98) have an optional `battThr` (replacement threshold, V) and `battChem` (battery type for the page:
`alk3` 3.80 V, `li3` 4.00 V, `nimh3` 3.45 V, `custom`). The node sends its voltage as `val1`; below the threshold
`battmon.cpp` sends a Telegram message once a day (again after a replacement) and counts the device in `/api/info → battLow`.
Key holder (type 5, S3 2.1.0): `params` — `key1…key8` (1 — the key is on its hook, 0 — not), `val1` (battery) and
`val2` (bits of occupied slots, +256 — a new hook did not fit); optional `keyFree` — bits of the slots the node must
forget on its next wake-up (set by «×» on the device card, removed when the slot is free).
User names of parameters (S3 2.1.0) are kept outside `devices.json` — in `/labels.json`
`{"labels":[{"k": <parameter key>, "n": "name"}]}` (up to 32, all in RAM, `labels.cpp`): a key holder record with
names would not fit the 1 KB documents modules read `devices.json` with. The name is added to the label in
`/api/values/list`: «Key holder(188) / Ключ 1 · Car». The key does not change, so names survive re-adding a device;
deleting a device removes its names.
REST devices (`interface` `REST`) have an optional `token` (up to 32 characters): packets to `/api/data`
without it are rejected (401). Without a token any packet is accepted (insecure). Their `params` come not
from the type but from the choice on `rest.html` (key — `makeKey(devkey, name)`).
A device entry must fit into `StaticJsonDocument<1024>` — that is how `HandleControlsCache`,
`/api/values/list`, etc. read it; `/api/rest/map` checks this.

#### `gpio_map.json` — free board pins (S3 2.3.0+)
```jsonc
{ "pins": [
  { "p": 6,  "m": 1, "pull": 0, "inv": true, "deb": 50 },        // input, pull-up, closed to GND = 1
  { "p": 7,  "m": 3, "k": 2.0, "b": 0, "u": "бар" },             // analog: value = k · volts + b
  { "p": 12, "m": 2, "bootOff": false }                          // output, state restored after boot
] }
```
Only enabled pins (J5: 12, 13; J6: 6, 7, 15, 16, 5, 14; analog — only 5, 6, 7). Each becomes a parameter
(`m` 1, 3) or a control (`m` 2) named `gpio<N>` of the system device `GPIO_101` ("Controller board", formerly
"Mains monitor"); the key is `makeKey(makeDataKey("GPIO","1"), "gpio<N>")`, so changing the pull or inversion
keeps apps bound. Read once into RAM (`boardio.cpp`); the page `gpio.html` writes it through `POST /api/gpio`.

#### `rest_map.json` — chosen parameters of REST devices
```jsonc
{ "map": [
  { "dev": "REST_100", "name": "HeatingT",   "path": "boiler.temp", "label": "Boiler temperature", "type": 1 },
  { "dev": "REST_100", "name": "t_workshop", "path": "temps[6]",    "label": "Workshop", "type": 1, "err": 400 }
] }
```
`path` — the path in the packet JSON (`a.b`, `a[2]`, `a.b[0].c`, up to 39 characters); `name` — the
parameter name (Latin letters, digits, `_`, up to 23); the key is derived from it, so **renaming breaks the
apps bound to it**; `type` — `ParamType` (for `/api/values/list`); `err` — the "sensor did not answer"
value: it is not stored, and the parameter goes offline by timeout (`pollInterval × 3`). Entries of a
deleted device are ignored. If the file does not exist but REST_100 does, it is created on start with the
nine parameters that used to be parsed in code (same names and keys). Cached in RAM (`restParams`, up to
24), re-read after changes.

#### `rest_sample_<addr>.json` — packet sample
The device's first packet (and the next one after "Refresh sample") as is, for choosing parameters on
`rest.html`. Other packets do not touch the card.

#### `espnow_nodes.json` — obsolete, not used
The former ESP-NOW node table. The firmware neither reads nor writes it (the last reader, `/api/nodes`, was
removed in 1.1.52). Everything about nodes is in `devices.json` (`nodeid`, `viaId`, `lmk`, `pollInterval`).
The file can be deleted from the card; it holds old LMK keys — **a secret**.

#### `provision.json` — candidates to add
A temporary list of discovered but not yet confirmed devices (mostly BLE tags).

### 3.4. Apps

#### `devices.json` → `fw` (ESP nodes)
Written by the controller on `MSG_INFO` (a poll / after OTA):
`"fw": { "variant": "catsensor", "ver": "1.0.0", "flash": 1024, "free": 700, "ts": 1781234567, "ota": "ok" }`.
`ota` — the result of the last update: `ok`, `err:1` (Wi-Fi), `err:2` (HTTP), `err:3` (MD5/space),
`err:timeout`. Node firmware images live in `/fw/node_<id>.bin`.

#### `apps_catalog.json` — catalogue of app types
For each `typeId` describes: `icon`, `unit`, `view` (`alert`/`card`/`icon`/`value`/`weather`), `inputs[]`
(required parameters), `controls[]` (required controls; `"optional": true` adds "— None —" to the drop-down,
and `apps.json` then gets key `0`, like the thermostat valve), `preset[]` (adjustable thresholds with
default values), the `alert` template.

#### `apps.json` — configured automations
```jsonc
{
  "id": "charger_1779971210690", "typeId": "charger", "enabled": true,
  "inputs":   { "voltage": 1521134079, "power": 3547032674, "temp": 3967848781 },
  "controls": { "pswitch": 425940399 },
  "preset":   { "battery": 18.5 },
  "alert": {
    "id": "1779969167",
    "alertText": "⛽ Charging started", "normalText": "⛽ Charging finished",
    "alertAudio": "", "normalAudio": "/audio/charge_complete.wav", "night": false
  },
  "name": "Charger 1.3 kW"
}
```
`inputs`/`controls` hold **ready cache keys** (computed during provisioning). `alert.id` — a unique id for
the notification state machine. An empty `alertText` / `normalText` is not sent to Telegram (only the sound,
if set); `{name}` in the text is the app name.
"Where to play" (since 1.1.109): `here` — this controller (absent = yes), `remote[]` — mDNS names of other
controllers (they get only the file name on their `/api/audio/play` and play their own copy at their own volume),
`klavdia` — Klavdia speaks `alertText` / `normalText` (`say` in `/api/apps/status`).
The thermostat (`thermostat`) has an `alert` for airing: "alarm" — airing is in progress (no text or sound
by default), back to normal — the 15 minutes ran out by themselves (by default "🪟 Airing finished: {name}…"
and `/audio/AIRING_DONE.wav`, `night: true`); cancelled by hand — no notification.

`value_control` (conditions since 1.1.110): `conds` — up to 4 conditions `{"key", "op", "v", "n", "src"?}`:
the input key, the comparison (`<`, `<=`, `>`, `>=`, `=`, `!=`; `=`/`!=` with a 0.01 tolerance), the threshold,
the input name for the card and `"src": "ctrl"` when the input is an output state (0/1 from the controls cache);
ESP32-S3 (2.0.1+): `"h"` — hysteresis for `<`, `<=`, `>`, `>=`: a condition that is true holds until the value
moves `h` past the threshold (`< -0.5`, `h 1.5` — normal from `+1`);
ESP32-S3 (2.1.0+): time of day `{"src": "time", "from": "22:00", "to": "07:00"}` — true from `from` to `to`
by the controller clock (`from` > `to` — across midnight); no input and no data while the clock is not set;
only together with at least one value condition;
`mode` — `"all"` (AND) or `"any"` (OR). `inputs.any` keeps the first measured input (log, chart, voice node).
`preset.dOn` / `preset.dOff` — how many seconds the result must hold before alarm / normal (0 — at once, 5 s step);
`preset.noData: 1` — a separate Telegram message when an input has had no data for 5 min. While an input has no
data, the state, the alarm and the output stay as they were. The old format (`preset.hlimit/llimit`, no `conds`)
is still read as `any` of `> hlimit`, `< llimit`; the page writes the new format on save. An optional output
`controls.output` (since 1.1.68; 0 or missing — no output) mirrors the alarm: alarm — 1, normal
— 0, with `preset.invert: 1` — the opposite. A command is sent only when "alarm ↔ normal" changes, so a manual
command (the "Device control" app) holds until the next change; after a start the relay is left alone until
the first evaluation (normal — at once; an alarm that was active before the restart — at once, a new one — after `dOn`).
Example — a flood sensor (VER3 "door", 1 = water) with the condition `> 0.5` and the output on the drain pump relay. Catalogue settings with `"type": "bool"` are shown in the form as a checkbox (1/0).

`event_detector`: one input (`inputs.any`), `preset.holdTime` — event duration in seconds (60 by default).
An event is the very arrival of a packet, so the sensor node in `devices.json` must have
`"pollInterval": 0` — otherwise the controller will keep polling a node that is switched off.

`thermostat`: manual limits in `preset` (`dhlimit/dllimit` — day, `nhlimit/nllimit` — night). The optional
`weather` block turns on weather compensation (since 1.1.42) — then the limits are computed from the outdoor
temperature, and `preset` stays as the fallback:
```jsonc
"weather": { "on": true, "out": 1769495655,   // key of the outdoor temperature sensor
             "base": 20.0, "nbase": 18.5,       // day / night setpoint at +10 °C outdoors and warmer
             "k": 0.045,                        // setpoint = base (nbase) + k·(10 − Tout), not above max
             "max": 22.5, "hyst": 0.3 }
```
Old entries with `night` (night setback) are read as `nbase = base − night`.

ESP32-S3 (2.0.1+): the setpoint works without compensation too — limits = `base` / `nbase` ∓ `hyst`, compensation
(`on`) only adds the frost bonus (not when the setpoint is ≤ 5 °C — "no heating"; without outdoor data for an hour —
no bonus). The settings page no longer shows the four limits but writes them as a mirror (`base ∓ hyst`) for the
ESP32 on 1.1.x. An app not yet saved by the new page: with `on: false` the setpoint is the middle of the limits,
`hyst` — half the day width, night upper limit ≥ 50 (old "no heating", e.g. 0–80) — 5 °C.

### 3.5. Configuration

| File | Contents |
|---|---|
| `settings.json` | Array `settings[]`: `1` night start, `2` day start, `3` latitude, `4` longitude, `5` mDNS name, `6` language, `7` time zone, `8` notification volume % (80), `9` night volume % (30; both since 1.1.109, added to an old file by themselves; the scale is quadratic, 80 % = the old fixed gain 0.8) |
| `security_settings.json` | **Secret.** Wi-Fi SSID/password, OTA/UI PIN, Telegram chatId + token, Google token and controller key (`SecuritySettings`; an old `weather.token` is ignored since 1.1.94) |
| `scheduler.json` | `events[]`: `startTime`/`endTime`, `controlKey`, `startAction`/`endAction`, `repeat` (`daily`/`custom`), `days[]`, `timeMode` (`duration`/`end`), `durationMinutes`. S3 from 2.0.1: `kind: "thermo"` — thermostat setpoint for the interval (`app` — thermostat id, `appLabel`, `temp` 5–30 °C; no `controlKey`): checked every minute as a state (survives a reboot, crosses midnight), the later-started event wins; the frost boost is added, `max` does not cut it; afterwards — day / night again. A switch with `durationMinutes` past midnight ends on the next day |
| `solar.json` | `solar_arrays[]`: `design_power`, `max_ref_current` for each group of panels |
| `hsettings.json` | Legacy: heating rooms (`rooms[]` with `nodeId`, `day/night min/max`), boiler schedule. The current logic works through `apps.json` |
| `debug_settings.json` | Log tag mask + `serialEnabled`/`sdEnabled` |
| `controllers.json` | `controllers[]`: `name`, `ip`, `host` (mDNS name). The controller's own entry is found by its local IP. Since 1.1.88 the controller looks for others every 10 minutes (service `_domovyk._tcp`) and adds new ones by itself (`name` = `host`) or updates their IP |
| `icons.json` | `icons[]`: `c` — Font Awesome solid class without `fa-`, `n` — name in the set (a default name in Ukrainian is translated by `i18n/en.json`; a user name is shown as typed). The "Mine" tab of the icon picker (`iconpicker.js`, `/api/icons`, since 1.1.108); no file → the default set of 53 icons from `iconpicker.js` |
| `webhooks.json` | ESP32-S3 (2.0.1+): `hooks[]` — `app` (app id), `url`, `method` (`POST`/`GET`), `type` (`json`/`form`/`text`), `body` (template ≤ 512 B), `header` (one `Name: value`). Placeholders in `url` and `body`: `{text}` `{name}` `{state}` (`alert`/`normal`, for `device_control` `on`/`off`) `{ts}` `{night}` `{v1}`…`{v4}` (condition values), escaped by the content type. Sent on alarm/normal (also at night) and on a `device_control` output change; success — HTTP 2xx/3xx, otherwise retried for up to 10 min (`webhook.cpp`) |
| `notifications.json` | ESP32-S3 (2.2.0+): `notifs[]` — `slot` (0…31, the bit in the alert state masks), `name`, `src[]` (≤ 8: app ids, `sys:start`, `sys:batt`, `sys:nodata`), `ch[]` (≤ 8 channel ids), `at` / `nt` / `vt` (alert / normal / voice text, ≤ 200 characters, placeholders as in a webhook), `aw` / `nw` (WAV paths), `normal`, `night`, `morning`, `rep` (min, 0 — no repeat). Edited on `notify.html` (`notify.cpp`) |
| `channels.json` | ESP32-S3 (2.2.0+): `channels[]` — `id` (`c1`…), `type` (`tg`/`viber`/`sound`/`voice`/`hook`), `name`; `chat` (Telegram), `from` + `vname` + `hook` (Viber), `host` (sound: another controller's mDNS name, empty — this one; voice: Klavdia's address), `vol`, `url` / `method` / `ctype` / `body` / `header` (webhook). No tokens |
| `channel_keys.json` | ESP32-S3 (2.2.0+): `{"c1": "<token>", …}` — Telegram bot and Viber channel tokens. **A secret**, like `security_settings.json` |
| `controls.json` | Persistent snapshot of `ControlEntry` (desired relay state) |
| `google_commands.json` | Temporary buffer of commands from the cloud (deleted after processing) |
| `google_ack.json` | Temporary buffer of acknowledgements to send to the cloud |

### 3.6. Logs (`/logs/*.csv`)

| File | Contents | Retention |
|---|---|---|
| `log.csv` | App state for the current day (`APPLICATIONS_LOG`) | until midnight |
| `DDMMYYa.csv` | Archive of `log.csv` for a day (rotated at midnight) | 5 days (`LOG_RETENTION_DAYS`) |
| `debug.csv` | Diagnostic log (by enabled tags) | until rotation by size |
| `debug_YYMMDD_HHMMSS.csv` | Archives of `debug.csv` | not cleaned automatically |

---

## 4. How it fits together

```mermaid
graph LR
    DT[device_types.json<br/>templates] -->|provisioning| DEV[devices.json<br/>devices + keys]
    PROV[provision.json<br/>candidates] -->|confirmation| DEV
    DEV -->|params/controls keys| APPS[apps.json<br/>automations]
    CAT[apps_catalog.json<br/>type catalogue] -->|template| APPS
    APPS -->|inputs → getValue| CACHE[(cache RAM<br/>ValueEntry 100)]
    APPS -->|controls → setControlValue| CCACHE[(ControlEntry)]
    CCACHE -->|persist| CTRLJSON[controls.json]
    CACHE -->|/api/apps/status| UI[Web UI]
    CACHE -->|writeCloudPayload| CLOUD[Google Apps Script]
```
