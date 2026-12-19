# -*- coding: utf-8 -*-
# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
"""Генерує hardware/voicenode/voicenode.kicad_sch (KiCad 8): голосовий вузол «Клавдія».

Запуск:  python hardware/gen_voicenode_sch.py
ESP32-S3-DevKitC-1 N16R8 + мікрофон INMP441 (I2S0) + підсилювач MAX98357A з динаміком (I2S1) +
дисплей SSD1306 (I2C). Підключення — як у прошивці (voicenode/README.md). Друкованої плати немає:
модулі з'єднуються дротами (макетка або паяння «в повітрі»), тож схема — монтажна.
Помічники (символи-блоки, проводи, мітки, перевірки) — з gen_controller_sch.py; повторний запуск
перезаписує ручні правки схеми.
"""
import io
import os

HERE = os.path.dirname(os.path.abspath(__file__))
src = io.open(os.path.join(HERE, "gen_controller_sch.py"), encoding="utf-8").read()
exec(src[:src.index("# ================================================================= символи")])

OUT_DIR = os.path.join(HERE, "voicenode")
PROJECT = "voicenode"
rnd.seed(20261204)
ROOT = uid()

PW_OUT, PW_IN, IN, OUT, P = "power_out", "power_in", "input", "output", "passive"

# ================================================================= символи
DEVKIT = box_symbol("ESP32-S3-DevKitC-1_N16R8", "U", [
    ("5V", "5V", PW_OUT), ("3V3", "3V3", PW_OUT), ("GND", "GND", PW_OUT),
], [
    ("4", "GPIO4", OUT), ("5", "GPIO5", OUT), ("6", "GPIO6", IN),
    ("8", "GPIO8", "bidirectional"), ("9", "GPIO9", OUT),
    ("15", "GPIO15", OUT), ("16", "GPIO16", OUT), ("17", "GPIO17", OUT), ("18", "GPIO18", OUT),
], 6, "ESP32-S3-DevKitC-1, модуль ESP32-S3-WROOM-1 N16R8 (16 МБ флеш, 8 МБ PSRAM)")

MIC = box_symbol("INMP441_Module", "A", [
    ("1", "SCK", IN), ("2", "WS", IN), ("3", "SD", OUT), ("4", "L/R", IN),
], [
    ("5", "VDD", PW_IN), ("6", "GND", PW_IN),
], 4, "Мікрофон I2S INMP441, модуль")

AMP = box_symbol("MAX98357A_Module", "A", [
    ("1", "BCLK", IN), ("2", "LRC", IN), ("3", "DIN", IN), ("4", "SD", IN), ("5", "GAIN", IN),
], [
    ("6", "VIN", PW_IN), ("7", "GND", PW_IN), ("8", "SPK+", P), ("9", "SPK-", P),
], 4, "Підсилювач I2S клас D MAX98357A, модуль")

OLED = box_symbol("SSD1306_I2C_Module", "A", [
    ("3", "SCL", IN), ("4", "SDA", "bidirectional"),
], [
    ("1", "VCC", PW_IN), ("2", "GND", PW_IN),
], 4, "Дисплей OLED 128×64 SSD1306, I2C, адреса 0x3C")

SPK = std_symbol("Device", "Speaker")

# ================================================================== аркуш
# ESP32: живлення — символами, сигнали — мітками (мітки лише між ESP32 і модулями)
place_box(DEVKIT, "U1", "ESP32-S3-DevKitC-1 N16R8", 30, 46, {
    "5V": "+5V", "3V3": "+3V3", "GND": "GND",
    "GPIO4": "MIC_WS", "GPIO5": "MIC_SCK", "GPIO6": "MIC_SD",
    "GPIO8": "I2C_SDA", "GPIO9": "I2C_SCL",
    "GPIO15": "SPK_BCLK", "GPIO16": "SPK_LRC", "GPIO17": "SPK_DIN", "GPIO18": "SPK_EN",
})
text("ESP32-S3-DevKitC-1 N16R8. Живлення й прошивка — роз'єм «USB» (вбудований USB Serial/JTAG);\n"
     "роз'єм «COM» (CH343) не потрібен. Світлодіод WS2812 — на платі (GPIO48, у v1.1 — GPIO38).\n"
     "Не займати: GPIO35–37 (octal PSRAM), 0, 3, 45, 46 (стрепи), 19/20 (USB).", 12 * G, 58 * G, 1.5)

place_box(MIC, "A1", "INMP441", 72, 20, {
    "SCK": "MIC_SCK", "WS": "MIC_WS", "SD": "MIC_SD", "L/R": "GND", "VDD": "+3V3", "GND": "GND",
})
text("Мікрофон, I2S0. L/R на GND — лівий канал", 62 * G, 14 * G, 1.5)

amp = place_box(AMP, "A2", "MAX98357A", 72, 44, {
    "BCLK": "SPK_BCLK", "LRC": "SPK_LRC", "DIN": "SPK_DIN", "SD": "SPK_EN", "GAIN": None,
    "VIN": "+5V", "GND": "GND", "SPK+": "wire", "SPK-": "wire",
})
spk_x, spk_y = amp["SPK+"][0] + 8 * G, amp["SPK+"][1] + G
ls = part(SPK, "LS1", "8 Ом 0,5–3 Вт", spk_x, spk_y, "", label_at=(spk_x + 4, spk_y - 4))
path(amp["SPK+"], (ls["1"][0] - 2 * G, amp["SPK+"][1]), (ls["1"][0] - 2 * G, ls["1"][1]), ls["1"])
path(amp["SPK-"], (ls["2"][0] - 3 * G, amp["SPK-"][1]), (ls["2"][0] - 3 * G, ls["2"][1]), ls["2"])
text("Динамік, I2S1. VIN — саме 5 В (від 3,3 В звук тихий і хрипить).\n"
     "SD (GPIO18) вмикає підсилювач лише на час звуку. GAIN не підключати — 9 дБ", 62 * G, 35 * G, 1.5)

place_box(OLED, "A3", "SSD1306 128×64", 72, 60, {
    "SCL": "I2C_SCL", "SDA": "I2C_SDA", "VCC": "+3V3", "GND": "GND",
})
text("Дисплей-годинник (необов'язковий): без нього вузол працює.\nПідтяжки SDA/SCL — на модулі", 62 * G, 54 * G, 1.5)

text("Голосовий вузол «Клавдія» — монтажна схема: модулі з'єднуються дротами.\n"
     "Прошивка — voicenode/ (ESP-IDF 5.5), підключення — voicenode/README.md", 12 * G, 9 * G, 2.0)

# PWR_FLAG не потрібні: +5V / +3V3 / GND живить сам DevKit (виводи «power_out»: USB 5 В і власний
# стабілізатор 3,3 В)

# ================================================================== запис
finalize_wires()
sch = ['(kicad_sch (version 20231120) (generator "eeschema") (generator_version "8.0")',
       '(uuid "%s")' % ROOT,
       '(paper "A4")',
       '(title_block (title "Domovyk — голосовий вузол «Клавдія»") (date "2026-12-04") (rev "1")'
       ' (company "Domovyk") (comment 1 "Згенеровано: hardware/gen_voicenode_sch.py")'
       ' (comment 2 "ESP32-S3-DevKitC-1 N16R8 + INMP441 + MAX98357A + SSD1306"))',
       "(lib_symbols", "\n".join(lib_symbols.values()), ")",
       "\n".join(items),
       '(sheet_instances (path "/" (page "1"))))']

os.makedirs(OUT_DIR, exist_ok=True)
io.open(os.path.join(OUT_DIR, PROJECT + ".kicad_sch"), "w", encoding="utf-8", newline="\n").write("\n".join(sch) + "\n")
own = [v for k_, v in lib_symbols.items() if k_.startswith("Cloudless:")]
io.open(os.path.join(OUT_DIR, "Cloudless.kicad_sym"), "w", encoding="utf-8", newline="\n").write(
    '(kicad_symbol_lib (version 20231120) (generator "kicad_symbol_editor") (generator_version "8.0")\n'
    + "\n".join(own).replace('(symbol "Cloudless:', '(symbol "') + "\n)\n")
io.open(os.path.join(OUT_DIR, "sym-lib-table"), "w", encoding="utf-8", newline="\n").write(
    '(sym_lib_table\n  (version 7)\n  (lib (name "Cloudless")(type "KiCad")'
    '(uri "${KIPRJMOD}/Cloudless.kicad_sym")(options "")(descr "Символи проєкту"))\n)\n')
pro = os.path.join(OUT_DIR, PROJECT + ".kicad_pro")
if not os.path.exists(pro):
    io.open(pro, "w", encoding="utf-8", newline="\n").write('{\n  "meta": {\n    "filename": "%s.kicad_pro",\n    "version": 1\n  }\n}\n' % PROJECT)
print("OK", len(items), "елементів")
