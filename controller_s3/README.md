# Controller on ESP32-S3 (firmware 2.x)

> Українською: [README.uk.md](README.uk.md)

The Domovyk controller firmware for the **ESP32-S3-DevKitC-1 N16R8** (16 MB flash, 8 MB PSRAM). It runs on the
`hardware/controller-s3` board or on a bare DevKitC-1 (the clock, sound, RS-485 and detectors can be added later).
The circuit, pin-out and firmware were proven on the previous controller board with an ESP32-S3 adapter.

| | |
|---|---|
| Version | 2.x (`version.h`) |
| Storage | **LittleFS in flash**, the `spiffs` partition, 7.9 MB (`partitions.csv`); no SD card |
| Program | 2 × 4 MB, OTA |
| PSRAM | 8 MB (OPI) |
| Logs | debug log 512 KB + 1 archive, daily archives — 2 days |

The `sd*` / `initSD()` / `SdLock` names are historical (the line grew from an ESP32 firmware with an SD card) —
read them as "the file system".

## Pins

The full map is in [`docs/BUILD-FLASH.md`](../docs/BUILD-FLASH.md) §3: LEDs 21 / 10, DS18B20 47, 230 V detectors
17 / 18, I2C 2 / 42, RS-485 DE / RX / TX 41 / 39 / 40, I2S BCLK / LRC / DOUT 3 / 8 / 1. **L2 / L3 inputs — 9 / 4**
(230 V detectors or any "present / absent" binary signal; LOW = present) and **the dry-contact relay — 11**
(HIGH = on). In the firmware they are the `l2_state` / `l3_state` parameters (1 — present, 0 — absent) and the
`relay` control of the "Mains monitor" system device (`GPIO_101`); the relay state is kept in `/controls.json` and
restored after start. An existing `GPIO_101` is completed automatically (`completeSystemDevice`, from
`device_types.json`). Single-phase house — just don't create apps on L2/L3.

**Free pins J5 / J6** (since 2.3.0, `boardio.cpp`, page "Board pins" — `gpio.html`, button on the "Controller
board" card): GPIO12, 13 (J5) and 6, 7, 15, 16, 5, 14 (J6; on the adapter-s3 only 6, 7, 15, 16). Each pin is not
used / an input (pull to 3.3 V, to GND or none, invert, debounce; read every 20 ms) / an output (after boot —
restore the state or off) / analog (GPIO5, 6, 7 only — ADC1; 0–3.1 V, average of 16 readings once a second,
`k · volts + b` in units). An enabled pin is a `gpio<N>` parameter or control of the same `GPIO_101` (now
"Controller board"); the map is `/gpio_map.json`. The pins are unprotected: 3.3 V, up to 20 mA — a relay coil
only through a module or a transistor.

## Build and flash

```
arduino-cli compile --output-dir controller_s3/build controller_s3     # FQBN — in sketch.yaml
arduino-cli upload -p COMx controller_s3 --input-dir controller_s3/build
```

Libraries, Arduino IDE settings and details — [`docs/BUILD-FLASH.md`](../docs/BUILD-FLASH.md).

- Flash through the DevKitC-1 **"UART"** connector (also the 115200 console and Improv); "USB" is not used.
- On the first start the controller formats LittleFS and downloads the pages, sounds and config templates of the
  release of its own version (`sdfill`). For development, `tools/s3/build_fs_image.py --flash COMx` writes a ready
  image (pages from `WebPages/`, sounds and templates from `sd-template/`, a signed manifest), so nothing is
  downloaded. `--config` adds configs of an existing controller — **they hold secrets**, never publish such an image.
- OTA (`update.html`) rejects an image for another chip (the `chip_id` header field).
- **OTA accepts only an image signed with the release key** (`fwsign.cpp`): the image ends with an 80-byte trailer
  (DER ECDSA-SHA256 signature + `DMVKSIG1`); the firmware holds it back, never writes it to flash and checks it
  before `Update.end`. Sign: `python tools/publish/sign_release.py firmware controller_s3/build/controller_s3.ino.bin
  <key>`; check and print the SHA-256: `verify-fw`. An unsigned build of your own always flashes over USB, and over
  OTA only with "Allow custom firmware" in the settings (behind the PIN, `security.allow_custom_fw`). The trailer
  doesn't disturb USB flashing either (the bootloader reads the image by the length in its header), so the site
  serves the same signed file.
- The file manifest is accepted only if its signature is valid **and** its `version` equals the firmware version (an
  old genuine manifest can't roll the files back).
- `/api/info` also returns `uptime` (seconds since start) and `reset` (reason for the last restart: `PowerOn`,
  `Reboot`, `Crash`, `WDT_Task`…).

