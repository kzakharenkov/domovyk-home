# Flashing ESP8266 nodes over UART

> Українською: [README.uk.md](README.uk.md)

Scripts for `esp8266nowretransmit/`. They need the `esp8266:esp8266@3.1.2` core for `arduino-cli`. Python and
pyserial come with the core, nothing else to install:

```
set PY=%LOCALAPPDATA%\Arduino15\packages\esp8266\tools\python3\3.7.2-post1\python3.exe
```

| File | What it does |
|---|---|
| `esptool_core.py` | Runs the core's esptool.py with any arguments (`flash_id`, `erase_flash`, `write_flash`…) |
| `bootlog.py PORT` | Prints the ROM log at 74880 baud: `rst cause`, `boot mode` |
| `bootlog.py PORT --wait-download` | Waits until the module enters the bootloader and exits with code 0 |

## Flashing order (on a USB-UART adapter, e.g. FTDI)

1. **Power.** 3.3 V from a separate supply, or from the SPX3819 on batteries with the EN → Power jumper. From
   the adapter — only GND, TX → RXD, RX → TXD. Set the adapter switch to 3.3 V.
2. **Bootloader.** PROG (GPIO0) to GND and hold, briefly Reset to GND, then release PROG. Check:
   `%PY% tools\esp8266\bootlog.py COM3`. It must say `boot mode:(1,7)`; `(3,7)` means GPIO0 was HIGH at reset.
3. **Upload** — do not touch the module until "Hash of data verified" appears:
   ```
   arduino-cli upload -p COM3 --fqbn esp8266:esp8266:generic:eesz=1M,ResetMethod=ck,baud=115200 esp8266nowretransmit
   ```
   Or build and upload at once: `arduino-cli compile --fqbn <the same FQBN> -u -p COM3 esp8266nowretransmit`.
4. After "Soft resetting…" briefly short Reset (PROG released) so the program starts. Program log —
   `arduino-cli monitor -p COM3 -c baudrate=115200`. Close the monitor before the next upload.

## Pitfalls

- In core 3.1.2 the manual reset is `ResetMethod=ck`. arduino-cli rejects `resetmethod=no_dtr` as an "invalid
  option".
- `Timed out waiting for packet header` — the module is not in the bootloader (see step 2).
- `Invalid head of packet (0x..)` in the middle of writing — the module was reset or lost power during the
  upload. Repeat from step 2; with poor wires `baud=57600` helps.
- The adapter disappeared from `arduino-cli board list` — it restarted. Check whether Windows sees it:
  `Get-PnpDevice -PresentOnly | ? Class -eq Ports`; the arduino-cli list can be stale.
- Esptool prints `Auto-detected Flash size: 4MB` on an ESP-12F — that is fine, an `eesz=1M` image works on 4 MB
  too.
