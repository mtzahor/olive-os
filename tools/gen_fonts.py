#!/usr/bin/env python3
"""
Generate high-quality 8-bit anti-aliased glyph atlases from macOS system fonts
using Homebrew libfreetype via ctypes, outputting pure freestanding C headers
so `make` stays zero-dependency on every platform.
"""
import ctypes
import ctypes.util
import os
import sys

FT_LOAD_RENDER = 1 << 2
FT_LOAD_TARGET_LIGHT = 1 << 16  # cleaner vertical/horizontal hinting on LCD/FB
FT_RENDER_MODE_NORMAL = 0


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


class FT_SizeRec(ctypes.Structure):
    _fields_ = [
        ("face", ctypes.c_void_p),
        ("generic_data", ctypes.c_void_p),
        ("generic_finalizer", ctypes.c_void_p),
        ("metrics", FT_Size_Metrics),
    ]


class FT_GlyphSlotRec(ctypes.Structure):
    _fields_ = [
        ("library", ctypes.c_void_p),
        ("face", ctypes.c_void_p),
        ("next", ctypes.c_void_p),
        ("glyph_index", ctypes.c_uint),
        ("generic_data", ctypes.c_void_p),
        ("generic_finalizer", ctypes.c_void_p),
        ("metrics_width", ctypes.c_long),
        ("metrics_height", ctypes.c_long),
        ("metrics_horiBearingX", ctypes.c_long),
        ("metrics_horiBearingY", ctypes.c_long),
        ("metrics_horiAdvance", ctypes.c_long),
        ("metrics_vertBearingX", ctypes.c_long),
        ("metrics_vertBearingY", ctypes.c_long),
        ("metrics_vertAdvance", ctypes.c_long),
        ("linearHoriAdvance", ctypes.c_long),
        ("linearVertAdvance", ctypes.c_long),
        ("advance", FT_Vector),
        ("format", ctypes.c_uint),
        ("bitmap", FT_Bitmap),
        ("bitmap_left", ctypes.c_int),
        ("bitmap_top", ctypes.c_int),
    ]


class FT_FaceRec(ctypes.Structure):
    _fields_ = [
        ("num_faces", ctypes.c_long),
        ("face_index", ctypes.c_long),
        ("face_flags", ctypes.c_long),
        ("style_flags", ctypes.c_long),
        ("num_glyphs", ctypes.c_long),
        ("family_name", ctypes.c_char_p),
        ("style_name", ctypes.c_char_p),
        ("num_fixed_sizes", ctypes.c_int),
        ("available_sizes", ctypes.c_void_p),
        ("num_charmaps", ctypes.c_int),
        ("charmaps", ctypes.c_void_p),
        ("generic_data", ctypes.c_void_p),
        ("generic_finalizer", ctypes.c_void_p),
        ("bbox_xMin", ctypes.c_long),
        ("bbox_yMin", ctypes.c_long),
        ("bbox_xMax", ctypes.c_long),
        ("bbox_yMax", ctypes.c_long),
        ("units_per_EM", ctypes.c_ushort),
        ("ascender", ctypes.c_short),
        ("descender", ctypes.c_short),
        ("height", ctypes.c_short),
        ("max_advance_width", ctypes.c_short),
        ("max_advance_height", ctypes.c_short),
        ("underline_position", ctypes.c_short),
        ("underline_thickness", ctypes.c_short),
        ("glyph", ctypes.POINTER(FT_GlyphSlotRec)),
        ("size", ctypes.POINTER(FT_SizeRec)),
    ]


def load_freetype():
    candidates = [
        "/opt/homebrew/opt/freetype/lib/libfreetype.dylib",
        "/usr/local/opt/freetype/lib/libfreetype.dylib",
        ctypes.util.find_library("freetype"),
    ]
    for path in candidates:
        if path and os.path.exists(path):
            return ctypes.CDLL(path)
    raise RuntimeError("Could not locate libfreetype")


def render_font(ft, lib, font_path, face_idx, pixel_h, var_weight=None):
    face = ctypes.POINTER(FT_FaceRec)()
    err = ft.FT_New_Face(lib, font_path.encode("utf-8"), face_idx, ctypes.byref(face))
    if err != 0:
        raise RuntimeError(f"FT_New_Face failed for {font_path}: {err}")

    # Optional variable font weight (for SFNS.ttf semibold/medium feel)
    if var_weight is not None and hasattr(ft, "FT_Set_Var_Design_Coordinates"):
        # Standard OpenType axes in SFNS.ttf: opsz, wdth, wght — try setting wght safely
        ft.FT_Get_MM_Var.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
        ft.FT_Get_MM_Var.restype = ctypes.c_int
        mm_ptr = ctypes.c_void_p()
        if ft.FT_Get_MM_Var(face, ctypes.byref(mm_ptr)) == 0 and mm_ptr.value:
            # FT_MM_Var: num_axis (uint), num_designs (uint), num_namedstyles (uint), axis ptr
            num_axis = ctypes.c_uint.from_address(mm_ptr.value).value
            axis_ptr = ctypes.c_void_p.from_address(mm_ptr.value + 16).value
            # FT_Var_Axis size on 64-bit: name(8), minimum(8), def(8), maximum(8), tag(8), strid(4)+pad(4) = 48
            coords = (ctypes.c_long * num_axis)()
            for a in range(num_axis):
                base = axis_ptr + a * 48
                mn = ctypes.c_long.from_address(base + 8).value
                df = ctypes.c_long.from_address(base + 16).value
                mx = ctypes.c_long.from_address(base + 24).value
                tag = ctypes.c_ulong.from_address(base + 32).value
                if tag == 0x77676874:  # 'wght'
                    val = int(var_weight * 65536)
                    coords[a] = max(mn, min(mx, val))
                elif tag == 0x6F70737A:  # 'opsz'
                    val = int(pixel_h * 65536)
                    coords[a] = max(mn, min(mx, val))
                else:
                    coords[a] = df
            ft.FT_Set_Var_Design_Coordinates(face, num_axis, coords)
            if hasattr(ft, "FT_Done_MM_Var"):
                ft.FT_Done_MM_Var(lib, mm_ptr)

    err = ft.FT_Set_Pixel_Sizes(face, 0, pixel_h)
    if err != 0:
        raise RuntimeError(f"FT_Set_Pixel_Sizes failed: {err}")

    sm = face.contents.size.contents.metrics
    ascent = (sm.ascender + 32) >> 6
    descent = (-sm.descender + 32) >> 6
    line_height = max(pixel_h + 2, (sm.height + 32) >> 6)

    alpha_data = bytearray()
    glyphs = []
    for cp in range(0x20, 0x7F):
        err = ft.FT_Load_Char(face, cp, FT_LOAD_RENDER | FT_LOAD_TARGET_LIGHT)
        if err != 0:
            glyphs.append((0, 0, 0, 0, 0, pixel_h // 2))
            continue
        slot = face.contents.glyph.contents
        bm = slot.bitmap
        w = int(bm.width)
        h = int(bm.rows)
        pitch = int(bm.pitch)
        offset = len(alpha_data)
        if w > 0 and h > 0 and bm.buffer:
            for row in range(h):
                row_off = row * abs(pitch)
                for col in range(w):
                    alpha_data.append(bm.buffer[row_off + col])
        adv = (slot.advance.x + 32) >> 6
        glyphs.append((offset, w, h, int(slot.bitmap_left), int(slot.bitmap_top), int(adv)))

    ft.FT_Done_Face(face)
    return {
        "ascent": ascent,
        "descent": descent,
        "line_height": line_height,
        "pixel_h": pixel_h,
        "alpha": bytes(alpha_data),
        "glyphs": glyphs,
    }


def write_header(out_path, fonts):
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    lines = [
        "#pragma once",
        "",
        "/* Auto-generated by tools/gen_fonts.py — do not edit by hand. */",
        "#include <olive/types.h>",
        "",
        "typedef struct {",
        "    u32 offset;",
        "    u8  w;",
        "    u8  h;",
        "    i8  bearing_x;",
        "    i8  bearing_y;",
        "    u8  advance;",
        "    u8  pad;",
        "} AaGlyph;",
        "",
        "typedef struct {",
        "    u8 ascent;",
        "    u8 descent;",
        "    u8 line_height;",
        "    u8 pixel_h;",
        "    const AaGlyph *glyphs; /* ASCII 0x20..0x7E (95 entries) */",
        "    const u8 *alpha;",
        "} AaFont;",
        "",
    ]
    for name, f in fonts:
        lines.append(f"static const u8 g_{name}_alpha[{len(f['alpha'])}] = {{")
        alpha = f["alpha"]
        for i in range(0, len(alpha), 24):
            chunk = ", ".join(str(b) for b in alpha[i : i + 24])
            lines.append(f"    {chunk},")
        lines.append("};")
        lines.append("")
        lines.append(f"static const AaGlyph g_{name}_glyphs[95] = {{")
        for idx, (off, w, h, bx, by, adv) in enumerate(f["glyphs"]):
            ch = chr(0x20 + idx)
            label = "bslash" if ch == "\\" else (ch if ch != "*" else "star")
            lines.append(
                f"    {{ {off:5d}, {w:2d}, {h:2d}, {bx:3d}, {by:3d}, {adv:2d}, 0 }}, /* '{label}' */"
            )
        lines.append("};")
        lines.append("")
        lines.append(f"static const AaFont g_font_{name} = {{")
        lines.append(f"    .ascent = {f['ascent']},")
        lines.append(f"    .descent = {f['descent']},")
        lines.append(f"    .line_height = {f['line_height']},")
        lines.append(f"    .pixel_h = {f['pixel_h']},")
        lines.append(f"    .glyphs = g_{name}_glyphs,")
        lines.append(f"    .alpha = g_{name}_alpha,")
        lines.append("};")
        lines.append("")

    with open(out_path, "w", encoding="utf-8") as fp:
        fp.write("\n".join(lines))


def main():
    ft = load_freetype()
    ft.FT_Init_FreeType.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
    ft.FT_Done_FreeType.argtypes = [ctypes.c_void_p]
    ft.FT_New_Face.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_long, ctypes.POINTER(ctypes.POINTER(FT_FaceRec))]
    ft.FT_Done_Face.argtypes = [ctypes.POINTER(FT_FaceRec)]
    ft.FT_Set_Pixel_Sizes.argtypes = [ctypes.POINTER(FT_FaceRec), ctypes.c_uint, ctypes.c_uint]
    ft.FT_Load_Char.argtypes = [ctypes.POINTER(FT_FaceRec), ctypes.c_ulong, ctypes.c_int]

    lib = ctypes.c_void_p()
    if ft.FT_Init_FreeType(ctypes.byref(lib)) != 0:
        raise RuntimeError("FT_Init_FreeType failed")

    ui_path = "/System/Library/Fonts/SFNS.ttf"
    mono_path = "/System/Library/Fonts/SFNSMono.ttf"
    if not os.path.exists(ui_path):
        ui_path = "/System/Library/Fonts/HelveticaNeue.ttc"
    if not os.path.exists(mono_path):
        mono_path = "/System/Library/Fonts/Menlo.ttc"

    fonts = [
        ("ui12",   render_font(ft, lib, ui_path,   0, 12, var_weight=500)),
        ("ui14",   render_font(ft, lib, ui_path,   0, 14, var_weight=480)),
        ("ui15b",  render_font(ft, lib, ui_path,   0, 14, var_weight=650)),
        ("ui17",   render_font(ft, lib, ui_path,   0, 17, var_weight=620)),
        ("ui28",   render_font(ft, lib, ui_path,   0, 30, var_weight=520)),
        ("mono13", render_font(ft, lib, mono_path, 0, 13, var_weight=450)),
    ]

    out = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "user", "gui", "fonts_aa.h")
    write_header(out, fonts)
    ft.FT_Done_FreeType(lib)

    total_bytes = sum(len(f["alpha"]) for _, f in fonts)
    print(f"Generated {out} ({len(fonts)} fonts, {total_bytes} alpha bytes)")
    for name, f in fonts:
        print(f"  {name:6s}: h={f['pixel_h']:2d} asc={f['ascent']:2d} desc={f['descent']:2d} lh={f['line_height']:2d} alpha={len(f['alpha'])}B")


if __name__ == "__main__":
    main()
