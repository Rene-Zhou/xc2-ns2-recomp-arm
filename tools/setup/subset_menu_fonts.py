#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Regenerate the offline F1 font subsets from the original OFL fonts (fonttools 4.69.1)."""
import argparse
import hashlib
from pathlib import Path

from fontTools import subset
from fontTools.ttLib import TTFont
from fontTools.varLib.instancer import instantiateVariableFont

RUNTIME = Path(__file__).resolve().parents[2] / "third_party/fefw-recomp/runtime"
UI = RUNTIME / "src/gfx/play"
FONTS = RUNTIME / "assets/fonts"
SOURCES = ("play_ui.cpp", "play_ui_style.cpp", "play_language.h", "play_hints.cpp")


def subset_face(source, digest, chars, target, italic=False):
    if hashlib.sha256(source.read_bytes()).hexdigest() != digest:
        raise SystemExit(f"Unexpected font revision: {source}")
    font = TTFont(source, recalcTimestamp=False)
    if "fvar" in font:
        instantiateVariableFont(font, {"wght": 600}, inplace=True)
    options = subset.Options()
    options.notdef_outline = True
    options.name_IDs += [13, 14]
    options.recalc_timestamp = False
    cutter = subset.Subsetter(options=options)
    cutter.populate(unicodes=chars)
    cutter.subset(font)

    # stb_truetype uses the hhea ascent/descent range for line height. Align both
    # faces on the same em so mixed CJK and Latin rows have a common baseline.
    assert font["head"].unitsPerEm == 1000
    font["hhea"].ascent, font["hhea"].descent = 865, -135
    name = "Sky Menu Han" if "CFF " in font else "Sky Menu Latin"
    style = "Italic" if italic else "Regular"
    ps = name.replace(" ", "") + "-" + style
    if "CFF " in font:
        cff = font["CFF "].cff
        cff.fontNames[0] = ps
        cff.topDictIndex[0].FamilyName = name
        cff.topDictIndex[0].FullName = name + " " + style
    names = font["name"]
    for key, value in {1: name, 2: style, 3: ps, 4: name + " " + style, 6: ps, 16: name, 17: style}.items():
        names.removeNames(nameID=key)
        names.setName(value, key, 3, 1, 0x409)
    license_text = (RUNTIME.parents[2] / "licenses/OFL-1.1.txt").read_text(encoding="utf-8")
    names.setName(license_text[license_text.index("This Font Software"):], 13, 3, 1, 0x409)
    font.save(FONTS / target)
    return set(font.getBestCmap())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("chinese", "latin", "italic"):
        parser.add_argument(arg, type=Path)
    args = parser.parse_args()
    chars = set(range(32, 127))
    paths = [UI / filename for filename in SOURCES]
    paths.append(RUNTIME.parents[2] / "xc2/src/xc2_play_posix.h")
    for path in paths:
        chars.update(ord(c) for c in path.read_text(encoding="utf-8") if ord(c) > 127)
    roman = subset_face(args.latin, "205a448676a2586f9c57c25f3d5c58ca8db7e6cf5edf7506783a010c6fe2bfb5",
                        chars, "SkyMenu.ttf")
    italic = subset_face(args.italic, "bad568cea9ed23d6ae4aea41ad3f7747752952aabdd85d7f01474af392a21b32",
                         chars, "SkyMenuItalic.ttf", True)
    han = subset_face(args.chinese, "edeaa2cdf9024a8ad35488a4126e9e7ee67df9ee25c0ddb4a0c96228226ec128",
                      chars - (roman & italic), "SkyMenuHan.otf")
    missing = chars - (roman & italic) - han
    if missing:
        raise SystemExit("Missing glyphs: " + "".join(map(chr, sorted(missing))))
    print(f"F1 menu: {len(chars)} characters, {len(han)} from Chill Duan Hei Song")


if __name__ == "__main__":
    main()
