# voicenode — Klavdia, the voice node

> Українською, з журналом вимірювань і дотренувань: [README.uk.md](README.uk.md)

ESP32-S3-N16R8 + an INMP441 digital microphone. Its own wake word **"Klavdia"** (microWakeWord, trained on the
owner's voice; the fallback is "Hi ESP" from WakeNet9) → the phrase goes to **Groq Whisper** → text → an **AI**
(Groq `gpt-oss-120b`) picks actions among the controller's apps → the node checks and executes them on the
controller (`http://domovyk.local`) and **speaks** a short answer ("Turned the lawn watering on.") in a Gemini
voice (Aoede) through a MAX98357A. Wi-Fi, API keys and voice control are set on the node's own web page
(PIN login).

This is an ESP-IDF project (not Arduino). It is the most experimental part of Domovyk: the wake word model in
`models/klavdia.tflite` is trained on one family's voices — for your house, record your own samples and
retrain it (see "Wake word" below).

## What we learned on the hardware

- The microphone, I2S and levels are fine (a reference TTS recording and a live voice give the same results).
- **WakeNet "Hi ESP"**: a synthetic English voice — 6 of 6; a live voice with a Ukrainian accent — only
  ~25–30 %. That is why there is a custom wake word.
- **MultiNet** (on-device command recognition) did not understand Ukrainian phrases either in transliteration
  or in phonemes, so it was removed: Groq Whisper recognises the phrase and the AI understands the command.

## Wiring

The wiring diagram (KiCad, PDF) is in [`hardware/voicenode/`](../hardware/voicenode/); the site has a "Flash Klavdia" button
(ESP Web Tools) and the voicenode.bin file for updates through the controller.

**INMP441 (microphone)**

| INMP441 | ESP32-S3 |
|---|---|
| SCK | GPIO 5 |
| WS | GPIO 4 |
| SD | GPIO 6 |
| L/R | GND (left channel) |
| VDD | 3V3 |
| GND | GND |

**MAX98357A (speaker)**

| MAX98357A | ESP32-S3 |
|---|---|
| BCLK | GPIO 15 |
| LRC | GPIO 16 |
| DIN | GPIO 17 |
| SD | GPIO 18 — the amplifier is on only while a sound plays (on clones without a pull-up a floating SD = off) |
| GAIN | leave unconnected — 9 dB (to GND — 12 dB, to VIN — 6 dB) |
| VIN | **5 V** (without enough 5 V the sound is quiet and hoarse whatever the data) |
| GND | GND |

An 8 Ω 0.5 W speaker at 9 dB and volume 100 sounds clean; the firmware cuts frequencies below 200 Hz (a small
speaker rattles on them). For louder sound — a 4–8 Ω 2–3 W speaker in a box.

**SSD1306 (clock display, optional)**

| SSD1306 (I2C) | ESP32-S3 |
|---|---|
| SDA | GPIO 8 |
| SCL | GPIO 9 |
| VCC | 3.3 V |
| GND | GND |

Address 0x3C. Without a display the node works anyway (the log says the SSD1306 does not answer).

GPIO 35–37 on the N16R8 are taken by the octal PSRAM; the strapping pins (0, 3, 45, 46) are not used.

## Building and flashing

ESP-IDF **v5.5.6**. Build with 2 jobs — otherwise esp-dl (a dependency of esp-sr) runs the computer out of
memory.

```powershell
& "$env:USERPROFILE\esp\esp-idf-v5.5\export.ps1"
cd voicenode
idf.py reconfigure             # first time / after changing sdkconfig.defaults (delete sdkconfig)
ninja -C build -j 2 all
idf.py -p COMx flash           # the "USB" connector (built-in USB Serial/JTAG) — flashes without buttons
idf.py -p COMx app-flash       # firmware only, without the models
```

`app-flash` always writes `ota_0`. If the node runs from `ota_1` (after an over-the-air update; console `ota`
shows the partition), it keeps booting the old image: switch it with
`python $IDF_PATH/components/app_update/otatool.py -p COMx switch_ota_partition --slot 0`. The version string
(`version.txt`) is read only at CMake configure time: after raising it run `idf.py reconfigure` before `ninja`.

Through the "COM" connector (CH343) the board did not respond on our breadboard — the console and flashing go
through "USB". The first time, if the board has someone else's firmware: BOOT + RST, then the "USB JTAG/serial
debug unit" appears.

## Flash partitions (`partitions.csv`)

| Partition | Size | What |
|---|---|---|
| nvs | 24 KB | secrets: Wi-Fi, API keys, PIN hash (namespace `net`) |
| ota_0, ota_1 | 3.5 MB each | two firmware images (~2.2 MB) for over-the-air updates |
| model | 2 MB | esp-sr models (`srmodels.bin`, ~0.6 MB) |
| storage | 1 MB | LittleFS: `/cfg/config.json` (settings, not secrets) |
| testpcm | 1 MB | a reference recording for `selftest`, up to ~32 s (written by `tools/write_testpcm.py`) |
| ttscache | 4 MB | cache of spoken phrases (`tts_cache.c`) |
| otadata | 8 KB | which `ota_*` to boot (at the end of flash) |

`idf.py flash` writes the firmware and `model`; it does not touch `storage`, `nvs` and `testpcm`.

## Over-the-air updates (`fwupdate.c`)

Like the ESP-NOW nodes, but the node asks the controller itself:
1. Bump the version in `voicenode/version.txt` (that is how the node sees that the image is new) and
   `idf.py build`.
2. Controller → "Update" → **Klavdia**: upload `build/voicenode.bin`, press "Update Klavdia".
3. Once a minute the node asks `/api/voice/fw/info` (and reports its version and state — they are shown on the
   page), downloads `/api/voice/fw` into the inactive `ota_*` partition, checks the size and MD5, checks that it
   is `voicenode` for the ESP32-S3, and restarts.
4. The new image confirms itself (rollback) as soon as the controller answers, or after 5 minutes of work. If it
   crashes before that, the bootloader returns to the previous one.

A second source is the node's own page behind the PIN, the "Firmware" section (`POST /ota`, the body is the
file). Console: `ota` — version, partitions, state; `ota check` — ask the controller now.
By voice (since 1.2.7): "What firmware version do you have?" — a phrase with "version"/"firmware" (or the
Ukrainian words) is answered at once, without the AI; the dots are spoken as words.

## Settings — `config.json`

The initial one is `data/config.json`, built into the firmware; on the first start it is copied to flash.

| Field | What |
|---|---|
| `wakeEngine` | `microww` — "Klavdia" (default); `wakenet` — "Hi ESP" |
| `microThr` | "Klavdia" threshold 0.5…0.999 (default 0.97); `cfg set microthr` takes effect at once |
| `wakeThr`, `wakeMode` | WakeNet threshold (0 — default 0.63) and mode 90 / 95 (95 — more sensitive, after restart) |
| `micShift` | INMP441 sample shift to 16 bits: 16 — no gain, each unit less — +6 dB |
| `ledPin` | WS2812 (48; DevKitC-1 v1.1 — 38; -1 — none) |
| `stt`, `sttUrl`, `sttModel` | phrase recognition (Groq Whisper `whisper-large-v3`) |
| `llmUrl`, `llmModel`, `llmFallback` | the AI, an OpenAI-style `/v1/chat/completions` API (default Groq `openai/gpt-oss-120b`, fallback `openai/gpt-oss-20b`) |
| `ctrlUrl` | the main controller (`http://domovyk.local`); others — from its `/api/controllers`, since 1.2.9 by name `http://<host>.local` (IP only when there is no name) |
| `ctrlActions` | `true` — execute actions; `false` (default) — only show in the console what it would do |
| `tts`, `ttsModel`, `ttsVoice` | speech: Gemini Live `gemini-2.5-flash-native-audio-preview-12-2025`, voice `Aoede` |
| `volume` | speaker volume 0–100 (default 100); by voice — "louder / quieter / volume 50" |
| `unsureBeep` | (1.2.11) the "didn't hear" beep after the wake word with no phrase — usually a false wake on a sharp sound; off by default (the LED and the false-wake log stay) |
| `newsUrls`, `newsMin`, `newsTopics`, `newsBrief` | news (1.2.8): up to 3 RSS/Atom URLs, one per line (default — Ukrainska Pravda), refresh period in minutes (60), what counts as important, 2–3 top items in the morning briefing (on) |
| `replyLang` | `uk` or `en` — the language of answers (see below) |

## Console (USB, 115200)

A "dumb" terminal does not pass Cyrillic — for `ask` send it percent-encoded UTF-8 (`ask %D1%83%D0%B2…`).

```
cfg list | set <field> <value> | save | reload | reset | json   — settings (cfg help)
ask <phrase>           — the phrase straight to the AI, without voice and Whisper (checks the chain)
ctrl                   — what the AI sees: apps a1…, schedules s1…, state
say <text>             — speak the text
cache                  — the cache of spoken phrases
rem                    — reminders
notes                  — memory notes ("remember…"; also the Notes tab of the page)
alarm                  — alarms (alarm ring / alarm stop)
tone [swap] [32]       — speaker diagnostics: a 440 Hz tone
status                 — wake word, microphone level, memory
net                    — Wi-Fi, IP, whether the API keys are set (never prints the secrets)
pin reset              — a new random PIN for the web page
rec <s>                — record the microphone into the log as "PCM <base64>" lines (up to ~40 s)
selftest [dB]          — feed the reference from the testpcm partition instead of the microphone
fw / fw dump <n|all> / fw clear — saved false wakes
restart
```

## Settings web page

- On the home network — `http://voicenode.local` (or the IP from `net`).
- If Wi-Fi is not set or the network is unavailable for more than 30 s — an open access point
  `voicenode-XXXX`, page `http://192.168.4.1`; it switches off once the node joins the network.
- PIN login: a random 6-digit PIN is generated on the first start and printed to the USB console; a new one —
  `pin reset`. 5 failed attempts — locked for 60 s; the session is a 30-minute cookie.
- Since 1.2.6 it is one page with tabs (`main/www/index.html`, embedded in the firmware), Ukrainian and English
  (the EN/УКР switch in the header, remembered by the browser). Data comes from `GET /api/state` (JSON); settings
  are saved with one "Save" bar at the bottom (`POST /api/save`, only the changed fields); quick actions,
  alarms, notes and system actions apply at once. Old addresses `/see` and `/notes` open the matching tab.
- **Overview:** problems (AI on the fallback model, controller not answering, missing keys), the last
  5 conversations (phrase and reply, RAM only, `talk.c`), today (next alarm, reminders ahead, notes, controller
  alarms by app name), quick: volume, display brightness until the next day/night switch, night light
  (white / warm / red, 10 min), "say aloud".
- **Notes:** notes (add, edit in place, delete one or the ticked ones, search) and reminders (delete).
- **Alarms:** up to 5 — time, weekdays (none — once), on/off without deleting (`"off":true` in
  `/cfg/config.json`); alarm volume; "morning summary after 'enough'" (`alarmBrief`, off — just "Okay").
- **What she sees:** for each app and schedule of the controller — "hidden" (not in the AI request), "sees"
  (state and history, no actions) or "controls"; a "Weather forecast" switch. Stored in `/cfg/see.json`. Until
  it is saved for the first time everything is "controls"; after that new items default to "sees".
- **Settings:** voice, reply language, volume, day/night brightness, controller address, "Control the
  controller", AI model and fallback model, AI address and recognition model, wake-word sensitivity (low /
  medium / high = `microThr` 0.985 / 0.97 / 0.95).
- **Connection:** Wi-Fi and the Groq / Google AI Studio keys. The page never shows the password or keys back
  (only the last 4 characters); an empty field means "do not change".
- **System:** firmware version and update with a file (`POST /ota`), false-wake recordings (count, erase),
  PIN change, sign out, uptime, free memory, restart.
- Plain HTTP, like the controller pages — for the home network only.

## Phrase recognition (Groq Whisper)

- After WAKE only the LED changes (a beep got into the recording and spoiled commands said without a pause).
- **Pre-roll:** the recogniser keeps the last 1.2 s in a ring buffer; the wake word fires late, so if speech
  started within 0.4 s after WAKE, the phrase is sent together with the pre-roll ("Klavdia, what time is it").
- Speech = the voice activity detector **and** loudness not more than 26 dB below the phrase peak (background
  voices and the TV are otherwise counted as speech). The end of the phrase — 2 s of silence after speech; no
  speech at all — 7 s; at most 15 s.
- TLS to Groq, the controller state and the Gemini session are opened right after WAKE, while the person is
  speaking.
- **Continuation:** if there was no speech, or Whisper "heard" a typical hallucination ("Thanks for watching"),
  or there was no command, the node listens once more for 6 s without the wake word.
- An "answer" in which at least two comma-separated pieces repeat the prompt (the app names) is dropped: on
  unclear sound Whisper sometimes returned the prompt itself, and the AI executed it as a command.
- Numbers and times are turned into words before speaking ("08:15", "21.1", "-3.5") — Gemini read digits
  unreliably.
- Groq limits: on a per-minute 429 (wait ≤ 15 s) the node waits and repeats; on a daily limit it switches to
  `llmFallback` until the time Groq names and says so once. Free Groq limits (2026): 20 requests/min,
  2000/day, 8 h of audio per day. Turn on Zero Data Retention in Groq.

Hardware AES is disabled (`CONFIG_MBEDTLS_HARDWARE_AES=n`): it needs a DMA buffer in internal memory, which is
short after the esp-sr models.

## WS2812 LED

Blue — waiting for the phrase after WAKE; yellow — Whisper, AI and the controller; a green flash — done / there
is an answer; red — no speech, an error, an action refused or a limit.

**Night light** — "turn on the night light": `{"do":"light","color","brightness","seconds"}` — white by
default, full brightness, 30 s (up to 10 min), ten named colours, perceptual brightness. The next wake word
switches it off. Only the light — no spoken answer (at night a voice wakes the others).

## Self-test on a reference recording

`tools/write_testpcm.py <recording.wav> -p COMx` writes a WAV (16 kHz, mono) into the `testpcm` partition; the
`selftest` console command feeds it into the pipeline instead of the microphone. So the same phrase can be
replayed with different thresholds without a person. Record a reference from the microphone — `rec <s>`.

## Wake word "Klavdia" (microWakeWord)

`main/microww.cc`: raw microphone sound → **microfrontend** (40 bands every 10 ms; `components/microfrontend`
— the same C files as in `pymicro-features`, used to compute the training spectrograms) → a streaming TFLite
Micro model (`models/klavdia.tflite`, 62 KB, built into the firmware; input [1,3,40] int8, arena ~26 KB in
PSRAM) → the mean of 5 calls > `microThr` → WAKE. During the command window the word is not listened for.

**Training** (`training/train_klavdia.py`, ~15 minutes per 10,000 steps on an ordinary PC without a GPU):
- ~100 "Klavdia" samples from the node's microphone (`rec`, cut by energy) ×25 with augmentation + 3000
  synthetic ones (Ukrainian Piper voices) + recordings of your own speech without the word as negatives + the
  ready microWakeWord negative sets (speech, "party", silence); noise — MIT RIR, AudioSet, FMA (personal
  non-commercial use only).
- Environment — a Python 3.10 venv (`datasets<4`). Voice recordings stay on your PC, never in git.
- `training/stream_test.py model.tflite recording.wav` — a streaming run on the PC exactly as on the device; the
  numbers match the console (`WAKE … p=`).

**False wakes** (`wakelog.c`): for every WAKE that did not lead to a command, the 1.2 s pre-roll is saved to
LittleFS `/cfg/fw/<n>.raw` (up to 16) with a line in `/cfg/fw/index.txt` (time, probability, reason, what
Whisper heard). On the PC: `training/fetch_false_wakes.py [COMx] [--clear]` → WAV files. Listen to them
before retraining — only real false wakes go into the negatives. Retraining:
`MWW_STEPS=5000 train_klavdia.py features config train export` on top of the previous model, own negatives with
weight 10 (`MWW_NEGW`) and ×5 augmentation (`MWW_NEGREP`). Typical result after a few rounds: 95 of 96 own
samples ≥ 0.97, the collected false wakes ≤ 0.04.

**Switch** (1.2.22): System → False wakes → "Keep false wakes" (`fwKeep` in `/cfg/config.json`, page key `fwk`),
**off by default**: without a collecting server nobody needs the recordings and they only wear the flash. When off,
no pre-roll buffer is taken in PSRAM and nothing is written; existing recordings stay.

**Over Wi-Fi and on the server** (1.2.16): `GET /api/fw`, `GET /api/fw/wav?n=`, `POST /api/fw/del?n=` — with
the page session or the PIN in an `X-Pin` header (one session only; the server does not log the user out). Page:
System → Show recordings. `fetch_false_wakes.py --http http://NODE [--clear] [--out DIR]` (PIN from `KLAVDIA_PIN`).
The Frigate box runs it hourly as a user systemd timer (`training/server/`), saving to `~/klavdia/false_wakes/`.
Since 1.2.18 a recording is read in 512-byte pieces into a stack (internal-RAM) buffer: after hours of uptime the
flash driver could no longer get its internal bounce buffer for a PSRAM destination, and an empty WAV went out. A
failed read now answers `503 fwread`, a short one drops the connection; the script skips both and retries next hour.
`/api/state` → `sys` also reports `ramBlk` (largest internal block) and `ramMin` (lowest free internal RAM).

## Voice control (Whisper → AI → controller)

- **Command queue** (1.2.16): if the controller does not answer (no connection, 429, 503), the action is queued,
  Klavdia says the controller is busy and the command is waiting, and keeps listening; a separate task (`ctrlq`,
  stack in PSRAM) retries every 3 s for up to 30 s. Success — only a "done from the queue" line in Conversations;
  failure — said aloud. A new action with the same key replaces the waiting one; up to 4, RAM only.
- **Controller address** (1.2.16): the IP of a `*.local` name is cached; a request with no connection forgets it.
- **"Acknowledged"** (1.2.19): «прийнято» / «зрозуміла» / "got it" — a phrase of up to three words, no AI —
  `POST /api/notify/ack {"all":true}` on the controller (S3 2.2+): repeats of active alerts stop. 404 — "this
  controller has no alert page".
- **Speak app alerts herself** (1.2.19, `alertsOwn`, on by default): switch it off on the Settings tab when the S3
  already sends alerts to the "Klavdia — voice" channel, so she does not say them twice.
- **Character** (1.2.20, `style`: 0 plain — default, 1 witty with light sarcasm, 2 caring; how often — `styleFreq`
  since 1.2.21: rarely ≈ 1/3, every other — default, every answer): a conversational answer, question or news reply gets one extra sentence after the facts; commands, alerts, the alarm,
  the morning summary and reminders stay plain. No jokes about alerts, leaks, fire, safety or power cuts; in news —
  only about light topics. By voice, no AI: «будь серйозною» / «без жартів», «будь веселою» / «з гумором», «будь
  турботливою». «Пожартуй» / «анекдот» — a short joke in any character. Console `ask -s 1|2 <phrase>` — the
  character every time, for testing; `tools/style_try.py` — the same on a PC (needs `GROQ_API_KEY`).
- **Wi-Fi buffers** (1.2.21, `sdkconfig.defaults`): 8 static RX and 8 static TX (were 16 + 16), 16 dynamic RX, AMPDU
  window 6. They live only in internal RAM: free after boot 43.7 KB instead of 16.4, largest block 21.5 KB instead of
  6.6, 16–18 KB while streaming speech to the controller instead of 3–8; audio speed unchanged. `sdkconfig` is not in
  git — after changing `sdkconfig.defaults` edit `sdkconfig` too (or delete it).

- **Controller state** (`ctrl.c`, HTTP on the home network, no PIN — like the index page): right after WAKE —
  `/api/apps/status`, `/api/apps/ctrlcache`, `/api/apps/list`, `/api/scheduler/list`; every 10 minutes —
  `/api/controllers` and `/api/apps/catalog`. If it does not answer, the previous snapshot is used. While the
  controller is busy with the cloud (up to ~15 s, 429), requests are retried for up to 12 s.
- **The AI request** (`assistant.c`): the fixed part first — the instruction, apps `a1…` with allowed operations
  and settings, schedules `s1…`; then the state and the phrase. Parts of the instruction (actions, alarms,
  history, weather, reminders) are added only when the phrase is about them — questions cost ~1,800–2,300
  tokens instead of ~4,000. The answer is JSON `{"actions":[…],"reply":"…"}`.
- **Actions** are checked and executed by `ctrlExecute`: only the issued `aN`/`sN` and their allowed operations;
  `on/off` → `/api/controls/set`; `set` → `/api/settings/set` or `/api/apps/add`; `target` (thermostat);
  `airing` → `/api/thermostat/airing`; `warm` ("I'm cold") → `/api/thermostat/warm`; `schedule` →
  `/api/scheduler/save`. Limits: thermostat 10–28 °C, timer 1–240 min, SOC 0–100 %. A failed action replaces
  the AI's answer ("Could not: …").
- **Models:** `gpt-oss-20b` confused and refused commands in tests; `gpt-oss-120b` gets them right at the same
  speed (0.5–0.7 s with an open connection).

## Speech output (Gemini Live → MAX98357A)

- **Synthesis** (`tts.c`): Gemini Live over WebSocket (a Google AI Studio key, separate from Groq). The "native
  audio" model is free without a request limit. The instruction says "read verbatim"; the transcript of what was
  spoken is printed. Sound — 24 kHz PCM, played as it arrives.
- **No "thinking"** (1.2.8, `thinkingConfig.thinkingBudget = 0` in the session setup): the native-audio model
  used to think before reading (~110 tokens) — the first sound came after 7–10 s and the server itself cut long text
  mid-word. Now the first sound arrives in ~1.6–2.3 s. The model still sometimes skips part of a word (about 1 in 5
  long phrases); `temperature 0` and a trailing " …" reduce it but do not remove it.
- **One phrase — one session**: a session remembers previous turns and sometimes "continued" them. A new session
  is opened on WAKE while the person is speaking.
- **Cache** (`tts_cache.c`, 4 MB partition): phrases without digits, a ring of sectors — flash wear is not a
  concern. A phrase is cached only if the transcript matches the text.
- **Speaker** (`speaker.c`): I2S1, a 200 Hz high-pass filter, software volume, 300 ms buffering. Short
  synthesised chimes for "done", "did not hear" and "error".
- **False wakes in silence**: the word is accepted only if the voice activity detector heard speech in the last
  1.5 s.
- **Not hearing itself**: while the speaker plays and 0.3 s after, the model does not listen; then the buffer is
  cleared.
- **Through the controller speaker** (1.2.15, `spkRemote`, "Speak through the controller speaker" on the page; S3
  2.1.3+): speech and the alarm go as a TCP stream to port 8125 of the controller from `ctrlUrl` (`spkHost` —
  another `host[:port]`). Header `DVP1` + rate (u16 LE) + 2 spare bytes, then 16-bit mono PCM with Klavdia's volume
  already applied; closing the connection ends the phrase. Chimes stay on her own speaker. No connection within 1 s
  or a broken send — the phrase (or its rest) plays on her own speaker; the page shows where the last sound went.
  The wake word stays muted until the estimated end of playback on the controller (+0.3 s buffer, +0.15 s tail).
  The controller accepts only the address Klavdia polls `/api/voice/fw/info` from.

## Value history ("what was the temperature yesterday at noon")

The AI action `{"do":"history","app":"aN","stat":"at|min|max|avg","from":"YYYY-MM-DD HH:MM","to":…}`: the
node reads the needed days from `GET /api/apps/history` (the controller log, a point every ~10 min, ~5 days)
and computes the value at a moment (±30 min) or the min / max / average over a period. The AI writes the answer
with `{v}` and `{t}`, the node substitutes the number and time. "At night" — the house's last night (limits from
the controller).

## Weather forecast ("will it rain tomorrow")

Coordinates come from the controller's `GET /api/info`, the forecast from Open-Meteo without a key (3 days,
hourly and daily). Refreshed every 30 minutes. The AI gets a short text (now, each of 3 days, parts of the day)
only for phrases about the weather (~550 tokens). Rule: chance ≥ 60 % — "will", 30–59 % — "may", < 30 % —
"unlikely".

## Alarm and briefing

`alarm.c`: up to 5 alarms on the node itself (time, weekdays, one-off), by the node's clock. A synthesised
harp-and-chimes melody, volume rising from 5 % to `alarmVolume` over 90 s, silence after 2 minutes without a
reaction. While it rings, "Klavdia" is heard even during the melody; a phrase with "off", "enough", "stop",
"I'm up" switches it off without the AI, followed by the **briefing**: greeting, time, outdoor temperature,
today's forecast, inverter battery, active alarms, up to 3 reminders for today.

## Reminders ("remind me at 13:00 to call the plumber")

`remind.c`: up to 30 one-off reminders on the node (`/cfg/reminders.json`). Set, move, delete and list them by
voice; the confirmation is built by the node from what was actually saved. When it is time — three chimes and the
phrase at alarm volume, repeated after 10 s. The phrase is synthesised **in advance** into the speech cache (a
separate Gemini TTS model over HTTPS), so it plays even without the internet. Missed by more than 2 minutes —
"Missed reminder at 13:00: …". The text scrolls on the display for 5 minutes.

## List to Telegram ("shopping list: milk, bread…", 1.2.14)

The AI action `tg_send` lives in the memory request (`kTg`; phrases with "покупк", "магазин", "телеграм" go there
directly). The AI splits the phrase into `items` (quantity after a dash) and gives a `title`; the node builds the
message — an icon (🛒 for shopping, 📝 otherwise), title, date and time, "• " items — and sends it through the
controller, `POST /api/tg/send` (`ctrlTgSend`, S3 only, 2.0.4): the same chat as the alerts, up to 1000 characters
(longer — several messages marked "(continued)"), at most 10 per hour. The node composes the reply ("Sent to
Telegram: Shopping list, 3 items."). If sending fails (old controller — 404, no Telegram, queue, no link) the items
are saved as notes and the node says so. Works with `ctrlActions` off — it changes nothing in the house.

## Notes ("remember: I lent the dictionary to Oleg", 1.2.5)

`notes.c`: entries without a time — who has what, where things are. Up to 50 in `/cfg/notes.json` (id `mN`,
date written, up to 128 bytes); they never play and never expire. With a time or day it is a reminder;
"remember", "write down" without one — a note; "remind me" without a time still asks "when?". Reminders and notes
have a **separate memory request**: their instructions (`kRemind`, `kNotes`), the full reminder list with the
calendar and all notes — without the controller's apps and state. An obvious phrase (`notesAbout`) goes straight
there; any other goes to the main request, which carries only the short `kMemoHook` instead of ~600 tokens of
reminder rules: if the phrase is about them ("where is my passport?") the AI answers `{"do":"memo"}` and the node
repeats the phrase as a memory request (that one answers `{"do":"home"}` if it is about the house after all; never
a third request). The main request and the briefing only know how many reminders there are today. "Who has my dictionary?" — one sentence and when it was noted; "what might I have
forgotten" — the list. "The dictionary came back" removes the matching note. The node builds the confirmation
from what was actually stored. "Clear all notes" — the node asks back and listens without the wake word; "yes"
within 30 s clears, "no" cancels (`notesClearReply`, no AI call). The Notes tab of the page, console `notes`.

## News ("what's new?", 1.2.8)

`news.c`: up to 3 RSS or Atom feeds (the "News" card on the Settings tab) are fetched by a lowest-priority background
task every `newsMin` minutes, only while Klavdia is idle. Items (title, lead, time) for the last 24 h live in PSRAM, not
in flash. A **separate news request** (like the memory request) carries only what the user cares about
(`newsTopics`) and the fresh headlines of the last 12 h — about 1.1k prompt tokens for 20 items; it is chosen by the
words of the phrase, so ordinary commands cost nothing extra. The AI returns `said` and the node marks those items as
spoken; for 3 minutes afterwards "more" and "tell me more about the second one" go to the news request too. The
morning briefing (`newsBrief`) adds 2–3 top unspoken items. Console: `news`, `news fetch`.

When the main model ran out of quota, the "answering with the fallback model" notice used to be lost if the same
answer needed a second request (memo/home hook, briefing); since 1.2.8 it is prepended to the final answer.

## Controller alerts out loud (1.2.3–1.2.4)

An app on the controller with "Klavdia" ticked under "Where to play" gets `say:true` in `/api/apps/status`
(night filter applied there). The node speaks only OK↔WARN changes — `alertText` / `normalText`, `{name}` = app
name — with the reminder chime; alerts already active at boot are shown on the display only. `POST /say`
(form field `text`, up to ~200 letters, no PIN, at most once per 3 s) speaks a phrase the same way — the ▶ button on
the controller's app page uses it to preview the alert text.

## Clock display (SSD1306 128×64)

`display.c`: time from SNTP (Kyiv time zone; until NTP — the controller's time), large segment digits in the blue
part; in the yellow strip — 12×12 icons of the controller's active alarms (from `/api/apps/status` every 30 s)
and a microphone while Klavdia is listening. Brightness 0–100 separately for day and night (by voice too), a
1 px shift every minute against burn-in.

## English answers (`replyLang`)

The "Answer in English" setting (node page, `cfg set lang uk|en`) or by voice: "switch to English" /
"speak Ukrainian". With `en`: Whisper uses `language=en`, the AI answers in English, Klavdia's own phrases,
reminders and speech are in English.

## Memory notes

Internal RAM after esp-sr, Wi-Fi and TFLite Micro is ~15–20 KB and fragmented. So: new tasks get their stacks in
PSRAM; large static arrays live in PSRAM (`heap_caps_calloc`), not in `.bss`; cJSON allocates in PSRAM. Tasks
with a PSRAM stack cannot write flash — flash writes go through the speech cache writer task
(`configSaveLater`). `components/esp_websocket_client/` is a local copy of `espressif/esp_websocket_client` 1.8.0
whose only change is creating its task with a PSRAM stack (`xTaskCreatePinnedToCoreWithCaps`, marked
"voicenode") — the stock one needs 6 KB of contiguous internal RAM, and without it Klavdia listened and thought
but stayed silent.
