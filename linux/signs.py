#!/usr/bin/env python3
"""Makes app/bloodify/fonts/signs.ttf and linux/signs_linux.h: on Linux, the signs that a Mac draws from SF Symbols.

They are Phosphor's (https://phosphoricons.com, MIT). Needs fonttools, and @phosphor-icons/web 2.1.2 unpacked:
    signs.py path/to/package/src
Both files are in the repository; this is only for a sign more.
"""
import json, os, sys
from fontTools.fontBuilder import FontBuilder
from fontTools.pens.transformPen import TransformPen
from fontTools.pens.ttGlyphPen import TTGlyphPen
from fontTools.ttLib import TTFont

SIGNS = {  # SF Symbols' name: Phosphor's, and its weight
    "arrow.up.left.and.arrow.down.right": ("arrows-out-simple", "bold"), "arrow.uturn.backward": ("arrow-u-up-left", "bold"),
    "backward.fill": ("skip-back", "fill"), "forward.fill": ("skip-forward", "fill"), "play.fill": ("play", "fill"), "pause.fill": ("pause", "fill"),
    "checkmark.circle.fill": ("check-circle", "fill"), "chevron.down": ("caret-down", "bold"), "chevron.left": ("caret-left", "bold"), "chevron.right": ("caret-right", "bold"),
    "checkmark": ("check", "bold"), "circle": ("circle", "bold"), "clock": ("clock", "bold"), "command": ("command", "bold"), "ellipsis": ("dots-three", "bold"), "waveform": ("waveform", "bold"),
    "clock.arrow.circlepath": ("clock-counter-clockwise", "bold"), "dot.radiowaves.left.and.right": ("broadcast", "bold"),
    "exclamationmark.circle": ("warning-circle", "bold"), "exclamationmark.triangle.fill": ("warning", "fill"),
    "folder": ("folder-simple", "bold"), "folder.badge.plus": ("folder-simple-plus", "bold"), "folder.fill": ("folder-simple", "fill"),
    "gearshape.fill": ("gear-six", "fill"), "heart": ("heart", "bold"), "heart.fill": ("heart", "fill"), "heart.slash": ("heart-break", "bold"),
    "house.fill": ("house", "fill"), "info.circle": ("info", "bold"), "keyboard": ("keyboard", "bold"), "line.3.horizontal": ("list", "bold"),
    "link": ("link", "bold"), "list.bullet": ("list-bullets", "bold"), "magnifyingglass": ("magnifying-glass", "bold"),
    "minus.circle": ("minus-circle", "bold"), "minus.magnifyingglass": ("magnifying-glass-minus", "bold"), "plus.magnifyingglass": ("magnifying-glass-plus", "bold"),
    "music.note": ("music-note", "fill"), "music.note.house.fill": ("house-line", "fill"), "music.note.list": ("playlist", "bold"),
    "pencil": ("pencil-simple", "bold"), "person": ("user", "bold"), "pin.fill": ("push-pin", "fill"), "pin.slash": ("push-pin-slash", "bold"),
    "play.square": ("monitor-play", "bold"), "plus": ("plus", "bold"), "plus.circle": ("plus-circle", "bold"), "queue": ("queue", "bold"),
    "quote.bubble": ("chat-centered-text", "bold"), "repeat": ("repeat", "bold"), "repeat.1": ("repeat-once", "bold"), "shuffle": ("shuffle", "bold"),
    "sidebar.left": ("sidebar-simple", "bold"), "slider.horizontal.3": ("sliders-horizontal", "bold"), "slider.vertical.3": ("sliders", "bold"),
    "sparkles.tv": ("sparkle", "bold"), "speaker.slash.fill": ("speaker-slash", "fill"), "speaker.wave.1.fill": ("speaker-low", "fill"),
    "speaker.wave.2.fill": ("speaker-high", "fill"), "square.grid.2x2": ("squares-four", "bold"), "square.grid.3x3": ("grid-nine", "bold"),
    "square.stack": ("stack", "bold"), "text.append": ("queue", "bold"), "text.badge.plus": ("list-plus", "bold"),
    "text.line.first.and.arrowtriangle.forward": ("text-indent", "bold"), "trash": ("trash", "bold"), "wifi.slash": ("wifi-slash", "bold"),
    "desktopcomputer": ("desktop", "bold"), "hifispeaker": ("speaker-hifi", "bold"), "iphone": ("device-mobile", "bold"), "tv": ("television-simple", "bold"),
    "xmark": ("x", "bold"), "xmark.circle.fill": ("x-circle", "fill"),
}
FILES = {"bold": "bold/Phosphor-Bold.ttf", "fill": "fill/Phosphor-Fill.ttf"}
EM, LARGER = 1024, 1.12  # Phosphor leaves more room around its signs than SF Symbols do


def main():
    src, root = sys.argv[1], os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    fonts, codes = {}, {}
    for weight, file in FILES.items():
        fonts[weight] = TTFont(os.path.join(src, file))
        for icon in json.load(open(os.path.join(src, weight, "selection.json")))["icons"]:
            for name in icon["properties"]["name"].split(", "):
                codes[weight, name] = icon["properties"]["code"]
    order, glyphs, cmap, widths, table = [".notdef"], {".notdef": TTGlyphPen(None).glyph()}, {}, {".notdef": (EM, 0)}, []
    for i, (sign, (name, weight)) in enumerate(sorted(SIGNS.items())):
        font = fonts[weight]
        code = codes.get((weight, name)) or codes[weight, name + "-" + weight]
        glyph, upm = font.getBestCmap()[code], font["head"].unitsPerEm
        box = font["glyf"][glyph]
        # Each stands in the middle of its square, by its own middle upwards and by the drawing's sideways.
        k = EM / upm * LARGER
        width = font["hmtx"][glyph][0]
        pen = TTGlyphPen(None)
        font.getGlyphSet()[glyph].draw(TransformPen(pen, (k, 0, 0, k, EM / 2 - width * k / 2, EM / 2 - (box.yMin + box.yMax) / 2 * k)))
        out = "s%02d" % i
        order.append(out)
        glyphs[out], cmap[0xE000 + i], widths[out] = pen.glyph(), out, (EM, 0)
        table.append((sign, 0xE000 + i))
    fb = FontBuilder(EM, isTTF=True)
    fb.setupGlyphOrder(order)
    fb.setupCharacterMap(cmap)
    fb.setupGlyf(glyphs)
    fb.setupHorizontalMetrics({g: (w, fb.font["glyf"][g].xMin if hasattr(fb.font["glyf"][g], "xMin") else 0) for g, (w, _) in widths.items()})
    fb.setupHorizontalHeader(ascent=EM, descent=0)
    fb.setupNameTable({"familyName": "Bloodify Signs", "styleName": "Regular", "copyright": "Phosphor Icons, MIT licence"})
    # The window centres by the height of capitals: the signs' middle is half of it.
    fb.setupOS2(version=4, sCapHeight=EM, sTypoAscender=EM, sTypoDescender=0, usWinAscent=EM, usWinDescent=0)
    fb.setupPost()
    fb.font["head"].created = fb.font["head"].modified = 0
    fb.font.recalcTimestamp = False
    fb.save(os.path.join(root, "app/bloodify/fonts/signs.ttf"))
    with open(os.path.join(root, "linux/signs_linux.h"), "w") as f:
        f.write("// Made by linux/signs.py: where each sign stands in app/bloodify/fonts/signs.ttf.\n#pragma once\n#include <stdint.h>\n#include <string.h>\n\n")
        f.write("static const char *linux_sign(const uint8_t *name, uint32_t len) {\n    static const struct { const char *name, *utf8; } all[] = {\n")
        for sign, code in table:
            f.write('        {"%s", "%s"},\n' % (sign, "".join("\\x%02X" % b for b in chr(code).encode())))
        f.write("    };\n    for (size_t i = 0; i < sizeof all / sizeof *all; i++)\n        if (strlen(all[i].name) == len && !memcmp(all[i].name, name, len)) return all[i].utf8;\n    return NULL;\n}\n")


main()
