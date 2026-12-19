# 230 V detector with optocoupler isolation

> Українською: [README.uk.md](README.uk.md)

A replacement for the ready-made DAT226 modules (A3/A4 on the controller). In the module the voltage is dropped
by one power resistor at a few milliamps, so it gets hot; then there is a bridge, a Zener diode, 100 µF, an
indicator and an EL817. Here the same function takes six tiny parts on the mains side, at ~0.5 mA.

Status: **schematic only, for testing on a breadboard** (2026-11-23). After the test the circuit moves into the
controller board.

| File | What it is |
|---|---|
| `mains_detector.kicad_sch` / `.pdf` | KiCad 8 schematic, 2 channels; ERC 0 |
| `../gen_mains_detector_sch.py` | schematic generator (`python hardware/gen_mains_detector_sch.py`; overwrites manual edits) |

## Circuit (one channel)

```
L ──R1──R2──R3──R4──┬──►|── LED of U1 (1→2) ──┬── N
                    └──|◄── D1 (indicator) ───┘
                                 U1: collector (4) ──┬── OUT → GPIO (INPUT_PULLUP)
                                                    C1 10 µF
                                     emitter (3) ───┴── GND
```

| Ref. (channel 1 / 2) | Value | Package | Why |
|---|---|---|---|
| R11–R14 / R21–R24 | 120 k | 0805 | drop the voltage; **four** of them — the 0805 working voltage is ≤ 150 V, the mains peak is 325 V |
| U11 / U21 | EL817C | DIP-4 (breadboard), EL817CS SMDIP-4 9.53 mm (board) | isolation; "C" — high CTR (200–400 %) |
| D11 / D21 | LED | 0805 | indicator; anti-parallel to the optocoupler LED — in the negative half-wave the current flows through it, reverse voltage on each ≤ 2 V (no bridge or Zener needed) |
| C11 / C21 | 10 µF 16 V, electrolytic | 4 × 5.4 | holds the output LOW between the 50 Hz pulses |
| J11 / J21 | 5.0 mm terminal block | — | L, N (channel 1 — before the RCD, channel 2 — after) |
| J10 | 1 × 3 header | — | OUT1 (GPIO32), OUT2 (GPIO33), GND |

There is **no** external pull-up: `INPUT_PULLUP` in the firmware (~45 k) does it. The usual 10 k will not
work — it needs 0.33 mA, more than the optocoupler gives. The output behaves like the module: **LOW — voltage
present**; the firmware (`controller_s3/mainsmonitor.cpp`, 2 s debounce) is unchanged.

## Calculation

- 4 × 120 k = 480 k → ~0.48 mA RMS, 0.68 mA peak; ~110 mW per chain, **~28 mW per resistor** (0805 is rated
  125 mW): they stay cold.
- The optocoupler conducts only in the positive half-wave (~8 ms of 20). In that time it drains ~3 µC from C1,
  the pull-up adds back ~1.2 µC during the pause → ~0.2–0.3 V at the output, ripple ~0.1 V (the ESP32 LOW
  threshold is 0.8 V).
- The output goes LOW ~0.2 s after the voltage appears and HIGH ~0.6 s after it disappears (2 s debounce).
- The trip point is roughly 80–120 V. The detector only sees "present / absent"; the voltage level comes from
  the KWS meters.

## Breadboard test

**The mains side (resistors, LEDs, the optocoupler input) is at 230 V.** Assemble and rewire it only with the
power off; keep the breadboard in an insulated place and do not touch it while measuring.

1. Output to GPIO32/33 of the controller (or to any ESP with `INPUT_PULLUP`), common GND.
2. 230 V: voltage on OUT — expect 0.2–0.4 V; D1 glows faintly.
3. Through a variac or a series lamp, lower the input to ~180 V: OUT must stay < 0.8 V (margin for the CTR of
   the particular EL817C).
4. After 10–15 minutes the resistors are not warm to the touch.
5. Switch 230 V off: OUT rises to 3.3 V in less than 1 s; the UI shows a "mains lost" event.

## Open

- Moving it into the controller schematic and board: EL817CS + a slot under the optocoupler, the R chain with
  pad spacing suitable for the voltage.
- This detector does **not** go into the relay: there we need to know that the load draws current, and a
  circuit in parallel with the contacts cannot see that. A current sensor is a separate question.
