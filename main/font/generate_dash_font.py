"""Generate dash_font.c using Pillow, LVGL's OFL-licensed upstream OTF and OFL.txt.

After ESP-IDF has resolved the project's dependencies, run from the project root:
    python -I main/font/generate_dash_font.py

The checked-in font was rasterized with Pillow 12.3.0 and FreeType 2.14.3.
Use --otf to override the dependency location. Additional positional paths supply
UTF-8 UI text. Characters in the firmware's C and H files are included automatically.
"""

import argparse
import filecmp
import hashlib
import json
from pathlib import Path
from tempfile import NamedTemporaryFile

from PIL import Image, ImageFont


MAIN = Path(__file__).resolve().parents[1]
SOURCE_SHA256 = "1ee89e1669362dee13851129c0a8a791a87521eb4148e5efbf5d26596738e25b"
SYMBOLS = (
    "\u00a0¥°±·×÷‰℃–—‘’“”•…‹›←↑→↓↔↕−≤≥⌘─═△▲▽▼◀▶◆◇○◎●□■★☆✓"
    "　、。〈〉《》「」『』【】〔〕〜￥〇"
)


def gb2312_rows(first, last):
    return set("".join(bytes((row, col)).decode("gb2312", errors="ignore")
                       for row in range(first, last + 1) for col in range(0xa1, 0xff)))


def array_values(out, name, ctype, values, width):
    out.write(f"static const {ctype} {name}[] = {{\n")
    for index in range(0, len(values), width):
        out.write("    " + ", ".join(values[index:index + width]) + ",\n")
    out.write("};\n\n")


def write_table(out, name, chars, face, missing_mask):
    """Write a native, uncompressed LVGL font table with 20-bit bitmap offsets."""
    ordered = sorted(chars)
    data = bytearray()
    descriptors = ["{0}"]  # LVGL reserves glyph ID zero for a missing glyph.
    ascent = descent = 0
    for char in ordered:
        mask, (x, y) = face.getmask2(char, mode="L", anchor="ls")
        pixels = bytes(mask)
        if (mask.size, pixels) == missing_mask:
            raise ValueError(f"Upstream font lacks {char!r} U+{ord(char):04X}")
        width = height = 0
        offset = len(data)
        # Quantize before trimming so offsets and bounds describe visible pixels.
        image = Image.frombytes("L", mask.size, pixels).point(lambda v: (v * 15 + 127) // 255)
        bounds = image.getbbox()
        if bounds:
            image = image.crop(bounds)
            width, height = image.size
            x += bounds[0]
            y += bounds[1]
            ascent = max(ascent, -y)
            descent = max(descent, y + height)
            nibbles = image.tobytes() + b"\0"
            data.extend((nibbles[i] << 4) | nibbles[i + 1] for i in range(0, width * height, 2))
        advance = round(16 * face.getlength(char))
        descriptors.append(f"{{{offset}, {advance}, {width}, {height}, {x}, {-y - height}}}")
    if len(data) >= 1 << 20:
        raise ValueError(f"{name} exceeds LVGL's default 20-bit bitmap offset limit")

    array_values(out, name + "_bitmap", "uint8_t", [f"0x{v:02x}" for v in data], 24)
    array_values(out, name + "_glyphs", "lv_font_fmt_txt_glyph_dsc_t", descriptors, 1)
    # All repertoire entries are in Unicode's Basic Multilingual Plane.
    start, last = ord(ordered[0]), ord(ordered[-1])
    if last - start >= 65535:
        raise ValueError("The requested characters need another LVGL cmap range")
    array_values(out, name + "_unicode", "uint16_t", [str(ord(c) - start) for c in ordered], 16)
    out.write(f"static const lv_font_fmt_txt_cmap_t {name}_map = {{\n"
              f"    .range_start = {start}, .range_length = {last - start + 1}, .glyph_id_start = 1,\n"
              f"    .unicode_list = {name}_unicode, .list_length = {len(ordered)},\n"
              "    .type = LV_FONT_FMT_TXT_CMAP_SPARSE_TINY,\n};\n\n"
              f"static const lv_font_fmt_txt_dsc_t {name}_data = {{\n"
              f"    .glyph_bitmap = {name}_bitmap, .glyph_dsc = {name}_glyphs, .cmaps = &{name}_map,\n"
              "    .cmap_num = 1, .bpp = 4, .bitmap_format = LV_FONT_FMT_TXT_PLAIN,\n};\n\n")
    return ascent, descent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    default_otf = MAIN.parent / "managed_components/lvgl__lvgl/scripts/built_in_font/SourceHanSansSC-Normal.otf"
    parser.add_argument("--otf", type=Path, default=default_otf)
    parser.add_argument("extra_text", type=Path, nargs="*")
    args = parser.parse_args()
    if hashlib.sha256(args.otf.read_bytes()).hexdigest() != SOURCE_SHA256:
        parser.error("Expected LVGL v9.4.0 scripts/built_in_font/SourceHanSansSC-Normal.otf (version 2.004)")
    face = ImageFont.truetype(str(args.otf), 20, layout_engine=ImageFont.Layout.BASIC)
    missing = face.getmask("\U0010ffff", "L")
    missing_mask = missing.size, bytes(missing)
    level1 = gb2312_rows(0xb0, 0xd7)
    level2 = gb2312_rows(0xd8, 0xf7)
    common = level1 | set(map(chr, range(32, 127))) | set(map(chr, range(0xff01, 0xff5f))) | set(SYMBOLS)
    output = MAIN / "dash_font.c"
    firmware = sorted(p for p in MAIN.rglob("*") if p.suffix in (".c", ".h") and p != output)
    for path in firmware + args.extra_text:
        common.update(c for c in path.read_text(encoding="utf-8-sig") if ord(c) > 127)
    common -= level2

    license_text = Path(__file__).with_name("OFL.txt").read_text(encoding="utf-8")
    # Replace the previous font only once every source glyph has been verified.
    staged = NamedTemporaryFile(mode="w", prefix="dash_font-", suffix=".tmp", dir=MAIN,
                                encoding="ascii", newline="\n", delete=False)
    temp = Path(staged.name)
    try:
        with staged as out:
            out.write("/* dash_font, 20 px. Generated by font/generate_dash_font.py.\n"
                      " * Derivative of Adobe Source Han Sans SC Normal 2.004, SIL OFL-1.1.\n"
                      " * Input: https://github.com/lvgl/lvgl/blob/v9.4.0/scripts/built_in_font/SourceHanSansSC-Normal.otf\n"
                      f" * SHA-256: {SOURCE_SHA256}\n"
                      f" * {len(common) + len(level2)} glyphs: printable ASCII, all 6763 GB2312 ideographs and UI symbols.\n"
                      " * Two linked LVGL tables keep bitmap offsets within the default 20-bit field.\n"
                      " */\n#include \"lvgl.h\"\n\n"
                      "/* Keep the copyright and full license with redistributed firmware images. */\n"
                      "static const char dash_font_license[] =\n")
            for line in license_text.splitlines(keepends=True):
                out.write("    " + json.dumps(line) + "\n")
            out.write("    ;\n\n")
            a1, d1 = write_table(out, "common", common, face, missing_mask)
            a2, d2 = write_table(out, "level2", level2, face, missing_mask)
            baseline = max(d1, d2)
            height = max(a1, a2) + baseline
            for name, data, attrs in [
                ("static const lv_font_t level2_font", "level2", ""),
                ("const lv_font_t dash_font", "common", "    .fallback = &level2_font,\n    .user_data = (void *)dash_font_license,\n"),
            ]:
                out.write(f"{name} = {{\n"
                          "    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,\n"
                          "    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,\n"
                          f"    .line_height = {height}, .base_line = {baseline},\n"
                          "    .underline_position = -2, .underline_thickness = 1,\n"
                          f"    .dsc = &{data}_data,\n{attrs}}};\n")
                if data == "level2":
                    out.write("\n")
        if not output.exists() or not filecmp.cmp(temp, output, shallow=False):
            temp.replace(output)
    finally:
        temp.unlink(missing_ok=True)


if __name__ == "__main__":
    main()
