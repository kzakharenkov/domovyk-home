# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
"""Записати еталонний WAV у розділ testpcm пристрою (для консольної команди selftest).

    python tools/write_testpcm.py <запис.wav> -p COM6

WAV — 16 кГц, моно, 16 біт. У розділ пишеться заголовок «VPCM» + uint32 кількість
відліків + сирий PCM. Зміщення розділу береться з build/partition_table/partition-table.bin,
тож спершу потрібна збірка (idf.py build). Запускати в середовищі ESP-IDF (export.ps1).
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile
import wave

HERE = os.path.dirname(os.path.abspath(__file__))
TABLE = os.path.join(HERE, '..', 'build', 'partition_table', 'partition-table.bin')


def findPartition(name):
    data = open(TABLE, 'rb').read()
    for i in range(0, len(data), 32):
        e = data[i:i + 32]
        if e[:2] != b'\xaa\x50':
            break
        off, size = struct.unpack('<II', e[4:12])
        if e[12:28].rstrip(b'\0').decode() == name:
            return off, size
    sys.exit(f'розділу {name} немає в {TABLE}')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('wav')
    ap.add_argument('-p', '--port', required=True)
    args = ap.parse_args()

    w = wave.open(args.wav)
    if (w.getframerate(), w.getnchannels(), w.getsampwidth()) != (16000, 1, 2):
        sys.exit('потрібен WAV 16 кГц, моно, 16 біт')
    pcm = w.readframes(w.getnframes())

    off, size = findPartition('testpcm')
    blob = b'VPCM' + struct.pack('<I', len(pcm) // 2) + pcm
    if len(blob) > size:
        sys.exit(f'запис {len(blob)} Б не влазить у testpcm ({size} Б)')

    with tempfile.NamedTemporaryFile(suffix='.bin', delete=False) as f:
        f.write(blob)
        tmp = f.name
    try:
        subprocess.check_call([sys.executable, '-m', 'esptool', '--chip', 'esp32s3', '-p', args.port,
                               '-b', '921600', 'write_flash', hex(off), tmp])
    finally:
        os.remove(tmp)
    print(f'testpcm: {len(pcm) / 32000:.1f} с за 0x{off:x}')


if __name__ == '__main__':
    main()
