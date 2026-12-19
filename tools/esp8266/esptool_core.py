# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Запуск esptool.py з ядра esp8266:esp8266@3.1.2 (разом із його pyserial) без окремого встановлення.
# Запускати Python-ом ядра: %LOCALAPPDATA%\Arduino15\packages\esp8266\tools\python3\3.7.2-post1\python3.exe
# Приклад: python3 esptool_core.py --chip esp8266 --port COM3 --before no_reset --after no_reset flash_id
import os
import sys

CORE = os.environ.get('ESP8266_CORE_VER', '3.1.2')
T = os.path.join(os.environ['LOCALAPPDATA'], 'Arduino15', 'packages', 'esp8266',
                 'hardware', 'esp8266', CORE, 'tools')
sys.path.insert(0, os.path.join(T, 'pyserial'))
sys.path.insert(0, os.path.join(T, 'esptool'))
import esptool

esptool.main(sys.argv[1:])
