#!/usr/bin/env python3
"""The game's default settings.txt (source_game/main.cpp's kDefaultSettings, which the game writes when
there is none), as a file: the release zip's sms/settings.txt, so it never drifts from the game's own.
    python3 scripts/cia/default_settings.py <output>"""
import os
import re
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
lines = open(os.path.join(ROOT, 'source_game', 'main.cpp'), encoding='utf-8').read().split('\n')
start = next(i for i, l in enumerate(lines) if l.startswith('static const char kDefaultSettings[]'))
text = []
for l in lines[start + 1:]:
    if not l.strip().startswith('"'):
        break
    for m in re.finditer(r'"((?:[^"\\]|\\.)*)"', l):  # the C string's pieces, escapes undone
        text.append(m.group(1).encode('utf-8').decode('unicode_escape'))
if not text:
    sys.exit('error: kDefaultSettings not found in source_game/main.cpp')
with open(sys.argv[1], 'w', encoding='utf-8', newline='\n') as f:
    f.write(''.join(text))
