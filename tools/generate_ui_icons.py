"""Generate shared firmware icons from checked-in SVGs and home icon artwork.

Requires Pillow and fonttools. Run with --check to verify the generated header.
Supports simple origin-zero SVGs and the flipped path export used by history.svg.
"""

import argparse
import re
import xml.etree.ElementTree as ET
from pathlib import Path

from fontTools.pens.basePen import BasePen
from fontTools.pens.transformPen import TransformPen
from fontTools.svgLib.path import parse_path
from PIL import Image, ImageDraw, ImageOps

ROOT = Path(__file__).resolve().parents[1]
SCALE = 16
PADDING = 2 * SCALE

# Name, source, output width, output height
ICONS = (
    ("charging", "zap", 12, 20),
    ("bluetooth", "bluetooth", 24, 42),
    ("bluetooth_status", "bluetooth", 14, 24),
    ("wifi", "wifi", 32, 32),
    ("wifi_large", "wifi", 42, 42),
    ("power", "power", 30, 32),
    ("mobile_data", "ui-icons/mobile-data", 14, 26),
    ("mobile_data_large", "ui-icons/mobile-data", 24, 38),
    ("plus", "plus", 32, 32),
    ("plus_small", "plus", 27, 27),
    ("close", "x", 16, 16),
    ("microphone", "mic", 22, 38),
    ("chevron_left", "chevron-left", 18, 32),
    ("chevron_right", "chevron-right", 18, 32),
    ("incoming_call", "arrow-down-left", 20, 20),
    ("outgoing_call", "arrow-up-right", 20, 20),
    ("filter", "filter", 24, 21),
    ("map_marker_background", "circle", 24, 24),
    ("map_origin", "disc", 24, 24),
    ("map_destination", "target", 24, 24),
    ("map_selected", "crosshair", 24, 24),
    ("send", "send", 32, 32),
    ("sun", "sun", 32, 32),
    ("volume", "volume-2", 32, 26),
    ("player_speaker", "volume-2", 44, 32),
    ("headphones", "headphones", 36, 36),
    ("bell", "bell", 28, 32),
    ("grid", "grid", 32, 32),
    ("settings_battery", "battery", 32, 32),
    ("cpu", "cpu", 32, 32),
    ("settings", "settings", 32, 32),
    ("tool", "tool", 32, 32),
    ("tab_keypad", "grid", 42, 42),
    ("tab_contacts", "users", 44, 38),
    ("tab_clock", "clock", 42, 42),
    ("tab_history", "history", 44, 40),
    ("sms_refresh", "refresh-cw", 36, 30),
    ("notice_sms", "message-square", 24, 24),
    ("status_sms", "home:messages", 24, 22),
    ("notice_call", "phone", 23, 23),
    ("tab_local", "hard-drive", 44, 36),
    ("tab_online", "globe", 42, 42),
    ("tab_timer", "watch", 30, 44),
)


class OutlinePen(BasePen):
    def __init__(self):
        super().__init__(None)
        self.contours = []

    def _moveTo(self, pt):
        self.contours.append([pt])

    def _lineTo(self, pt):
        self.contours[-1].append(pt)

    def _curveToOne(self, p1, p2, p3):
        p0 = self.contours[-1][-1]
        for i in range(1, 25):
            t = i / 24
            u = 1 - t
            self._lineTo(tuple(u**3*a + 3*u*u*t*b + 3*u*t*t*c + t**3*d
                               for a, b, c, d in zip(p0, p1, p2, p3)))

    def _closePath(self):
        self._lineTo(self.contours[-1][0])

    def _endPath(self):
        pass


def rasterize(path, filled=False, preserve_viewbox=False):
    svg = ET.parse(path).getroot()
    content = svg
    flip = False
    if "viewBox" in svg.attrib:
        x, y, width, height = map(float, svg.attrib["viewBox"].split())
        if x != 0 or y != 0:
            raise ValueError(f"Expected an origin-zero viewBox in {path}")
    else:
        width, height = (float(svg.attrib[key].removesuffix("px")) for key in ("width", "height"))
        if len(svg) != 1 or svg[0].tag.rsplit("}", 1)[-1] != "g":
            raise ValueError(f"Expected one exported path group in {path}")
        content = svg[0]
        match = re.fullmatch(r"scale\(1,-1\)\s+translate\(0,(-[\d.]+)\)",
                             content.get("transform", ""))
        if not match or float(match[1]) != -height:
            raise ValueError(f"Unsupported SVG transform in {path}")
        flip = True
    image = Image.new("L", (round(width * SCALE) + 2 * PADDING,
                             round(height * SCALE) + 2 * PADDING), 255)
    draw = ImageDraw.Draw(image)

    def point(x, y):
        return round(x * SCALE) + PADDING, round(y * SCALE) + PADDING

    def outline(points, fill, stroke, stroke_width):
        pixels = [point(*xy) for xy in points]
        if fill:
            draw.polygon(pixels, fill=0)
        if stroke:
            draw.line(pixels, fill=0, width=stroke_width, joint="curve")
            half = stroke_width // 2
            for x, y in (pixels[0], pixels[-1]):
                draw.ellipse((x-half, y-half, x+half, y+half), fill=0)

    for node in content:
        shape = node.tag.rsplit("}", 1)[-1]
        if flip and shape != "path":
            raise ValueError(f"Expected only paths in an exported group: {path}")
        fill = filled or node.get("fill", content.get("fill", "none")) != "none"
        stroke_width = round(float(node.get("stroke-width", content.get("stroke-width", "0"))) * SCALE)
        stroke = stroke_width > 0 and node.get("stroke", content.get("stroke", "none")) != "none"

        def attrs(*names):
            return [float(node.get(name, "0")) for name in names]

        if shape == "line":
            x1, y1, x2, y2 = attrs("x1", "y1", "x2", "y2")
            outline([(x1, y1), (x2, y2)], False, stroke, stroke_width)
        elif shape in ("polygon", "polyline"):
            coordinates = iter(map(float, re.split(r"[\s,]+", node.attrib["points"].strip())))
            points = list(zip(coordinates, coordinates))
            outline(points + points[:1] if shape == "polygon" else points, fill, stroke, stroke_width)
        elif shape == "path":
            pen = OutlinePen()
            target = TransformPen(pen, (1, 0, 0, -1, 0, height)) if flip else pen
            parse_path(node.attrib["d"], target)
            for points in pen.contours:
                outline(points, fill, stroke, stroke_width)
        elif shape == "circle":
            cx, cy, radius = attrs("cx", "cy", "r")
            outer = radius + stroke_width / (2 * SCALE)
            draw.ellipse((*point(cx-outer, cy-outer), *point(cx+outer, cy+outer)), fill=0)
            if not fill:
                inner = radius - stroke_width / (2 * SCALE)
                draw.ellipse((*point(cx-inner, cy-inner), *point(cx+inner, cy+inner)), fill=255)
        elif shape == "rect":
            x, y, width, height, radius = attrs("x", "y", "width", "height", "rx")
            half = stroke_width / (2 * SCALE) if stroke else 0
            draw.rounded_rectangle((*point(x-half, y-half), *point(x+width+half, y+height+half)),
                                   radius=round((radius+half)*SCALE), fill=0)
            if not fill:
                draw.rounded_rectangle((*point(x+half, y+half), *point(x+width-half, y+height-half)),
                                       radius=round(max(0, radius-half)*SCALE), fill=255)
        else:
            raise ValueError(f"Unsupported SVG element {shape} in {path}")
    bounds = ImageOps.invert(image).getbbox()
    if not bounds:
        raise ValueError(f"Empty icon: {path}")
    if preserve_viewbox:
        # Keep Feather's vertical alignment and padding at both Wi-Fi sizes.
        return image.crop((PADDING, PADDING, image.width - PADDING, image.height - PADDING))
    return image.crop(bounds)


def rasterize_home_icon(name):
    source = (ROOT / "main/ui/home_icons_1bpp.cpp").read_text(encoding="utf-8")
    match = re.search(rf"\bicon_{name}_data\[HOME_ICON_1BPP_DATA_SIZE\]\s*=\s*\{{(.*?)\}};",
                      source, re.DOTALL)
    if not match:
        raise ValueError(f"Missing home icon artwork: {name}")
    packed = bytes(int(value, 16) for value in re.findall(r"0x[0-9a-fA-F]{2}", match[1]))
    size = 150
    if len(packed) != (size + 7) // 8 * size:
        raise ValueError(f"Unexpected home icon byte count: {name}")
    mask = Image.frombytes("1", (size, size), packed).convert("L")
    bounds = mask.getbbox()
    if not bounds:
        raise ValueError(f"Empty home icon: {name}")
    return ImageOps.invert(mask.crop(bounds))


def build():
    output = [
        "// Generated by tools/generate_ui_icons.py. Do not edit.",
        "// Feather artwork is MIT licensed. See docs/licenses/feather-icons.txt.",
        "#pragma once",
        "",
        '#include "ui/icon_bitmap_1bpp.h"',
        "",
        "namespace ui_icons {",
    ]
    for name, source, width, height in ICONS:
        if source.startswith("home:"):
            image = rasterize_home_icon(source.removeprefix("home:"))
        else:
            source_path = ROOT / "Assets" / (source if "/" in source else f"feather/{source}")
            image = rasterize(source_path.with_suffix(".svg"),
                              filled=name in ("charging", "map_marker_background"),
                              preserve_viewbox=source == "wifi")
        image = image.resize((width, height), Image.Resampling.LANCZOS)
        stride = (width + 7) // 8
        data = bytearray(stride * height)
        for y in range(height):
            for x in range(width):
                if image.getpixel((x, y)) < 144:
                    data[y * stride + x // 8] |= 0x80 >> (x % 8)
        if not any(data):
            raise ValueError(f"Empty packed icon: {name}")
        output.append(f"inline constexpr uint8_t {name}_data[] = {{")
        for start in range(0, len(data), 16):
            output.append("    " + ", ".join(f"0x{item:02X}" for item in data[start:start+16]) + ",")
        output.extend(("};", f"inline constexpr IconBitmap1bpp {name}{{{name}_data, {width}, {height}, "
                       f"{stride}, sizeof({name}_data), {width // 2}, {height // 2}}};", ""))
    return "\n".join(output + ["} // namespace ui_icons", ""])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()
    target = ROOT / "main/ui/UiIconData.h"
    contents = build()
    if args.check:
        if target.read_text(encoding="utf-8") != contents:
            raise SystemExit("Regenerate main/ui/UiIconData.h with tools/generate_ui_icons.py")
    else:
        target.write_text(contents, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()
