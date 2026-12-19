#!/bin/bash
# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Завантажує в tools/pcb/bin портативну Java (Temurin 25 JRE, Windows x64) і Freerouting 2.5.0.
# Тека bin/ не в git (~250 МБ). Запускати один раз на новій машині.
set -e
T="$(cd "$(dirname "$0")" && pwd)"
B="$T/bin"
mkdir -p "$B" && cd "$B"
if [ ! -x jre/bin/java.exe ]; then
  curl -L -o jre.zip "https://api.adoptium.net/v3/binary/latest/25/ga/windows/x64/jre/hotspot/normal/eclipse"
  unzip -q jre.zip && rm jre.zip
  mv jdk-*-jre jre
fi
[ -f freerouting-2.5.0.jar ] || curl -L -o freerouting-2.5.0.jar \
  "https://github.com/freerouting/freerouting/releases/download/v2.5.0/freerouting-2.5.0.jar"
jre/bin/java.exe -version 2>&1 | head -1
ls -la "$B"
