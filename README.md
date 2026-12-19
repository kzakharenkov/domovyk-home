# Domovyk — a cloudless smart home

[![DOI](https://zenodo.org/badge/DOI/10.5281/zenodo.25416296.svg)](https://doi.org/10.5281/zenodo.25416296)

**[Українською нижче](#domovyk--розумний-дім-без-хмари)**

Domovyk is an open smart-home and energy controller for a private house, built on an ESP32-S3. All the logic,
settings and the web interface live in the controller's own flash memory, so the house keeps working when the
internet goes down, and there is no subscription. A Google account and a Telegram bot add remote access and
alerts, and they are optional.

It grew out of a real house with power cuts, an inverter with a battery, five heating zones, a garden and a
cat. Every app in it exists because that house needed it.

**Site and videos:** https://domovyk.spilno.pro · YouTube [@domovykhome](https://www.youtube.com/@domovykhome)

## What it does

| Area | Examples |
|---|---|
| Power | power-cut and RCD alerts, inverter battery, EV charging on solar or the night tariff, an energy manager that plans night charging from tomorrow's solar forecast |
| Heating | per-room thermostats with radiator valves, weather compensation, airing, "I'm cold" boost, pump overrun alert |
| Water | scheduled watering by zone, a running toilet, water in the cellar |
| Doors and presence | door left unlocked, the car is back (BLE), the cat is on the windowsill |
| Voice | **Klavdia**, a voice node on ESP32-S3 with its own wake word |
| Remote | a private page and Telegram through your own Google Apps Script, an alert when the controller goes offline |

## What's in this repository

| Folder | Contents |
|---|---|
| `controller_s3/` | Controller firmware 2.x (ESP32-S3-DevKitC-1 N16R8, Arduino core 3.0.7) |
| `WebPages/` | Controller web interface (goes to `web/` in the controller's flash) |
| `sd-template/` | Clean configs and sounds for a new controller (the folder name is historical) |
| `esp8266nowretransmit/` | ESP-NOW wireless node firmware (ESP8266 / ESP-01): thermostat, door, relay, event sensor |
| `voicenode/` | Klavdia voice node (ESP-IDF 5.5, ESP32-S3) |
| `hardware/` | KiCad 8 schematics and boards, Gerbers |
| `apps-script/domovyk/` | Optional cloud: Google Apps Script (shell for your spreadsheet + signed code bundle) |
| `docs/` | Architecture, data model, HTTP API, ESP-NOW protocol, build and flashing, known bugs (Ukrainian copies — `docs/uk/`, and `README.uk.md` in the folders) |
| `tools/` | Board routing and node flashing helpers |

## Getting started

1. Build the controller (boards in `hardware/`, or wait for kits).
2. Flash it from the browser on the controller page of the site, or build it yourself — see
   `controller_s3/README.md`.
3. Connect it to Wi-Fi right on the flashing page; the controller downloads its web pages and sounds itself.
4. Open `http://domovyk.local`, set a PIN, add sensors and create apps.

## Licence

Code GPL-3.0-or-later, cloud scripts AGPL-3.0-or-later, hardware CERN-OHL-S-2.0, docs and media
CC BY-SA 4.0 — see [LICENSE](LICENSE). A commercial licence is available on request. The name and logo:
[TRADEMARK.md](TRADEMARK.md). Contributing: [CONTRIBUTING.md](CONTRIBUTING.md).

**Use at your own risk.** Some boards work with 230 V mains; Domovyk is not a certified safety or alarm system and
comes without any warranty. Read the [terms and liability](https://domovyk.spilno.pro/en/legal/) before building it.

Developed by [Spilno studio](https://spilno.pro). © 2026 Kirill Zakharenkov, Mykhailo Virych.

**Cite:** [doi:10.5281/zenodo.25416296](https://doi.org/10.5281/zenodo.25416296) (all versions, archived on Zenodo) —
see [CITATION.cff](CITATION.cff).

---

# Domovyk — розумний дім без хмари

Domovyk — відкритий контролер розумного будинку й енергоменеджменту приватного дому на ESP32-S3. Уся логіка,
налаштування й веб-інтерфейс живуть у флеш-пам'яті самого контролера: зник інтернет — дім працює далі, абонплати
немає. Google-акаунт і Telegram-бот додають доступ здалеку й сповіщення — за бажанням.

Проєкт виріс зі справжнього будинку: відключення світла, інвертор із батареєю, п'ять зон опалення, город і
кіт. Кожен застосунок з'явився, бо був потрібен цьому дому. Домовик в українських казках — дух, що живе в
хаті й доглядає її; голосом йому допомагає **Клавдія**.

**Сайт і відео:** https://domovyk.spilno.pro · YouTube [@domovykhome](https://www.youtube.com/@domovykhome)

**Почати:** зберіть контролер (плати — у `hardware/`) → прошийте з браузера на сторінці контролера на сайті
(або самостійно, `controller_s3/README.uk.md`) → підключіть до Wi-Fi там же, на сторінці прошивки — контролер
завантажить сторінки й звуки сам → відкрийте `http://domovyk.local`, задайте PIN, додайте датчики й створіть застосунки.

**Документація** — англійською в `docs/`, українською — у `docs/uk/` і `README.uk.md` у теках.

**Ліцензії:** код — GPL-3.0-or-later, хмарні скрипти — AGPL-3.0-or-later, плати — CERN-OHL-S-2.0,
документація й медіа — CC BY-SA 4.0 ([LICENSE](LICENSE)); комерційна ліцензія — за запитом. Назва й логотип —
[TRADEMARK.md](TRADEMARK.md). Як долучитися — [CONTRIBUTING.md](CONTRIBUTING.md).

**Цитування:** [doi:10.5281/zenodo.25416296](https://doi.org/10.5281/zenodo.25416296) (усі версії, архів Zenodo) —
див. [CITATION.cff](CITATION.cff).

**На власний ризик.** Частина плат працює з мережею 230 В; Domovyk не є сертифікованою системою безпеки чи
сигналізації й надається без гарантій. Перед збиранням прочитайте [умови й відповідальність](https://domovyk.spilno.pro/legal/).
