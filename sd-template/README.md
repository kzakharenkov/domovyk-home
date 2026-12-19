# Controller file template

> Українською: [README.uk.md](README.uk.md)

Clean configs for a new controller (no data of any particular house). Together with the web pages
(`WebPages/` → `web/`) and the sounds (`audio/`) they make up a release's file set (`sd/` in the release, signed
manifest): an empty controller downloads it by itself into its flash (LittleFS) after the first start.

| File | Contents |
|---|---|
| `settings.json` | night / day mode, latitude and longitude (Kyiv by default; set your own for the solar forecast — the first-login wizard does it) |
| `security_settings.json` | Wi-Fi, PIN, Telegram and Google tokens — **empty**; Wi-Fi is set when flashing from the browser, the PIN at the first login |
| `apps.json`, `devices.json`, `controls.json`, `scheduler.json`, `provision.json`, `controllers.json`, `solar.json` | empty lists; the controller creates the system devices (mains detectors, etc.) by itself |
| `apps_catalog.json`, `device_types.json` | catalogues of app and device types |
| `debug_settings.json` | log to a file in flash, CORE tag only |

The files go to the root of the file system. When repairing files from a release, the controller **never
overwrites** these configs — it only creates them if a file is missing. (The folder name is historical: the
earlier ESP32 controller kept these files on an SD card; the ESP32-S3 has none.)
