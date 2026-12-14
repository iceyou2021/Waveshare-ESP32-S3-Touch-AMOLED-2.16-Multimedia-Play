"""Build compact LVGL UI and chat fonts from the OFL Noto Sans SC font."""
import argparse
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont
import shutil

parser = argparse.ArgumentParser()
# Regenerating one face at a time keeps the diff honest when only a page's
# wording changed: each file carries its whole glyph set, so rebuilding all of
# them rewrites megabytes to add a handful of characters.
parser.add_argument('--only', help='comma separated face names, e.g. 12,16,20')
args = parser.parse_args()

root = Path(__file__).resolve().parents[1]
source = root / 'external/fonts/NotoSansSC[wght].ttf'
output = root / 'firmware/main/fonts'
output.mkdir(exist_ok=True)
characters = set(map(chr, range(32,127)))
for path in (root / 'firmware/main').glob('*.[ch]'):
    characters.update(c for c in path.read_text(encoding='utf-8')
                      if 127 < ord(c) <= 0xffff and not 0xe000 <= ord(c) <= 0xf8ff)
sizes = (12, 16, 20, 24, 28)
ui_codes = set(map(ord, characters))
chat_codes = (ui_codes | set(range(0x4E00, 0xA000)) | set(range(0x3000, 0x3040)) |
              set(range(0xFF01, 0xFF61)) | set(range(0xA0, 0x180)))
fonts = [(str(size), size, 4, ui_codes) for size in sizes]
fonts.append(("chat", 18, 2, chat_codes))
fonts.extend((f"reader_{size}", size, 2, chat_codes) for size in (22, 26))
fonts.append(("weather", 40, 4, set(map(ord, "0123456789-°"))))
# The clock face only needs digits and a colon. Subsetting keeps the 120 px
# glyphs from dragging every Chinese character along at that size.
fonts.append(("clock", 120, 4, set(map(ord, "0123456789:"))))
# The charging ring shows a three digit percentage in the middle.
fonts.append(("charge", 64, 4, set(map(ord, "0123456789%"))))

# Symbol companions generated with lv_font_conv. Each UI size has one, and the
# UI face falls back to it before Montserrat, so a glyph the subset missed costs
# one lookup instead of an empty box.
SYMBOL_SIZES = (12, 16, 20, 22, 24, 26, 28)
# Hand-set line height and baseline. PIL's ascent+descent is tighter than the
# layout the rest of the UI was built against, and changing these moves every
# label on every page.
METRICS = {12: (18, 4), 16: (24, 5), 20: (30, 6), 24: (35, 7), 28: (42, 9),
           "chat": (27, 6), "reader_22": (33, 7), "reader_26": (39, 8),
           "weather": (59, 12), "clock": (175, 35), "charge": (94, 19)}

wanted = set(args.only.split(',')) if args.only else None
for name, size, bpp, codepoints in fonts:
    if wanted and name not in wanted:
        continue
    codes = sorted(codepoints)
    font = ImageFont.truetype(str(source), size)
    if font.get_variation_axes():
        font.set_variation_by_axes([400 if size <= 16 or name == "chat" or name.startswith("reader_") else 500])
    ascent, descent = font.getmetrics()
    line_height, base_line = METRICS.get(name, (ascent + descent, descent))
    bitmap = bytearray()
    glyphs = ['{0}']
    for code in codes:
        char = chr(code)
        x0,y0,x1,y1 = font.getbbox(char, anchor='ls')
        w,h = x1-x0,y1-y0
        index = len(bitmap)
        if w and h:
            mask = Image.new('L',(w,h))
            ImageDraw.Draw(mask).text((-x0,-y0), char, font=font, fill=255, anchor='ls')
            levels = (1 << bpp) - 1
            group = 8 // bpp
            pixels = [(v * levels + 127) // 255 for v in mask.tobytes()]
            pixels.extend([0] * (-len(pixels) % group))
            for i in range(0, len(pixels), group):
                value = 0
                for pixel in pixels[i:i+group]:
                    value = (value << bpp) | pixel
                bitmap.append(value)
        glyphs.append(f'{{.bitmap_index={index},.adv_w={round(font.getlength(char)*16)},.box_w={w},.box_h={h},.ofs_x={x0},.ofs_y={-y1}}}')
    chunks = [','.join(f'0x{x:02x}' for x in bitmap[i:i+20]) for i in range(0,len(bitmap),20)]
    text = '#include "lvgl.h"\n'
    if name.isdigit():
        text += f'LV_FONT_DECLARE(ui_font_sym_{name});\n'
    text += '// Noto Sans SC subset. See fonts/OFL.txt.\n'
    text += 'static const uint8_t bitmap[]={\n' + ',\n'.join(chunks) + '\n};\n'
    text += 'static const lv_font_fmt_txt_glyph_dsc_t glyphs[]={\n'+',\n'.join(glyphs)+'\n};\n'
    text += 'static const uint16_t unicode_map[]={'+','.join(str(c-32) for c in codes)+'};\n'
    text += f'static const lv_font_fmt_txt_cmap_t cmaps[]={{ {{.range_start=32,.range_length={codes[-1]-31},.glyph_id_start=1,.unicode_list=unicode_map,.list_length={len(codes)},.type=LV_FONT_FMT_TXT_CMAP_SPARSE_TINY}} }};\n'
    text += f'static const lv_font_fmt_txt_dsc_t descriptor={{.glyph_bitmap=bitmap,.glyph_dsc=glyphs,.cmaps=cmaps,.cmap_num=1,.bpp={bpp},.stride=0}};\n'
    if name.isdigit():
        fallback = f'&ui_font_sym_{name}'
    else:
        fallback = f'&lv_font_montserrat_{size if name == str(size) else 16}'
    text += f'const lv_font_t ui_font_{name}={{.get_glyph_dsc=lv_font_get_glyph_dsc_fmt_txt,.get_glyph_bitmap=lv_font_get_bitmap_fmt_txt,.line_height={line_height},.base_line={base_line},.dsc=&descriptor,.fallback={fallback}}};\n'
    (output/f'ui_font_{name}.c').write_text(text,encoding='utf-8')
    print(name, 'glyphs',len(codes),'bitmap_bytes',len(bitmap))
names = [name for name, *_ in fonts] + [f'sym_{s}' for s in SYMBOL_SIZES]
(root/'firmware/main/ui_fonts.h').write_text('#pragma once\n#include "lvgl.h"\n'+''.join(f'LV_FONT_DECLARE(ui_font_{name});\n' for name in names),encoding='utf-8')
shutil.copy2(root/'external/fonts/OFL.txt',output/'OFL.txt')
