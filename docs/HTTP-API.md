# HTTP API

> Українською: [uk/HTTP-API.md](uk/HTTP-API.md)

> **Controller: ESP32-S3, firmware 2.x (`controller_s3/`).** There is no SD card: configs, web pages, sounds
> and logs live in LittleFS in the module's flash (7.9 MB partition). Many names still say "SD" for historical
> reasons (`sd_manager`, `SdLock`, `sdReplaceFile`, `/api/sdfill/*`) — read them as "the file system".
> Version numbers 1.1.x below refer to the earlier ESP32 firmware the 2.x line grew from.

The web server is `ESPAsyncWebServer` (port 80); it starts in the `SYNC_TIME` state (`setupWebServer()` in
`web_server.cpp`). Access: `http://domovyk.local` or by IP.

## General rules

- **Static files:** everything that is not `/api/*` is served from the `/web/` folder in flash as the
  site root (`web_static.cpp`, since 1.1.99 instead of `serveStatic`: files are read **one at a time** — other requests wait in a queue without opening the file, up to 30 s, then 503; the file is sent in one-segment portions from a shared static buffer (no heap allocation per portion, so fragmentation does not stall it); an owner without progress for 10 s is closed. `ETag` = size + modification time, `Cache-Control: no-cache` — an unchanged file gets 304 without being opened. `/api/devices/list`, `/api/provision/list`, `/api/apps/list`, controls and controllers JSON go through the same queue; at most 12 waiting, the rest get 503 at once. Before all handlers stands a guard: with free heap < 4 KB any request (except `/api/auth/*`, `/api/restart`, `/update`) gets a short 503 `LOW_MEMORY`; streamed JSON responses — `values/list`, controls, status, link stats — at most 2 at once, the rest get 503 `BUSY`); separately `/logs/*` → the
  `/logs/` folder (no cache, for `logs.html`). Both go through the `staticGuard` filter (`isForbiddenFile`,
  `isBadPath`). Configs in the root and sounds are not served as static files — only through
  `/api/fs/download` with a token.
- **`/`** → redirect to `/index.html`. Returns `429` while `wifiClientBusy`.
- **Authentication:** a PIN (`securityCfg.otaPin`), shared by the UI and OTA.
  - `GET /api/auth/state` → `{"pinSet":true|false}`; without a PIN the UI shows only the "create a PIN" page.
  - `POST /api/auth/setpin` `{ "pin": "..." }` — only while no PIN is set (otherwise `409 PIN_ALREADY_SET`).
  - `POST /api/auth/ui` `{ "pin": "..." }` → a UI session.
  - `POST /api/auth/ota` `{ "pin": "..." }` → permission for OTA (`otaAuthorized`). 503 `BUSY` while the controller
    is talking to the cloud (repeat in a few seconds), 503 `LOW_MEMORY` when the largest block is < 30 KB. Since 1.1.101,
    while OTA is permitted every other request (except `/api/auth/*`, `/api/restart`, `/update`) gets 503 `OTA`.
  - `checkUiAuth()` checks protected requests.
- **404:** `text/plain "404"`.
- Request and response bodies are JSON (except file uploads and OTA).

---

## System and diagnostics (`web_server.cpp`)

| Method | Path | Description |
|---|---|---|
| GET | `/api/info` | Firmware version, uptime, heap, Wi-Fi, time; `battLow` — how many sensors have a battery below their threshold (1.1.98, the red battery on the main page); `alerts` — S3 2.2.0+: alerts that last (the bell in the menu; no field — no notifications page) |
| GET | `/api/system/memory` | No token. Memory status for the "add" pages (`memory_status.cpp`): `cacheUsed`/`cacheReserved`/`cacheMax` — value cache slots; `free`, `largest`, `minFree` — heap now and the minimum since start; `medianFree`/`medianLargest` — median over 30 min; `heapRestarts24h`; `staticWaiting`/`staticServed`/`staticBusy` — the static file queue (1.1.99: waiting now, served, gave up with 503), `lowMemRejects` — rejected by the low-memory guard, `otaRejects` — rejected during OTA (1.1.101), `staticStalls` — queue owners closed for no progress; `level` 0/1/2 = 🟢/🟡/🔴 (🔴: median largest < 32 KB or ≥ 2 memory restarts in 24 h; 🟡: median largest or free < 40 KB or 1 restart) |
| POST | `/api/restart` | Restart (only after a PIN login; done from `loop()` so the response gets out first) |
| GET | `/api/settings` | Read `settings.json` |
| POST | `/api/settings` | Write `settings.json` (night/day mode, coordinates) |
| POST | `/api/setup/location` | First-login wizard (PIN): `{tz, lat, lon}` — POSIX time zone and coordinates rounded to 0.01° (~1 km) |
| GET/POST | `/api/security/settings` | Read/write `security_settings.json` (Wi-Fi, PIN, tokens; S3: `security.allow_custom_fw` — OTA of unsigned firmware) — `securityApi.cpp` |
| POST | `/api/tg/send` | A message to the Telegram chat from Klavdia (2.0.4, S3 only; no PIN): body `{"text"}` up to 1000 characters, at most 10 per hour. `200 {"ok":true}` — queued (the main loop sends it); `400 no_text`/`bad_json`, `413 too_long`, `429 rate`, `503 no_telegram`/`busy` (queue full). The sender's IP goes to the log |
| GET/POST | `/api/telegram/findchat` | "Find chat" without the cloud (1.1.97): POST (body `{"token"}` — a token not saved yet; empty — the saved one) starts one `getUpdates` from the main loop; GET → `{"state":"idle|wait|done|error","error"?,"chats":[{"id","name"}]}` (`id` as a string) |

## Logging (`web_server.cpp`)

| Method | Path | Description |
|---|---|---|
| GET | `/api/log/status` | Current tag mask, `serialEnabled`, `sdEnabled` |
| GET | `/api/log/tag?...` | Enable/disable one tag |
| GET | `/api/log/enableAll` | Enable all tags |
| GET | `/api/log/disableAll` | Disable all tags |
| GET | `/api/log/output?...` | Switch output (Serial/file) |
| GET | `/api/log/page?before=N` / `?from=N` `[&size=S]` | A page of `debug.csv` (since 1.1.69): `before` — S bytes before offset N (without N — the tail), `from` — from N to the end; S ≤ 32768, 16384 by default. The bounds are in the `X-Log-Start` / `X-Log-End` / `X-Log-Size` headers; the page itself trims a cut line. One request at a time, otherwise `503 BUSY`. `logs.html` reads the log only this way — the whole file (up to 1 MB) in one request used to hang the controller |
| GET | `/api/log/page?…&file=debug_YYMMDD_HHMMSS.csv` | S3 since 2.1.11: the same from a rotated log archive (other names — `400`, missing — `404`). When a filter on `logs.html` reaches back past the start of `debug.csv`, the page reads the archives in the same pages |
| GET | `/api/log/archives` | S3 since 2.1.11: log archive names, newest first (`["debug_261222_125022.csv"]`) |

## External REST devices (`extdata.cpp`)

| Method | Path | Description |
|---|---|---|
| POST | `/api/data[?addr=N]` | A packet from an external device: any JSON up to 3072 bytes (`REST_BODY_MAX`). `addr` — Latin letters/digits up to 8 characters, `1` if missing (REST_100, the sensor hub). Token — the `X-Token` header or `?token=`. Responses: **200** accepted; **401** the device card has a token and a different one came; **413** too large; **400** bad `addr`; **503** the previous packet is not parsed yet |
| GET | `/api/gpio` | S3 2.3.0+: free board pins J5/J6 — `{"pins":[{p,c,ad,adc,m,pull,inv,bootOff,deb,k,b,u,key,v?,volts?}]}`: `p` — GPIO, `c` — connector, `ad` — also on the adapter-s3, `adc` — analog allowed (GPIO5, 6, 7); `m` 0 off / 1 input / 2 output / 3 analog; `pull` 0 to 3.3 V / 1 to GND / 2 none; `v` — current value (output — pin level), `volts` — analog voltage |
| POST | `/api/gpio` | Save the pin map `{"pins":[{p,m,pull?,inv?,deb?,bootOff?,k?,b?,u?,name?}]}` → `/gpio_map.json`, names → `/labels.json`; the loop task re-applies pins and completes `GPIO_101` in `devices.json` (`gpioN` params / controls) within ~1 s. **400** unknown pin, analog off ADC1, units > 8 characters; **507** no cache slots |
| GET | `/api/rest/sample?dev=ID` | The device's last packet sample (`/rest_sample_<addr>.json`) as is; **404** `{"error":"no sample"}` if none has arrived yet |
| POST | `/api/rest/sample/refresh?dev=ID` | Store the next packet as the new sample |
| GET | `/api/rest/map?dev=ID` | Chosen parameters: `{"maxParams":24,"otherParams":N,"params":[{dev,name,path,label,type,err?}]}` (`otherParams` — chosen in other REST devices) |
| POST | `/api/rest/map` | Save the choice `{"dev":ID,"params":[{name,path,label?,type,err?}]}` → the device's `params` in `devices.json` + entries in `rest_map.json`. **400** bad name/path/duplicate; **413** more than `REST_MAX_PARAMS` (24) across all REST devices, or the device entry does not fit into a 1 KB document; **507** no cache slots |

The packet is copied into a static buffer (the AsyncTCP handler only copies it) and parsed by
`processRestData()` in `loop()` — through an ArduinoJson filter built from the chosen paths, so only the
needed values get into memory. Without a token packets are accepted (the device card and `rest.html` warn
"insecure"). A packet with an unknown `addr` during the provisioning window becomes a candidate `rest_<addr>`
(type 105); outside provisioning it is dropped.

Page — `rest.html?dev=ID` (the "Packet parameters" button on the REST device card).

## File system

| Method | Path | Description |
|---|---|---|
| GET | `/api/fs/list?dir=/&offset=0&limit=20` | Files and folders of one folder, in pages |
| GET | `/api/fs/download?file=...` | Download a file; with `&inline=1` — view it in the tab (type by extension) |
| POST | `/api/fs/upload?dir=/` | Upload a file (multipart) into folder `dir`; since 1.1.102 every write is checked — on a failure (e.g. the flash is full) `500 WRITE_FAIL`, the working file is left untouched |
| POST | `/api/fs/delete` | Delete a file (form field `file`) |

All of them need `?token=...` (401 — no token, 403 — wrong token, or nobody has logged in with the PIN since
the restart).

Notification sounds — for the app card (`application.html` opens without a token, as does saving apps):

| Method | Path | Description |
|---|---|---|
| GET | `/api/audio/list` | `{"files":["AIRING_DONE.wav",…]}` — only `*.wav` from `/audio` (up to 100) |
| POST | `/api/audio/play?file=NAME.wav[&vol=0..100]` | Play a file from `/audio` on the controller (queued for `loop()`). `vol` — a test volume, % (the ▶ next to the volume settings); without it — the controller's own day/night volume. Since 1.1.109 another controller calls it to play a notification here ("Where to play"); no PIN |

**`/api/fs/list`** returns the list in pages, because the full listing does not fit in RAM:

- `dir` — the folder (`/` by default), `offset` — how many entries to skip (0 by default), `limit` — page
  size (20 by default, 25 at most).
- Response: `{"dir":"/","offset":0,"files":[{"name":"apps.json","size":11286,"dir":false}],"more":true}`.
- Since 1.1.100 the list (and `/api/audio/list`) is a guarded JSON stream: buffer sized up front, memory check,
  at most two at once, otherwise `503 LOW_MEMORY` / `BUSY`. `/api/fs/download` goes through the static file
  queue (one file at a time, see `web_static`), `404` if the file is missing.
  `more: true` means there are more entries — the next request uses `offset += files.length`. There is no
  total count in the response.
- Entries come in FAT order (not sorted); the client sorts them.
- Errors: 400 — bad path, 404 — no such folder, 500 — the file system did not open, 503 — not enough free
  memory (repeat the request).

**Paths.** `file` and `dir` accept a bare name (`apps.json`) or a path with a subfolder (`sub/a.txt`,
`/sub/a.txt`). A path with `..`, `\` or longer than 128 characters — 400. Folders are not created or deleted
through the API.

The FTP server (`setupftp`) is a separate way into the files; page `ftp.html`.

## Filling the files from a release (`sdfill.cpp`)

| Method | Path | Description |
|---|---|---|
| GET | `/api/sdfill/status` | State of filling / checking the files (progress, current file, error); `sdPartMB` / `sdFreeMB` — the LittleFS partition size and free space |
| POST | `/api/sdfill/start[?full]` | "Check and repair files" (`full` — compare hashes of all files). No PIN only while the card has no web interface |

While the card has no interface (a new card) or the files are being updated after a new version, `/` and
`/index.html` serve a built-in progress page.

## OTA updates

| Method | Path | Description |
|---|---|---|
| POST | `/api/auth/ota` | PIN authorisation before an update |
| POST | `/update` (`Update.h`) | Receives the firmware binary; in `NORMAL_MODE` the loop stops while `otaAuthorized` |

Page — `update.html`. The PIN on the page gives a UI token; the controller's OTA token is requested only
right before uploading controller firmware (while `otaAuthorized`, the controller loop is stopped).

## OTA of ESP-NOW nodes (`node_ota.cpp`)

Protocol — [`ESPNOW-PROTOCOL.md`](ESPNOW-PROTOCOL.md), section 8. All except `/api/node/fw` need
`?token=<uiToken>`.

| Method | Path | Description |
|---|---|---|
| POST | `/api/node/info?node=<id>` | Query the node (`CMD_INFO`); the answer is written to `devices.json` → `fw` |
| POST | `/api/node/ota/upload?node=<id>` | The node's `.bin` (multipart). 409 — another update is running, the node has not been queried, a different variant, does not fit, a repeater |
| POST | `/api/node/ota/cancel` | Drop the OTA job and the INFO request |
| GET | `/api/node/ota/status` | `{"ota":{"node":5,"state":"waiting"/"downloading"} or null,"info":{"node":5} or null}` |
| GET | `/api/node/fw?t=<token>` | Serves the `.bin` to the node (one time only, `x-MD5` header) |

**Explore** (`explore.cpp`, S3 2.1.7; [`ESPNOW-PROTOCOL.md`](ESPNOW-PROTOCOL.md), section 4b). No PIN, like
`/api/device/save`. Recommendations are computed by `provisioning.html`; it applies them with `/api/device/save` (`viaId`).

| Method | Path | Description |
|---|---|---|
| POST | `/api/explore/start` / `finish` / `abort` | Start (relays join, then 5 polls each) / collect the reports / stop |
| GET | `/api/explore/state` | `phase` (`idle`/`join`/`ping`/`listen`/`collect`/`stop`/`done`), `ping` %, `relays` (`id`, `name`, `via`, `ver`, `old`, `joined`, `reported`, `pinged`, `hear` — whom the relay hears: `id` 0 = the controller, `avg`, `best`, `n`), `sensors` (`heard`, `rssi` — heard directly, `copies` — relays that forwarded it), `ctl` — whom the controller hears |

**Klavdia OTA** (`voice_ota.cpp`): the image is stored on the controller, the node asks for it itself once a minute. On the ESP32-S3 the image does not fit in flash: update Klavdia from her own page.

| Method | Path | Description |
|---|---|---|
| POST | `/api/voice/fw/upload?token=` | `voicenode.bin` → `/fw/voicenode.bin` + `/fw/voicenode.json` (version from `esp_app_desc_t`, size, MD5); ESP32-S3 and the `voicenode` project only |
| POST | `/api/voice/fw/start?token=` / `/api/voice/fw/cancel?token=` | Request / cancel the update (the `go` flag, RAM only) |
| GET | `/api/voice/fw/status?token=` | For `update.html`: `file`, `go`, `node` (version, state, %, error, IP, how many seconds ago) |
| GET | `/api/voice/fw/info?v=&st=&p=&e=` | Klavdia's request (no PIN): her version and state → `{version,size,md5,go}`; 404 — no image |
| GET | `/api/voice/fw` | The image itself in chunks under `SdLock`, `x-MD5` header |

---

## Apps (`server_applications.cpp`)

| Method | Path | Description |
|---|---|---|
| GET | `/api/apps/catalog` | Catalogue of app types (`apps_catalog.json`) |
| GET | `/api/apps/list` | Configured apps (`apps.json`) |
| POST | `/api/apps/add` | Add an app |
| POST | `/api/apps/delete` | Delete an app |
| POST | `/api/settings/set` | Change the settings of one app: `{ "id": …, …preset/weather fields }` → `handleAppSettings`; `404 NOT_FOUND` — no such `id`. CORS allowed (a page of another controller). S3 from 2.0.1: thermostat setpoint `{ "id", "base", "nbase" }` (5–30 °C; the home-page app window) — writes `weather.base/nbase/hyst` and the mirrored `preset` limits (setpoint ∓ hysteresis); `503 BUSY` — the file is busy. The thermostat status (`/api/apps/status`) gives the current `base`/`nbase` |
| GET | `/api/apps/display` | Data for rendering the cards on the main page |
| GET | `/api/apps/status` | Current state of every app (the `handleAppByType` dispatcher). Since 1.1.109 `say: true` — Klavdia may speak the app's change OK ↔ WARN (`alert.klavdia` and the night filter allows it). For `value_control` since 1.1.110 `status` is the state after the alarm/normal delays, `meta` — a row per condition input (a time-of-day condition has no row). `localtime` — the controller clock (`hour`, S3 2.1.0 `min`) |
| GET | `/api/apps/cache` | Dump of the value cache (`ValueEntry[]`) |
| GET | `/api/apps/ctrlcache` | Dump of the control cache (`ControlEntry[]`) |
| GET | `/api/apps/history` | App value history (`log.csv`): `?key=&date=today\|DDMMYY`, chunked stream |
| POST | `/api/thermostat/airing` | Airing: `?id=<app id>&on=1\|0` — the room thermostat is off for 15 min (`on=0` — cancel) |
| POST | `/api/thermostat/warm` | "I'm cold": `?id=<app id>&on=1\|0` — the room warms up by 1 °C (ceiling 24 °C, up to 60 min), settings stay unchanged (`on=0` — cancel) |
| GET | `/api/values/list` | All available parameters (key + metadata) for the app builder |
| GET | `/api/controls/list` | All available controls |
| POST | `/api/controls/set` | Set a control state: `{ "key": <uint32>, "value": <int> }` → `setControlValue(…, force)`: a manual command is sent even when the value has not changed (the device may have switched itself off) |
| GET/POST | `/api/application/config` | Config of the apps page (`web_server.cpp`) |
| — | `/api/webhook*` | ESP32-S3 2.0.1–2.1.x: the app's webhook. Removed in 2.2.0: a webhook is now a channel of the notifications page; `/webhooks.json` was read once by the 2.2.0 migration |

---

## Notifications (`notify.cpp`, ESP32-S3 2.2.0+)

The notifications page `notify.html`: a notification takes up to 8 sources (an app's alert / normal, `device_control` on / off, system `sys:start`, `sys:batt`, `sys:nodata`) to up to 8 channels. Files: `/notifications.json`, `/channels.json`, channel secrets in `/channel_keys.json`. Limits: 32 notifications, 8 channels, texts up to 200 characters. Delivery: a queue in the main loop, retries for up to 10 min. 2.2.0 migrated the old settings (`apps.json → alert`, `/webhooks.json`, the Telegram bot) on its first start; 2.2.1 has no migration. `apps.json → alert` stays: the alert id and Klavdia's own polling.

| Method | Path | Description |
|---|---|---|
| GET | `/api/notify/list` | `{notifs:[{slot, name, src[], ch[], at, nt, vt, aw, nw, normal, night, morning, rep}]}` |
| POST | `/api/notify/save` | One notification (no `slot` or a free one — new). Checks: name, ≤ 8 sources and channels, texts ≤ 200 characters, `rep` 0 or 1…1440 min → `{status, slot}`; 507 — 32 notifications already |
| POST | `/api/notify/del` | `{slot}` |
| POST | `/api/notify/dropsrc` | `{app}` — the app is deleted: notifications where it is the only source are removed, the others lose this source |
| POST | `/api/notify/test` | A draft notification (same fields): sent once with a "(test)" mark; result in `/api/notify/log` |
| GET | `/api/notify/active` | Alerts that last: `[{id, app, name, since, first, acked, silent, notifs[], rep}]` |
| POST | `/api/notify/ack` | `{id}` or `{all:true}` — "Acknowledged": stop the repeats |
| GET | `/api/notify/log` | The last 50 deliveries (RAM): `[{t, n, c, r, k, a}]` — time, notification, channel, result (HTTP code; 1 — sound queued; -2 no connection, -3 no such channel, -4 not delivered in 10 min, -5 Viber refused, -6 channel not set up), kind (0 alert, 1 normal, 2 repeat, 3 test, 4 on, 5 off, 6 morning), attempts |
| GET | `/api/notify/channels` | `{channels:[{id, type: tg\|viber\|sound\|voice\|hook, name, …, code?, ts?}]}`; tokens → `•••`, secrets in a webhook URL and header are masked |
| POST | `/api/notify/channel/save` | **PIN** (`?token=`). One channel; a token equal to `•••` or empty keeps the stored one |
| POST | `/api/notify/channel/del` | **PIN**. `{id}`; the channel is also removed from the notifications |
| POST | `/api/notify/channel/test` | `{id, name, aw?}` — a test message to one channel |
| POST / GET | `/api/notify/viber` | POST **PIN** `{token, hook, id?}`: the main loop registers the webhook (`set_webhook`) and reads the channel (`get_account_info`); GET — `{state, name, from, subs, error}` |
| POST | `/api/notify/findchat` | **PIN** `{token, id?}`: "Find chat" with the channel's bot; the status — `GET /api/telegram/findchat` |
---

## Devices and provisioning (`server_device_provision.cpp`)

| Method | Path | Description |
|---|---|---|
| GET | `/api/devices/list` | Provisioned devices — `devices.json` streamed as is |
| POST | `/api/device/save` | Update a device: `id` + any of `name`, `devicetype`, `application`, `pollInterval`, `viaId`, `absentMin` (BLE tag; 0 — remove), `battThr` (battery replacement threshold, V; 0 — do not monitor) and `battChem` (`alk3`/`li3`/`nimh3`/`custom`, for the page) — 1.1.98. S3 2.1.0: `labels` `{"key1": "Car", …}` — parameter names (empty — remove; `507` — no room, up to 32) and `keyFree` — bits of key holder slots to free (added to those already waiting) |
| GET | `/api/labels` | S3 2.1.0: user names of parameters `{"labels": {"<parameter key>": "name"}}` (`/labels.json`) |
| POST | `/api/devices/delete` | Delete a device |
| GET | `/api/device-types` | Device types (`device_types.json`) |
| GET | `/api/link/stats` | ESP-NOW / BLE link quality from RAM: `{"links":[{addr, rssi, min, avg, seen, answered, polls, miss}]}` — `rssi`/`min`/`avg` in dBm over the last 8 packets, `seen`/`answered` — seconds ago (`null` — never), `polls`/`miss` — recent ESP-NOW polls and how many went unanswered |
| GET | `/api/provision/list` | Candidates to add — `provision.json` streamed as is (`{"candidates":[…]}`) |
| GET | `/api/provision/scan` | Open the provisioning window (BLE scan / waiting for HELLO); `rssi` — ignore weaker devices; `addr` — ask one RS-485 address; `rsall=1` — try RS-485 addresses 1–247 one per loop pass (~45 s, 1.1.98) |
| POST | `/api/provision/stop` | Stop provisioning |
| GET | `/api/provision/status` | Provisioning window state (active / time left); for `rsall`: `rsAll`, `rsChecked` (of 247), `rsFound`; `rekeyNode` / `rekeyAgo` (1.1.103) — an already added node whose key was just rotated, and how many ms ago |
| POST | `/api/provision/add` | Confirm a candidate → create a device. **507** if the type has more parameters than there are free cache slots (`MAX_VALUES` minus reserved): `{"error":"…"}`. The heap state does not block adding |
| POST | `/api/provision/delete` | Reject a candidate |

Page — `provisioning.html`.

---

## Scheduler (`schedularAPI.cpp`)

| Method | Path | Description |
|---|---|---|
| GET | `/api/scheduler/list` | Schedule events (`scheduler.json`). Also readable by the page of another controller from `/controllers.json` (CORS): `scheduler.html` shows the schedules of all controllers |
| POST | `/api/scheduler/save` | Save events (the whole file; CORS as above). The page re-reads the list first and changes one event by `id` |

Page — `scheduler.html`. Execution — `handleScheduler()` in the loop.

---

## Controllers

| Method | Path | Description |
|---|---|---|
| GET | `/api/controllers` | List of controllers (`controllers.json`: `name`, `ip`, `host`; the controller adds the ones it finds through mDNS `_domovyk._tcp` by itself) |
| POST | `/api/controllers` | Save the list |
| GET | `/api/icons` | The "Mine" icon set of the icon picker (`/icons.json`); no file → `{"icons":null}`, the page uses its default set (since 1.1.108) |
| POST | `/api/icons` | Save the whole set `{"icons":[{"c":"fire","n":"Fire, boiler"},…]}`: up to 16 KB (413), JSON syntax is checked without parsing into memory (400), replaced via tmp + `sdReplaceFile` under `SdLock` (503 `BUSY` if the card is busy). No PIN, like saving apps on the same page |
| POST | `/api/control` | A direct control command (relaying / external) |

---

## Implementation notes

- Large responses are built **as a stream** through `Print& out` and the helpers
  `jsonField/jsonString/jsonUInt/jsonFloat/jsonBool` (`server_applications.h`), so the whole JSON is never
  held in memory.
- POSTs with a body are handled by accumulating chunks in `static String body` until
  `index + len == total`, then `deserializeJson`.
- The heap is checked before heavy operations (`heap_caps_get_largest_free_block`, `heapOkForHeavyTask`).
