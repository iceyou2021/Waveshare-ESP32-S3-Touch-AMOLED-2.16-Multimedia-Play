"""Fail fast when a UI string uses a character the subset fonts do not carry.

`make_ui_fonts.py` builds the UI fonts from the characters that appear in
`firmware/main/*.[ch]`. Adding a label after the last font build therefore shows
up on the glass as an empty box, which is easy to miss in a screenshot review and
impossible to notice from the build log. Run this after touching any user facing
text, or before packaging a release.

    python tools/check_ui_fonts.py
"""
import re
from pathlib import Path

root = Path(__file__).resolve().parents[1]
fonts = root / 'firmware/main/fonts'
# Every screen uses one of the size specific UI fonts; the chat view falls back to
# its own larger subset, so both must carry the same characters.
checked = ['ui_font_12.c', 'ui_font_16.c', 'ui_font_20.c', 'ui_font_24.c',
           'ui_font_28.c', 'ui_font_chat.c', 'ui_font_reader_22.c', 'ui_font_reader_26.c']


def codepoints(path):
    match = re.search(r'unicode_map\[\]=\{([^}]*)\}', path.read_text(encoding='utf-8'))
    return {int(value) + 32 for value in match.group(1).split(',')}


wanted = set()
for source in (root / 'firmware/main').glob('*.[ch]'):
    wanted.update(ord(c) for c in source.read_text(encoding='utf-8')
                  if 127 < ord(c) <= 0xffff and not 0xe000 <= ord(c) <= 0xf8ff)

failed = False
for name in checked:
    path = fonts / name
    if not path.exists():
        print(f'{name}: missing, run tools/make_ui_fonts.py')
        failed = True
        continue
    absent = sorted(wanted - codepoints(path))
    if absent:
        failed = True
        print(f'{name}: {len(absent)} characters absent: {"".join(chr(c) for c in absent)}')
    else:
        print(f'{name}: ok ({len(wanted)} characters)')

if failed:
    raise SystemExit('UI fonts are stale; run python tools/make_ui_fonts.py')
