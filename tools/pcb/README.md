# Auto-routing KiCad 8 boards (Freerouting)

> Українською: [README.uk.md](README.uk.md)

The pipeline used to route the boards in `hardware/` (the controller; earlier — the event sensor and the relay
node). KiCad 8 has no built-in autorouter, so the board goes through Specctra DSN/SES into Freerouting, and the
fills and checks are done with `pcbnew` and `kicad-cli`.

## Installation (once)

```
bash tools/pcb/fetch_tools.sh
```

Puts a portable Java (Temurin 25 JRE) and `freerouting-2.5.0.jar` into `tools/pcb/bin/` (not in git, ~250 MB).
Nothing is installed into the system.

## Running

```
PCB_PROFILE=fab|cnc|single bash tools/pcb/route.sh <board.kicad_pcb> <result.kicad_pcb> [passes=40]
```

The input is a placed board without tracks (all footprints, the outline, keep-out zones). The `.kicad_pro`
and, if needed, `.kicad_dru` must lie next to it — they are copied for DRC.

### Profiles (`pcb_profile.py`)

| Profile | For | Signal / power | Clearance | Vias | Fill stitching |
|---|---|---|---|---|---|
| `fab` (default) | factory two-layer board | 0.25 / 0.4–0.6 mm | 0.2 mm | 0.6/0.3 | 20 mm grid |
| `cnc` | two-layer board for milling | 0.6 / 1.0–1.2 mm | 0.4 mm | Ø2/0.9 — a wire, expensive (`cnc.rules`) | no grid |
| `single` | single-layer board for milling | as `cnc` | 0.4 mm | the top layer becomes wire jumpers (`single.rules`) | — |

Widths can be overridden with `PCB_SIG_W`, `PCB_CLR` (µm), `PCB_POWER` ("+5V:600,+3V3:400").
`PCB_GND_FIRST=1` routes GND already in the first pass together with the signals — needed when signal tracks fence
off part of the ground on both layers and `finish.py` would otherwise add a `WG` wire jumper (relay node rev. 3:
`PCB_GND_FIRST=1 PCB_HV_CLR=3300 PCB_DSN_HOOK=tools/pcb/dsn_hv_fix.py`, 60 passes).
`PCB_DSN_HOOK=<script.py>` runs one more step over each DSN after `dsn_prep.py`. For a board whose 230 V part is
already routed (the relay node) — `tools/pcb/dsn_hv_fix.py`: tracks of class `HV` become `(type fix)` (Freerouting
leaves them alone) and the `HV` class clearance becomes `PCB_HV_CLR` µm (default 3150), so low-voltage tracks stay
more than 3 mm from 230 V copper, zones included (KiCad exports them as `plane`). Remove the low-voltage tracks and
the GND zones first; the `.kicad_dru` isolation rules are still checked by DRC. Freerouting treats zones as power
planes and ignores the class clearance to them, so the hook also adds a keepout around each `HV` zone (its outline
grown by the same clearance, shapely). `ImportSpecctraSES` replaces all tracks with the SES contents and loses most
of the fixed ones — with the hook set, `route.sh` exports `PCB_RESTORE_HV_FROM`, and `import_ses.py` / `finish.py`
put the `HV` tracks back from the input board right after each import (`restore_hv.py`). The scripted zone fill
does not see `.kicad_dru` rules (the KiCad GUI does), so `finish.py` also cuts the `HV` copper, grown by
`PCB_HV_CLR`, out of the GND zone outlines before filling (`restore_hv.cut_gnd`). A board edge drawn as a single
rectangle is read as its four corners.
Class `FIX` (since 2026-12-13, `controller-s3`) — low-voltage nets routed by hand closer to 230 V than
`PCB_HV_CLR` allows (a relay coil next to its contacts): their tracks are also fixed and restored by
`restore_hv.py`; the clearance comes from `.kicad_dru`. Neither DRC nor Freerouting checks clearance between
layers (a bottom track under top 230 V copper), so the board generator adds a keepout around HV copper on both
layers. `finish.py` treats rectangles on `Edge.Cuts` next to a segment outline as slots, not the board outline.

### Steps

| Step | Script | What it does |
|---|---|---|
| 0 | `gnd_fanout.py` (`cnc` only) | a GND via next to every SMD GND pad — otherwise they stay in fill islands |
| 1 | `export_dsn.py` | DSN from the board (`pcbnew.ExportSpecctraDSN`) |
| 2 | `dsn_prep.py` | removes GND (the fill will connect it); widths and clearances from the profile; a strip along the outline |
| 3 | Freerouting | signals; for `cnc`/`single` — with a rules file and no fanout |
| 4 | `import_ses.py` | tracks into the board |
| 5 | `dsn_prep.py … gnd` + Freerouting | second pass — GND and unfinished signals |
| 6 | `finish.py` | GND fills; stitching grid (`fab`); targeted stitching of GND islands: one via where a detached island overlaps the main ground of the other layer; if nowhere — a wire jumper `WG` between holes; for `single` — turns the top layer into `W` jumpers |
| 7 | `kicad-cli pcb drc` + `drc_summary.py` | summary: errors and unrouted |
| 8 | `silk_via_check.py` | silkscreen text over vias (by strokes, 0.1 mm margin) — KiCad DRC does not catch this; must be 0 before Gerbers |
| — | `silk_via_fix.py <board> R9,C9,…` | move the listed designators to the nearest free spot (no vias, other silkscreen or pads) |
| — | `board_preview.py <board> <out.png> ["title"]` | 2D preview for READMEs: top and back (mirrored), `HV` copper in orange, the rest in green (KiCad Python, PIL) |

Intermediate files go to `$TEMP/pcb-route`.

## Things to keep in mind

- **Freerouting results vary between runs** (especially `cnc`): the same board gives 0 or 1–2 GND islands with
  a `WG` jumper. Run it several times in `$TEMP` and take the best; always route **from a clean placement** —
  writing the output into the same file makes it an already routed input for the next run.
- The board's `m_TrackMinWidth` (the generator, `track_min`) goes into the DSN and affects necking — for `cnc`
  keep 0.4, and a 0.35 rule in `.kicad_dru` (necking at pads down to 0.36).
- It **necks tracks at pads** (fab — down to 0.187 mm, cnc — down to 0.36 mm) — the board's `.kicad_dru` must
  have a matching `track_width min` rule (the controller generator writes it).
- **The `--router.fanout.enabled=false` flag** is required for `cnc`/`single`: otherwise Freerouting puts a via
  next to every SMD pad right away. It ignores the `autoroute_settings` block in the DSN — layer and via costs
  are set only by the `-dr` rules file.
- GND pads are connected to the fill **solidly** — Freerouting leaves edge thermal reliefs with one spoke.
- KiCad does not treat `WG`/`W` jumpers as connections (they are wires): DRC will show them as unrouted.

## G-code for milling (Candle / GRBL)

| Script | What it does |
|---|---|
| `cnc_export.py` (KiCad's Python) | F/B copper as polygons (with zone refill), holes, outline, User.1 text strokes (engraving) → JSON |
| `cnc_gcode.py <json> <folder> [double\|single\|single_b]` (shapely) | multi-pass isolation (each pass no closer than ISO_W/2 to any copper), drilling/spot marks, cut-out |

`double` — the controller board: zero at the board corner, the bottom mirrored,
alignment holes for flipping. `single` — a single-layer board: zero at the blank corner, a depth test strip,
labels and spot marks with the V-bit, cut-out without tabs. `single_b` — a single-layer board with copper on B.Cu
(routing profile `single`): the same, mirrored (the B.Cu side is milled), the blank is
the board plus 8 mm margins for clamps, all holes drilled ⌀1.0 (`2_drill_1.0mm.nc`) and a cut-out with tabs (`3_cut_…`). Parameters are at the top of `cnc_gcode.py`.

## 3D renders for the site

`python tools/pcb/render_boards.py [board …]` — renders of the boards ("3D model" on the device pages) until
real photos exist. It generates simplified VRML models of the modules (ESP32 DevKit, HW-125, DS3231, MAX98357A,
230 V detector, glass fuse and reed switch) into `tools/pcb/models3d/`, puts them into a **temporary copy** of
each board together with the KiCad 9 names of renamed library models, renders it with `kicad-cli pcb render`
from **KiCad 9** (KiCad 8 has no such command) and writes `site/prototype/dev/<board>-3d.webp`. The boards
themselves are not changed. Do not save the projects in KiCad 9 — KiCad 8 and the generators cannot read them
back. `models_missing.py <board>` lists footprints without a 3D model.
