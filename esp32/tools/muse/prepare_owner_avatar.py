#!/usr/bin/env python3
"""Prepare the supplied glasses/hoodie/circuit-board portrait for the Muse UI.

Usage: python3 tools/muse/prepare_owner_avatar.py PHOTO components/muse/avatar
Requires Pillow. The original photo and generated assets stay in the gitignored
custom avatar directory. Only neutral, edge-connected background is removed;
neutral details inside the person (glasses, hair, hoodie) are kept.
"""
import argparse
import hashlib
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw, ImageFilter

SIZE = 192
HEIGHT = 152
TOP = 16
# Landmarks in the user's 1024x1024 reference, scaled along with the portrait.
EYES = ((403, 329), (582, 332))
MOUTH = (493, 451)


def remove_background(image):
    rgb = image.convert("RGB")
    eligible = Image.new("L", rgb.size)
    eligible.putdata([
        255 if max(pixel) - min(pixel) <= 20 and min(pixel) >= 120 else 0
        for pixel in rgb.getdata()
    ])
    w, h = rgb.size
    for corner in ((0, 0), (w - 1, 0), (0, h - 1), (w - 1, h - 1)):
        if eligible.getpixel(corner) == 255:
            ImageDraw.floodfill(eligible, corner, 128)
    background = eligible.point(lambda value: 255 if value == 128 else 0)
    alpha = ImageChops.invert(background)
    if image.mode == "RGBA":
        alpha = ImageChops.multiply(alpha, image.getchannel("A"))
    # Feather only the silhouette at source resolution, before downsampling.
    result = rgb.convert("RGBA")
    result.putalpha(alpha.filter(ImageFilter.GaussianBlur(0.65)))
    return result, alpha.getbbox()


def rgb565(pixel):
    r, g, b = pixel[:3]
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


def prepare(source, output):
    output.mkdir(parents=True, exist_ok=True)
    image = Image.open(source)
    if image.size != (1024, 1024):
        raise ValueError("Expected the user's 1024x1024 portrait; landmarks are reference-specific")
    cutout, box = remove_background(image)
    if not box:
        raise ValueError("No foreground found")
    crop = cutout.crop(box)
    ratio = HEIGHT / crop.height
    width = round(crop.width * ratio)
    left = (SIZE - width) // 2
    portrait = Image.new("RGBA", (SIZE, SIZE))
    portrait.alpha_composite(crop.resize((width, HEIGHT), Image.Resampling.LANCZOS), (left, TOP))
    portrait.save(output / "owner_avatar.png")
    # Composite before RGB565 conversion to retain antialiased edges on black.
    black = Image.new("RGBA", portrait.size, (0, 0, 0, 255))
    black.alpha_composite(portrait)
    pixels = [rgb565(p) for p in black.convert("RGB").getdata()]

    def point(xy):
        return (round(left + (xy[0] - box[0]) * ratio),
                round(TOP + (xy[1] - box[1]) * ratio))

    lines = [
        "/* Generated from the user's reference by tools/muse/prepare_owner_avatar.py.",
        f" * Source SHA256: {hashlib.sha256(source.read_bytes()).hexdigest()}",
        " * RGB565, black-composited silhouette; no image decoder or heap required.",
        " */",
        "#pragma once",
        "#include <stdint.h>",
        f"#define OWNER_AVATAR_SIZE {SIZE}",
    ]
    for name, xy in (("LEFT_EYE", EYES[0]), ("RIGHT_EYE", EYES[1]), ("MOUTH", MOUTH)):
        x, y = point(xy)
        lines += [f"#define OWNER_{name}_X {x}", f"#define OWNER_{name}_Y {y}"]
    lines += [f"#define OWNER_EYE_RX {36 * ratio:.4f}f",
              f"#define OWNER_EYE_RY {37 * ratio:.4f}f",
              f"#define OWNER_LID_COLOR 0x{rgb565(image.getpixel((478, 377))):04x}u",
              "static const uint16_t OWNER_AVATAR_RGB565[OWNER_AVATAR_SIZE * OWNER_AVATAR_SIZE] = {"]
    for i in range(0, len(pixels), 16):
        lines.append("    " + ", ".join(f"0x{p:04x}" for p in pixels[i:i + 16]) + ",")
    lines += ["};", ""]
    (output / "muse_avatar_rgb565.h").write_text("\n".join(lines), encoding="utf-8")
    # Retain a reproducible local source, never change the attachment itself.
    original = output / "owner_reference.png"
    if source.resolve() != original.resolve():
        original.write_bytes(source.read_bytes())
    print(f"foreground={box}, portrait={width}x{HEIGHT}, RGB565={len(pixels) * 2} bytes")
    print(output / "owner_avatar.png")
    print(output / "muse_avatar_rgb565.h")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("source", type=Path)
    ap.add_argument("output", type=Path)
    args = ap.parse_args()
    prepare(args.source, args.output)


if __name__ == "__main__":
    main()
