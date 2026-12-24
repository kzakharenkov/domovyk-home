#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Kirill Zakharenkov, Mykhailo Virych
"""Перевірка характеру Клавдії (1.2.20) на ПК, до прошивки: ті самі інструкції, що в main/assistant.c,
той самий стан будинку (вивід консольної команди `ctrl` ноди), та сама модель Groq.

  python tools/style_try.py ctrl.txt [фраза ...]

Ключ Groq — зі змінної оточення GROQ_API_KEY (у скрипт і в чат не вписувати). Для кожної фрази — три
відповіді: звичайна, з гумором, турботлива (на ноді характер додається не щоразу, тут — завжди)."""
import json
import os
import re
import sys
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, '..', 'main', 'assistant.c')
URL = 'https://api.groq.com/openai/v1/chat/completions'
MODEL = 'openai/gpt-oss-120b'

PHRASES = [
    'Котра година?',
    'Яка температура надворі?',
    'Яка погода буде завтра?',
    'Скільки заряду в батареї інвертора?',
    'Як справи?',
    'Яка температура в залі?',
    'Пожартуй',
]


def literal(src, name):
    """Склеєний текст C-рядка `static const char *name = "…" "…";`."""
    m = re.search(r'static const char \*' + name + r'\s*=\s*((?:\s*"(?:[^"\\]|\\.)*")+)\s*;', src)
    if not m:
        raise SystemExit(f'немає {name} у assistant.c')
    parts = re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1))
    esc = {'n': '\n', 't': '\t', '"': '"', '\\': '\\'}
    return re.sub(r'\\(.)', lambda m: esc.get(m.group(1), m.group(1)), ''.join(parts))


def ctrl_parts(path):
    txt = open(path, encoding='utf-8', errors='replace').read()
    a = txt.split('--- застосунки', 1)[1]
    apps, state = a.split('--- стан', 1)
    state = state.split('voice>', 1)[0]
    return apps.strip('\r\n') + '\n', state.strip('\r\n') + '\n'


def ask(key, rules, apps, state, phrase):
    body = {
        'model': MODEL,
        'messages': [
            {'role': 'system', 'content': f'{rules}Застосунки:\n{apps}'},
            {'role': 'user', 'content': f'Стан:\n{state}\nФраза: «{phrase}»'},
        ],
        'response_format': {'type': 'json_object'},
        'temperature': 0,
        'max_completion_tokens': 2000,
        'reasoning_effort': 'low',
        'include_reasoning': False,
    }
    req = urllib.request.Request(URL, json.dumps(body).encode(), {
        'Authorization': 'Bearer ' + key, 'Content-Type': 'application/json', 'User-Agent': 'style-try'})
    with urllib.request.urlopen(req, timeout=60) as r:
        out = json.loads(r.read())
    try:
        return json.loads(out['choices'][0]['message']['content']).get('reply', '')
    except (KeyError, ValueError):
        return out['choices'][0]['message'].get('content', '')


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    key = os.environ.get('GROQ_API_KEY', '')
    if not key:
        raise SystemExit('немає GROQ_API_KEY')
    src = open(SRC, encoding='utf-8').read()
    core, hook = literal(src, 'kCore'), literal(src, 'kMemoHook')
    styles = [('звичайна', ''), ('гумор', literal(src, 'kStyleHumor')), ('турботлива', literal(src, 'kStyleCare'))]
    apps, state = ctrl_parts(sys.argv[1])
    for phrase in sys.argv[2:] or PHRASES:
        print(f'\n«{phrase}»')
        for name, st in styles:
            try:
                print(f'  {name:>10}: {ask(key, core + hook + st, apps, state, phrase)}')
            except Exception as e:
                print(f'  {name:>10}: помилка {e}')


if __name__ == '__main__':
    main()
