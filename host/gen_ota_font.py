#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
gen_ota_font.py — 从系统字体生成 OTA 进度页用的 1-bit 字模（C 头文件）

输出 firmware/main/ota_font.h：
  - 按字号分组（TITLE/LABEL/SMALL/BIG）
  - 每个字符: codepoint, 宽(advance), 高(行高), 1bpp 位图 (MSB 在左)

运行: host/.venv/bin/python host/gen_ota_font.py
"""
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

FONT = "/System/Library/Fonts/Hiragino Sans GB.ttc"
OUT = Path(__file__).resolve().parent.parent / "firmware" / "main" / "ota_font.h"

# (名字, 字号, ttc index, 字符集)
FONTS = [
    ("TITLE", 46, 2, "固件升级"),
    ("LABEL", 34, 2,
     "正在接收固件写入完成校验升级重启失败请勿断电，。自动后请稍候完整性或重新上传即将设备成功试"),
    ("SMALL", 22, 0,
     "0123456789,./% 字节已接收校验固件完整性请稍候成功设备即将重试上传或"),
    ("BIG", 130, 2, "0123456789%!"),
]


def main():
    out = ["/* 自动生成：host/gen_ota_font.py — 不要手改 */",
           "#ifndef OTA_FONT_H", "#define OTA_FONT_H", "",
           "#include <stdint.h>", "",
           "typedef struct {",
           "    uint32_t cp;",
           "    uint16_t w;",       # advance / bitmap width
           "    uint16_t h;",       # line height
           "    const uint8_t *bits; /* w*h bits, row-major, MSB first */",
           "} ota_glyph_t;", "",
           "typedef struct {",
           "    const ota_glyph_t *glyphs;",
           "    int count;",
           "    int line_h;",
           "} ota_font_t;", ""]

    font_meta = []

    for name, size, idx, chars in FONTS:
        f = ImageFont.truetype(FONT, size, index=idx)
        ascent, descent = f.getmetrics()
        line_h = ascent + descent
        glyph_defs = []
        for ch in dict.fromkeys(chars):
            adv = max(1, int(round(f.getlength(ch))))
            if adv > size * 1.2:
                adv = int(size * 1.1)
            mask = Image.new("L", (adv, line_h), 0)
            d = ImageDraw.Draw(mask)
            d.text((0, ascent), ch, font=f, fill=255, anchor="ls")
            mask = mask.point(lambda v: 255 if v >= 96 else 0)
            bits = bytearray((adv * line_h + 7) // 8)
            px = mask.load()
            for y in range(line_h):
                for x in range(adv):
                    if px[x, y] >= 128:
                        i = y * adv + x
                        bits[i >> 3] |= 1 << (7 - (i & 7))
            arr_name = "g_%s_%d" % (name.lower(), ord(ch))
            glyph_defs.append((ch, adv, line_h, bytes(bits), arr_name))

        # dump arrays
        for ch, adv, lh, bits, arr_name in glyph_defs:
            out.append("static const uint8_t %s[] = {" % arr_name)
            for i in range(0, len(bits), 16):
                out.append("    " + ", ".join("0x%02x" % b for b in bits[i:i + 16]) + ",")
            out.append("};")

        out.append("static const ota_glyph_t g_%s[] = {" % name.lower())
        for ch, adv, lh, bits, arr_name in glyph_defs:
            out.append("    { 0x%X, %d, %d, %s }," % (ord(ch), adv, lh, arr_name))
        out.append("};")
        out.append("static const ota_font_t OTA_FONT_%s = { g_%s, %d, %d };"
                   % (name, name.lower(), len(glyph_defs), line_h))
        out.append("")
        font_meta.append((name, size, len(glyph_defs), line_h))

    out.append("#endif /* OTA_FONT_H */")
    OUT.write_text("\n".join(out) + "\n")
    print("written", OUT, OUT.stat().st_size, "bytes")
    for m in font_meta:
        print("  ", m)


if __name__ == "__main__":
    main()
