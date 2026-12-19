# Прошивка ESP8266-вузлів через UART

> English: [README.md](README.md)

Скрипти для `esp8266nowretransmit/` і `catsensor/`. Потрібне ядро `esp8266:esp8266@3.1.2`
для `arduino-cli`. Python і pyserial беруться з ядра, окремо нічого ставити не треба:

```
set PY=%LOCALAPPDATA%\Arduino15\packages\esp8266\tools\python3\3.7.2-post1\python3.exe
```

| Файл | Що робить |
|---|---|
| `esptool_core.py` | Запускає esptool.py з ядра з будь-якими аргументами (`flash_id`, `erase_flash`, `write_flash`…) |
| `bootlog.py PORT` | Друкує лог ROM на 74880 бод: `rst cause`, `boot mode` |
| `bootlog.py PORT --wait-download` | Чекає, поки модуль увійде в завантажувач, і завершується з кодом 0 |

## Порядок прошивки (макет на FTDI)

1. **Живлення.** 3,3 В від окремого джерела або від SPX3819 з батарей з перемичкою EN → Power.
   Від FTDI — лише GND, TX → RXD, RX → TXD. Перемикач FTDI — на 3,3 В.
2. **Завантажувач.** PROG (GPIO0) на GND і тримати, коротко Reset на GND, потім відпустити PROG.
   Перевірити: `%PY% tools\esp8266\bootlog.py COM3`. Має бути `boot mode:(1,7)`;
   `(3,7)` означає, що GPIO0 у момент скидання був HIGH.
3. **Заливка** — користувач запускає сам (у Claude Code через `!`), щоб бачити прогрес
   і не чіпати модуль, поки не з'явиться «Hash of data verified»:
   ```
   arduino-cli upload -p COM3 --fqbn esp8266:esp8266:generic:eesz=1M,ResetMethod=ck,baud=115200 esp8266nowretransmit
   ```
   Або зібрати й залити одразу: `arduino-cli compile --fqbn <той самий FQBN> -u -p COM3 esp8266nowretransmit`.
4. Після «Soft resetting…» коротко замкнути Reset (PROG відпущений), щоб стартувала програма.
   Лог програми — `arduino-cli monitor -p COM3 -c baudrate=115200`. Монітор закрити перед наступною заливкою.

## Підводні камені

- У ядрі 3.1.2 ручне скидання — `ResetMethod=ck`. Варіант `resetmethod=no_dtr` arduino-cli
  відкидає як «invalid option».
- `Timed out waiting for packet header` — модуль не в завантажувачі (див. п. 2).
- `Invalid head of packet (0x..)` посеред запису — модуль скинули або злетіло живлення під час
  заливки. Повторити з п. 2; на поганих дротах допомагає `baud=57600`.
- Адаптер зник із `arduino-cli board list` — FTDI перезапустився. Перевірити, чи бачить його
  Windows: `Get-PnpDevice -PresentOnly | ? Class -eq Ports`; список arduino-cli буває застарілий.
- Esptool пише `Auto-detected Flash size: 4MB` на ESP-12F — це нормально, образ `eesz=1M`
  працює і на 4 МБ.
