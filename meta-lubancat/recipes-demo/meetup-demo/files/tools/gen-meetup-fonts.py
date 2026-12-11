#!/usr/bin/env python3
"""Pre-render anti-aliased ASCII + minimal CJK glyph bitmaps into meetup-fonts.h.

Uses host libfreetype.so.6 via ctypes so no extra Python packages are needed.
"""

import ctypes
import os
import sys
from pathlib import Path

LATIN_SANS = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"
LATIN_MONO = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf"
CJK_FONT = "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc"

CJK_CHARS = (
    "校验固件签名写入目标分区切换启动槽位准备重启上线"
    "正在升级失败自动回退待机成功完成已就绪错误请重试"
    "加载数据中本地下载当前版本隧道在线断开温度运行时长秒"
    "后返回画面态正从检查包"
)

ASCII_CHARS = "".join(chr(c) for c in range(0x20, 0x7F))
COMMON_SYMBOLS = "·°"


class FT_Vector(ctypes.Structure):
    _fields_ = [("x", ctypes.c_long), ("y", ctypes.c_long)]


class FT_Bitmap(ctypes.Structure):
    _fields_ = [
        ("rows", ctypes.c_uint),
        ("width", ctypes.c_uint),
        ("pitch", ctypes.c_int),
        ("buffer", ctypes.POINTER(ctypes.c_ubyte)),
        ("num_grays", ctypes.c_ushort),
        ("pixel_mode", ctypes.c_ubyte),
        ("palette_mode", ctypes.c_ubyte),
        ("palette", ctypes.c_void_p),
    ]


class FT_Size_Metrics(ctypes.Structure):
    _fields_ = [
        ("x_ppem", ctypes.c_ushort),
        ("y_ppem", ctypes.c_ushort),
        ("x_scale", ctypes.c_long),
        ("y_scale", ctypes.c_long),
        ("ascender", ctypes.c_long),
        ("descender", ctypes.c_long),
        ("height", ctypes.c_long),
        ("max_advance", ctypes.c_long),
    ]


class FreeTypeHelper:
    def __init__(self):
        self.ft = ctypes.CDLL("libfreetype.so.6")
        self.lib = ctypes.c_void_p()
        if self.ft.FT_Init_FreeType(ctypes.byref(self.lib)) != 0:
            raise RuntimeError("FT_Init_FreeType failed")

    def open_face(self, path: str, pixel_size: int):
        if not os.path.exists(path):
            raise FileNotFoundError(f"Font file missing: {path}")
        face = ctypes.c_void_p()
        if self.ft.FT_New_Face(self.lib, path.encode("utf-8"), 0, ctypes.byref(face)) != 0:
            raise RuntimeError(f"FT_New_Face failed for {path}")
        if self.ft.FT_Set_Pixel_Sizes(face, 0, pixel_size) != 0:
            raise RuntimeError(f"FT_Set_Pixel_Sizes failed for {path} @ {pixel_size}")
        return face

    def size_metrics(self, face) -> tuple[int, int, int]:
        # Offsets verified on aarch64 libfreetype6: FT_FaceRec.size=160, FT_SizeRec.metrics=24
        size_ptr = ctypes.c_void_p.from_address(face.value + 160).value
        metrics = FT_Size_Metrics.from_address(size_ptr + 24)
        ascent = metrics.ascender >> 6
        descent = -(metrics.descender >> 6)
        height = metrics.height >> 6
        return ascent, descent, height

    def render_char(self, face, ch: str):
        cp = ord(ch)
        idx = self.ft.FT_Get_Char_Index(face, cp)
        if idx == 0:
            return None
        # FT_LOAD_RENDER = 4, FT_LOAD_TARGET_NORMAL = 0
        if self.ft.FT_Load_Glyph(face, idx, 4) != 0:
            raise RuntimeError(f"FT_Load_Glyph failed for U+{cp:04X}")
        # Offsets verified on aarch64 libfreetype6:
        # FT_FaceRec.glyph=152; FT_GlyphSlotRec: advance=128, bitmap=152, bitmap_left=192, bitmap_top=196
        slot_ptr = ctypes.c_void_p.from_address(face.value + 152).value
        adv = FT_Vector.from_address(slot_ptr + 128)
        bmp = FT_Bitmap.from_address(slot_ptr + 152)
        left = ctypes.c_int.from_address(slot_ptr + 192).value
        top = ctypes.c_int.from_address(slot_ptr + 196).value

        w = int(bmp.width)
        h = int(bmp.rows)
        pitch = int(bmp.pitch)
        data = bytearray()
        if w > 0 and h > 0:
            if bmp.pixel_mode != 2:  # FT_PIXEL_MODE_GRAY
                raise RuntimeError(f"Unexpected pixel_mode={bmp.pixel_mode} for U+{cp:04X}")
            for y in range(h):
                row_off = y * pitch
                for x in range(w):
                    data.append(bmp.buffer[row_off + x])

        return {
            "cp": cp,
            "left": left,
            "top": top,
            "width": w,
            "height": h,
            "advance": int(round(adv.x / 64.0)),
            "bitmap": bytes(data),
        }


def build_font_spec(helper: FreeTypeHelper, name: str, px: int, primary_path: str, fallback_path: str | None, chars: str):
    primary = helper.open_face(primary_path, px)
    fallback = helper.open_face(fallback_path, px) if fallback_path else None
    ascent, descent, line_h = helper.size_metrics(primary)

    seen = set()
    glyphs = []
    for ch in chars:
        cp = ord(ch)
        if cp in seen:
            continue
        seen.add(cp)
        g = helper.render_char(primary, ch)
        if g is None and fallback is not None:
            g = helper.render_char(fallback, ch)
        if g is None:
            raise RuntimeError(f"Glyph U+{cp:04X} ({ch}) missing in {name}")
        glyphs.append(g)

    glyphs.sort(key=lambda item: item["cp"])
    return {
        "name": name,
        "px": px,
        "ascent": ascent,
        "descent": descent,
        "line_height": line_h,
        "glyphs": glyphs,
    }


def emit_header(fonts: list[dict], out_path: Path):
    lines = [
        "/* Auto-generated by tools/gen-meetup-fonts.py. DO NOT EDIT BY HAND. */",
        "#ifndef MEETUP_FONTS_H",
        "#define MEETUP_FONTS_H",
        "",
        "#include <stdint.h>",
        "",
        "typedef struct {",
        "    uint32_t codepoint;",
        "    int16_t left;",
        "    int16_t top;",
        "    uint16_t width;",
        "    uint16_t height;",
        "    int16_t advance;",
        "    uint32_t offset;",
        "} MeetupGlyph;",
        "",
        "typedef struct {",
        "    int16_t pixel_height;",
        "    int16_t ascent;",
        "    int16_t descent;",
        "    int16_t line_height;",
        "    uint32_t glyph_count;",
        "    const MeetupGlyph *glyphs;",
        "    const uint8_t *bitmap_data;",
        "} MeetupFont;",
        "",
    ]

    total_bytes = 0
    for font in fonts:
        name = font["name"]
        blob = bytearray()
        lines.append(f"static const MeetupGlyph {name}_glyphs[] = {{")
        for g in font["glyphs"]:
            off = len(blob)
            blob.extend(g["bitmap"])
            lines.append(
                f"    {{ 0x{g['cp']:04X}u, {g['left']}, {g['top']}, {g['width']}u, {g['height']}u, {g['advance']}, {off}u }},"
            )
        lines.append("};")
        lines.append("")

        if len(blob) == 0:
            blob.append(0)
        total_bytes += len(blob)
        lines.append(f"static const uint8_t {name}_bitmap[{len(blob)}] = {{")
        for i in range(0, len(blob), 16):
            chunk = ", ".join(f"0x{b:02x}" for b in blob[i : i + 16])
            lines.append(f"    {chunk},")
        lines.append("};")
        lines.append("")
        lines.append(f"static const MeetupFont {name} = {{")
        lines.append(
            f"    {font['px']}, {font['ascent']}, {font['descent']}, {font['line_height']}, "
            f"{len(font['glyphs'])}u, {name}_glyphs, {name}_bitmap"
        )
        lines.append("};")
        lines.append("")

    lines.append("#endif /* MEETUP_FONTS_H */")
    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"Generated {out_path} ({total_bytes} bitmap bytes across {len(fonts)} fonts)")


def main():
    out_path = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent / "meetup-fonts.h"
    helper = FreeTypeHelper()
    fonts = [
        build_font_spec(helper, "FONT_XL", 104, LATIN_SANS, None, ASCII_CHARS + "·"),
        build_font_spec(helper, "FONT_LG", 40, LATIN_SANS, None, ASCII_CHARS + "·"),
        build_font_spec(helper, "FONT_MD", 28, LATIN_SANS, CJK_FONT, ASCII_CHARS + COMMON_SYMBOLS + CJK_CHARS),
        build_font_spec(helper, "FONT_SM", 22, LATIN_MONO, CJK_FONT, ASCII_CHARS + COMMON_SYMBOLS + CJK_CHARS),
    ]
    emit_header(fonts, out_path)


if __name__ == "__main__":
    main()
