# SPDX-FileCopyrightText: 2026 Kirill Zakharenkov, Mykhailo Virych
# SPDX-License-Identifier: GPL-3.0-or-later
# Короткий підсумок JSON-звіту DRC: лічильники, усі помилки й нерозведені з'єднання.
#   python drc_summary.py drc.json
import collections
import json
import sys

d = json.load(open(sys.argv[1], encoding='utf-8'))
c = collections.Counter((x['severity'], x['type']) for x in d['violations'])
print(c.most_common(), 'unconnected', len(d['unconnected_items']))
for x in d['violations']:
    if x['severity'] == 'error':
        print(x['type'], x['description'][:80],
              ' | '.join(i['description'][:50] + ' @(%.1f,%.1f)' % (i['pos']['x'], i['pos']['y']) for i in x['items']))
for u in d['unconnected_items']:
    print(' U', ' | '.join(i['description'][:60] + ' @(%.1f,%.1f)' % (i['pos']['x'], i['pos']['y']) for i in u['items']))
