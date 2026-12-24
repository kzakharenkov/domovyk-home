# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Вивантажити з ноди підозрілі спрацювання «Клавдії» (wakelog.c) у WAV — для перегляду й дотренування.
#   python fetch_false_wakes.py [COM6] [--clear]                  — консоль через USB (pyserial)
#   python fetch_false_wakes.py --http http://192.168.0.129 [--clear] [--out ТЕКА]
#                                                                — по Wi-Fi (з 1.2.16), лише стандартна бібліотека
# По Wi-Fi PIN ноди — зі змінної оточення KLAVDIA_PIN (заголовок X-Pin: вхід на сторінку не забирається).
# Записи лягають у ТЕКА (типово %USERPROFILE%\mww_train\false_wakes) як <РРРРММДД>_<ГГХХ>_<n>.wav, опис —
# у index.txt там само (ім'я|номер|час|ймовірність|причина|що почув Whisper). Записи голосу — лише там, не в git.
# --clear — після успішного вивантаження видалити записи на ноді (по Wi-Fi — кожен окремо, щойно збережено).
import os, sys, time, base64, wave, datetime, json, urllib.request, urllib.error

args = sys.argv[1:]
def opt(name, default=None):
    return args[args.index(name) + 1] if name in args and args.index(name) + 1 < len(args) else default

clear = '--clear' in args
http = opt('--http')
out = opt('--out') or os.path.join(os.path.expanduser('~'), 'mww_train', 'false_wakes')
os.makedirs(out, exist_ok=True)
year = datetime.date.today().year

def base_name(n, when):
    # Ім'я — дата, час запису й номер (20261116_1559_1): номери на ноді після «стерти» знову з 1, і
    # за самою датою записи того ж дня перезаписували попередні
    try:
        d, hm = when.split()
        dd, mm = d.split('.')
        base = f'{year}{mm}{dd}_{hm.replace(":", "")}_{n}'
    except ValueError:
        base = f"{datetime.date.today().strftime('%Y%m%d')}_{n}"
    name, k = base, 2
    while os.path.exists(os.path.join(out, name + '.wav')):
        name, k = f'{base}_{k}', k + 1
    return name

def write_index(rows):
    with open(os.path.join(out, 'index.txt'), 'a', encoding='utf-8') as f:
        for name, line in rows:
            f.write(f'{name}|{line}\n')


def fetch_http(base):
    pin = os.environ.get('KLAVDIA_PIN', '')
    if not pin:
        sys.exit('немає KLAVDIA_PIN у змінних оточення')
    base = base.rstrip('/')

    def req(path, method='GET'):
        r = urllib.request.Request(base + path, method=method, headers={'X-Pin': pin})
        return urllib.request.urlopen(r, timeout=20)

    try:
        # текст Whisper до 1.2.17 різався на 80-му байті — буває обрізана літера
        items = json.loads(req('/api/fw').read().decode('utf-8', 'replace')).get('items', [])
    except urllib.error.HTTPError as e:
        sys.exit(f'нода відповіла {e.code}' + (' — PIN не підійшов або вхід заблоковано' if e.code == 401 else ''))
    if not items:
        print('на ноді записів немає')
        return
    rows, saved = [], 0
    for it in items:
        n = it['n']
        try:
            data = req(f'/api/fw/wav?n={n}').read()
        except urllib.error.HTTPError as e:
            print(f'  №{n}: {e.code}, пропущено', file=sys.stderr)
            continue
        except Exception as e:   # нода обірвала відповідь посередині (1.2.18) — спробуємо наступного разу
            print(f'  №{n}: {e.__class__.__name__}, пропущено', file=sys.stderr)
            continue
        if len(data) <= 44 or data[:4] != b'RIFF' or len(data) != 8 + int.from_bytes(data[4:8], 'little'):
            print(f'  №{n}: не WAV або неповний, пропущено', file=sys.stderr)
            continue
        name = base_name(n, it.get('when', ''))
        tmp = os.path.join(out, name + '.part')
        with open(tmp, 'wb') as f:
            f.write(data)
        os.replace(tmp, os.path.join(out, name + '.wav'))
        line = f"{n}|{it.get('when', '')}|{it.get('p', 0):.3f}|{it.get('why', '')}|{it.get('text', '')}"
        rows.append((name, line))
        saved += 1
        print('  ', name, '·', line)
        if clear:
            try:
                req(f'/api/fw/del?n={n}', 'POST').read()
            except urllib.error.HTTPError as e:
                print(f'  №{n}: не видалено ({e.code})', file=sys.stderr)
        time.sleep(0.2)   # нода невелика — по одному запиту
    write_index(rows)
    print(f'збережено {saved} з {len(items)} записів у {out}')


def fetch_serial(port):
    import serial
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
        return

    send('fw dump all')
    dump = read_until(('FW END ' + index[-1].split('|')[0]).encode(), 20 + 4 * len(index))

    names = {}
    for l in index:
        n, when = l.split('|')[:2]
        names[int(n)] = base_name(n, when)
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

    write_index([(names.get(int(l.split('|')[0]), '?'), l) for l in index])
    print(f'збережено {saved} з {len(index)} записів у {out}')
    for l in index:
        print('  ', l)

    if clear and saved == len(index):
        send('fw clear')
        print(read_until('FW записи видалено'.encode(), 5).strip().splitlines()[-1])
    p.close()


if http:
    fetch_http(http)
else:
    fetch_serial(next((a for a in args if not a.startswith('--') and a != out), 'COM6'))
