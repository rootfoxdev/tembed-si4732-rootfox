import sys
from PIL import Image

src = Image.open(sys.argv[1]).convert("RGB")
out_h = sys.argv[2]

def clean(im):
    px = im.load()
    for y in range(im.height):
        for x in range(im.width):
            r, g, b = px[x, y]
            if r < 40 and g < 40 and b < 40:
                px[x, y] = (0, 0, 0)          # dark background -> pure black
    return im

def rgb565(r, g, b):
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)

def to_array(name, im):
    vals = [rgb565(*im.getpixel((x, y))) for y in range(im.height) for x in range(im.width)]
    lines = []
    for i in range(0, len(vals), 12):
        lines.append("  " + ", ".join(f"0x{v:04X}" for v in vals[i:i+12]) + ",")
    return (f"#define {name.upper()}_W {im.width}\n#define {name.upper()}_H {im.height}\n"
            f"const uint16_t {name}[] = {{\n" + "\n".join(lines) + "\n};\n")

# Full logo for the boot splash
splash = clean(src.crop((310, 75, 1300, 800)).resize((150, 110), Image.LANCZOS))
# Fox head only, for the menu header
head = clean(src.crop((630, 85, 970, 425)).resize((24, 24), Image.LANCZOS))

splash.resize((600, 440), Image.NEAREST).save("/home/claude/tools/preview_splash.png")
head.resize((240, 240), Image.NEAREST).save("/home/claude/tools/preview_head.png")

with open(out_h, "w") as f:
    f.write("// Rootfox logo bitmaps (RGB565), generated from hero.jpg\n#pragma once\n#include <Arduino.h>\n\n")
    f.write(to_array("rootfox_logo", splash) + "\n")
    f.write(to_array("rootfox_head", head))

print("red", hex(rgb565(201, 34, 41)), "cream", hex(rgb565(214, 211, 194)))
