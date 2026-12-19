# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Вивантажити з ноди підозрілі спрацювання «Клавдії» (wakelog.c) у WAV — для перегляду й дотренування.
#   python fetch_false_wakes.py [COM6] [--clear]
# Записи лягають у %USERPROFILE%\mww_train\false_wakes\<дата>_<ГГХХ>_<n>.wav, опис — у index.txt там само
# (номер|час|ймовірність|причина|що почув Whisper). Записи голосу — лише там, не в git.
# --clear — після успішного вивантаження видалити записи на ноді.
import os, sys, time, base64, wave, datetime
import serial

port = next((a for a in sys.argv[1:] if not a.startswith('--')), 'COM6')
clear = '--clear' in sys.argv
out = os.path.join(os.path.expanduser('~'), 'mww_train', 'false_wakes')
os.makedirs(out, exist_ok=True)

p = serial.Serial()
p.port, p.baudrate, p.timeout = port, 115200, 0.3
p.dtr = p.rts = False          # не перезавантажувати плату
p.open()

def send(cmd):
    p.write((cmd + '\r\n').encode())

def read_until(marker, limit):
    # Нода безперервно друкує статистику, тож чекаємо маркер, але не довше limit загалом
    buf, t0 = b'', time.time()
    while time.time() - t0 < limit:
        buf += p.read(4096)
        if marker in buf:
            time.sleep(0.3)
            buf += p.read(65536)
            break
    else:
        print(f'не дочекався «{marker.decode()}» за {limit} с', file=sys.stderr)
    return buf.replace(b'\r', b'').decode('utf-8', 'replace')

p.read(65536)
send('fw list')
listing = read_until('FW усього'.encode(), 5)
index = [l[3:] for l in listing.splitlines() if l.startswith('FW ') and l[3:4].isdigit() and '|' in l]
if not index:
    print('на ноді записів немає')
    sys.exit(0)

send('fw dump all')
dump = read_until(('FW END ' + index[-1].split('|')[0]).encode(), 20 + 4 * len(index))

# Ім'я — дата, час запису й номер (20261116_1559_1): номери на ноді після «fw clear» знову з 1, і
# за самою датою записи того ж дня перезаписували попередні
year = datetime.date.today().year
names = {}
for l in index:
    n, when = l.split('|')[:2]
    try:
        d, hm = when.split()
        dd, mm = d.split('.')
        base = f'{year}{mm}{dd}_{hm.replace(":", "")}_{n}'
    except ValueError:
        base = f"{datetime.date.today().strftime('%Y%m%d')}_{n}"
    name, k = base, 2
    while os.path.exists(os.path.join(out, name + '.wav')):
        name, k = f'{base}_{k}', k + 1
    names[int(n)] = name
saved, cur, pcm = 0, None, bytearray()
for line in dump.splitlines():
    if line.startswith('FW BEGIN '):
        cur, pcm = int(line.split()[2]), bytearray()
    elif line.startswith('PCM ') and cur is not None:
        pcm += base64.b64decode(line[4:].strip())
    elif line.startswith('FW END ') and cur is not None:
        name = os.path.join(out, names.get(cur, f'fw_{cur}') + '.wav')
        with wave.open(name, 'wb') as w:
            w.setnchannels(1); w.setsampwidth(2); w.setframerate(16000)
            w.writeframes(bytes(pcm))
        saved += 1
        cur = None

with open(os.path.join(out, 'index.txt'), 'a', encoding='utf-8') as f:
    for l in index:
        f.write(f"{names.get(int(l.split('|')[0]), '?')}|{l}\n")
print(f'збережено {saved} з {len(index)} записів у {out}')
for l in index:
    print('  ', l)

if clear and saved == len(index):
    send('fw clear')
    print(read_until('FW записи видалено'.encode(), 5).strip().splitlines()[-1])
p.close()
