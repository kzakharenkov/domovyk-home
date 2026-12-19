# Building and flashing

> Українською: [uk/BUILD-FLASH.md](uk/BUILD-FLASH.md)

The easiest way is the "Flash" button on the controller page of the site
(https://domovyk.spilno.pro): it flashes the released firmware from the browser and passes your Wi-Fi to the
controller. This document is for building it yourself.

## 1. Platform

- **Module:** ESP32-S3-DevKitC-1 **N16R8** (16 MB flash, 8 MB octal PSRAM), Wi-Fi + Bluetooth LE
- **Framework:** Arduino, ESP32 core **`esp32:esp32@3.0.7`** — the build is verified with exactly this version
- **Sketch:** `controller_s3/controller_s3.ino`; firmware version — `controller_s3/version.h` (2.x)
- **Board parameters** are fixed in `controller_s3/sketch.yaml` (the FQBN with all Tools menu options: 16 MB flash,
  QIO, PSRAM OPI, custom partition scheme). In the Arduino IDE set the same by hand: board "ESP32S3 Dev Module",
  Flash Size 16MB, PSRAM "OPI PSRAM", Partition Scheme "Custom".
- **Partitions** — `controller_s3/partitions.csv` (the core picks it up from the sketch folder): two 4 MB app
  partitions for OTA and a 7.9 MB LittleFS partition for all files — configs, web pages, sounds, logs. There is
  no SD card.
- **Bluetooth:** the core must have `CONFIG_BT_ENABLED` (an `#error` check in the sketch); the firmware uses the
  NimBLE stack.

## 2. External libraries

| Library | Used for |
|---|---|
| `ArduinoJson` (v6, `StaticJsonDocument`) | All configs, the API, the cloud payload |
| `ESPAsyncWebServer` + `AsyncTCP` | Web server |
| `NimBLE-Arduino` (`NimBLEDevice`) | BMS, presence tags, LYWSD sensors |
| `ModbusMaster` | KWS meters over RS-485 |
| `OneWire` | DS18B20 |
| `RTClib` (Adafruit) | DS3231 clock over I²C |
| `ESP_SSLClient` (mobizt) | HTTPS to Google Apps Script (redirect chain) |
| `ESP8266Audio` (Earle Philhower) | WAV voice alerts over I²S |

Built into the ESP32 core: `WiFi`, `WiFiClientSecure`, `HTTPClient`, `ESPmDNS`, `Update`, `LittleFS`, `Preferences`,
`Wire`, `esp_now`, `esp_wifi`, `HardwareSerial`, `freertos/*`.

```bash
arduino-cli core install esp32:esp32@3.0.7
arduino-cli lib install "ArduinoJson@6.17.3" "NimBLE-Arduino@2.2.3" "ModbusMaster" "OneWire" "RTClib" "ESP8266Audio@2.4.1"
# ESPAsyncWebServer + AsyncTCP and ESP_SSLClient — from GitHub (lib install --git-url or by hand into ~/Arduino/libraries)
```

## 3. GPIO map

| GPIO | Purpose |
|---|---|
| 21 / 10 | "Status" / "error" LEDs |
| 47 | DS18B20 OneWire |
| 41 / 39 / 40 | RS-485 DE+RE / RX / TX (`HardwareSerial`, 9600 8N1) |
| 2 / 42 | I²C SDA / SCL — DS3231 clock |
| 3 / 8 / 1 | I²S BCLK / LRC / DOUT — MAX98357A amplifier |
| 17 / 18 | 230 V detectors: mains (L1) / after the RCD; LOW = voltage present |
| 9 / 4 | L2 / L3 inputs — 230 V detectors or any "present / absent" signal; LOW = present |
| 11 | Dry-contact relay, HIGH = on |
| 12, 13 / 6, 7, 15, 16, 5, 14 | Spare GPIO on connectors J5 / J6 of the board |

The board is `hardware/controller-s3` (see `hardware/README.md`). A bare DevKitC-1 already works as a controller:
the clock, sound, RS-485 and detectors can be added later.

## 4. Building

```bash
arduino-cli compile --output-dir controller_s3/build controller_s3     # the FQBN comes from sketch.yaml
```

`controller_s3/build_opt.h` adds `-fcheck-new` to every C++ file, libraries included: together with
`nothrow_new.cpp` (`operator new` returns `nullptr` instead of throwing) a connection accepted with the heap
exhausted is closed by AsyncTCP / ESPAsyncWebServer instead of `abort()`. Changing the file rebuilds everything.

## 5. Flashing

### First flashing (USB)

Connect the DevKitC-1 by its **"UART"** connector (the console at 115200 and Improv Wi-Fi are there too; "USB" is
not used).

```bash
arduino-cli upload -p COMx controller_s3 --input-dir controller_s3/build
```

On the first start the controller formats the LittleFS partition and downloads the web pages, sounds and config
templates of exactly its own version from the signed GitHub release (`sdfill.cpp`): every file is checked against
the release manifest signed with the project key, and the manifest version must equal the firmware version. The
controller needs Wi-Fi with internet access for that — enter it right after flashing on the site's "Flash" page
(Improv), and set the PIN at the first login.

For development there is a ready LittleFS image: `python tools/s3/build_fs_image.py --flash COMx` — pages from
`WebPages/`, sounds and templates from `sd-template/` and a signed manifest of the current version, so the
controller downloads nothing.

### OTA update

1. Build the firmware and sign it with the release key, or download the signed `.bin` from the GitHub release:
   `python tools/publish/sign_release.py firmware controller_s3/build/controller_s3.ino.bin <key>`.
2. Open `http://domovyk.local/update.html`, enter the PIN, upload the `.bin`.

The controller accepts **only an image signed with the release key**: the image ends with an 80-byte trailer
(a DER ECDSA-SHA256 signature + `DMVKSIG1`) that is checked before the update is committed; an image for another
chip is rejected too. Your own unsigned build always flashes over USB, and over OTA only with "Allow custom
firmware" turned on in the settings (behind the PIN). The trailer does not disturb USB flashing either: the
bootloader reads the image by the length in its header.

## 6. Diagnostics at start-up

- **Serial 115200** on the "UART" connector — the log with tags (`=== ESP32-S3 START ===`).
- "Status" LED (GPIO 21): blinking every 500 ms — connecting to Wi-Fi; 1000 ms — syncing time; 2000 ms — normal
  operation. "Error" LED (GPIO 10), 250 ms — the `WIFI_ERROR` state.
- After 5 failed Wi-Fi attempts in a row — `ESP.restart()`.
- `/api/info` returns the version, `uptime` and `reset` (the reason for the last restart: `PowerOn`, `Reboot`,
  `Crash`, `WDT_Task`…).
- Live log control — `logs.html` / `/api/log/*`, stored in `debug_settings.json`.

## 7. Releases

Compiled firmware is not kept in the repository. A GitHub release `v<version>` holds the signed firmware `.bin`
for OTA, the parts for the site's "Flash" button and, in the `sd/` folder, the files and the signed manifest that
the controller downloads. Bump `FW_VERSION` in `controller_s3/version.h` with every release — the controller
fetches the files of exactly its own version.
