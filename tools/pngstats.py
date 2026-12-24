#!/usr/bin/env python3
"""Look at a PNG without an image viewer.

The engine is verified by what it draws, so the screenshots it writes have to be
inspectable from a terminal.  This script decodes an 8 bit non interlaced PNG
with nothing but the standard library and prints

  * the size and how many distinct colours it holds,
  * the bounding box of everything that is not pure black,
  * an ASCII picture: the image split into a grid, one character per cell chosen
    by the mean brightness of that cell.

Usage:
    python3 tools/pngstats.py shot.png [--grid 60x30] [--cell-box X0 Y0 X1 Y1]
                                       [--pixel X:Y[,X:Y...]]
    python3 tools/pngstats.py shot.png --compare other.png \
                                       [--box X0 Y0 X1 Y1] [--min-alpha 200]
    python3 tools/pngstats.py shot.png --texel-map bitmap.png --box X0 Y0 X1 Y1

--pixel prints the colour of the named pixels (the exact points a test cares
about).  --cell-box prints a per-cell breakdown (mean brightness and dominant
colour) for the given rectangle in image pixels, which is how a test tells "the
2D sprite is on top of the 3D one" apart from the opposite.

--compare counts how many pixels two pictures agree on, over --box (the whole
overlap by default) and only where both are at least --min-alpha opaque, because
a transparent pixel says nothing about which sprite was drawn last.

--texel-map checks that a rectangle of the screenshot is exactly the texels of a
bitmap, one for one, and names the shape of any mismatch: red and blue
exchanged, mirrored top to bottom, or mirrored left to right.  A sprite drawn at
zoom 1.0 is what makes the comparison exact (see tests/test_readback.py).
"""

import sys
import zlib
from struct import unpack

SHADES = " .:-=+*#%@"  # dark -> bright


def read_png(path):
    """Return (width, height, rows) where rows is a list of bytearrays of RGBA."""
    with open(path, "rb") as handle:
        data = handle.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise SystemExit(f"{path}: not a PNG")

    offset = 8
    width = height = bit_depth = colour_type = interlace = None
    compressed = []
    palette = None          # PLTE chunk: three bytes per index
    palette_alpha = None    # tRNS chunk: one alpha byte per palette entry
    while offset < len(data):
        length = unpack(">I", data[offset:offset + 4])[0]
        kind = data[offset + 4:offset + 8]
        payload = data[offset + 8:offset + 8 + length]
        offset += 12 + length
        if kind == b"IHDR":
            width, height, bit_depth, colour_type, _, _, interlace = unpack(
                ">IIBBBBB", payload)
            if interlace != 0:
                raise SystemExit(f"{path}: interlaced PNG is not supported")
        elif kind == b"PLTE":
            palette = payload
        elif kind == b"tRNS":
            palette_alpha = payload
        elif kind == b"IDAT":
            compressed.append(payload)
        elif kind == b"IEND":
            break
    if width is None:
        raise SystemExit(f"{path}: no IHDR")
    if bit_depth != 8:
        raise SystemExit(f"{path}: only 8 bit PNG is supported (bit depth {bit_depth})")

    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[colour_type]
    raw = zlib.decompress(b"".join(compressed))
    stride = width * channels
    rows = []
    previous = bytearray(stride)
    position = 0
    for _ in range(height):
        filter_type = raw[position]
        position += 1
        line = bytearray(raw[position:position + stride])
        position += stride
        unfilter(filter_type, line, previous, channels)
        rows.append(line)
        previous = line

    if channels == 4:
        return width, height, [bytes(row) for row in rows]
    if colour_type == 3:                     # indexed colour
        if palette is None:
            raise SystemExit(f"{path}: indexed PNG without a PLTE chunk")
        table = []
        for index in range(len(palette) // 3):
            r, g, b = palette[index * 3:index * 3 + 3]
            alpha = palette_alpha[index] if palette_alpha and index < len(palette_alpha) else 255
            table.append((r, g, b, alpha))
        out = []
        for row in rows:
            pixels = bytearray()
            for index in row:
                if index >= len(table):
                    raise SystemExit(f"{path}: palette index {index} out of range")
                pixels += bytes(table[index])
            out.append(bytes(pixels))
        return width, height, out
    out = []
    for row in rows:
        if channels == 3:
            out.append(bytes(b for rgb in (row[i:i + 3] for i in range(0, stride, 3))
                              for b in rgb + b"\xff"))
        elif channels == 2:          # grey + alpha
            out.append(bytes(v for i in range(0, stride, 2)
                             for v in (row[i], row[i], row[i], row[i + 1])))
        else:                        # grey only
            out.append(bytes(v for i in range(stride) for v in (row[i], row[i], row[i], 255)))
    return width, height, out


def unfilter(kind, line, previous, channels):
    """Reverse one PNG scanline filter (the filter applies to each byte of a pixel
    independently, using the byte at the same position of the previous line)."""
    if kind == 0:
        return
    left = lambda i: line[i - channels] if i >= channels else 0
    up = lambda i: previous[i]
    upper_left = lambda i: previous[i - channels] if i >= channels else 0
    if kind == 1:
        for i in range(len(line)):
            line[i] = (line[i] + left(i)) & 0xFF
    elif kind == 2:
        for i in range(len(line)):
            line[i] = (line[i] + up(i)) & 0xFF
    elif kind == 3:
        for i in range(len(line)):
            line[i] = (line[i] + (left(i) + up(i)) // 2) & 0xFF
    elif kind == 4:
        for i in range(len(line)):
            a, b, c = left(i), up(i), upper_left(i)
            p = a + b - c
            pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
            predictor = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
            line[i] = (line[i] + predictor) & 0xFF
    else:
        raise SystemExit(f"unknown PNG row filter {kind}")


def brightness(r, g, b):
    return (r * 3 + g * 6 + b) / 21.0


def texel_map(rows_shot, box, src, src_size, shot_size):
    """Match a screenshot rectangle against the texels of the bitmap drawn there.

    The rectangle is expected to hold one window pixel per texture texel (a
    sprite at zoom 1.0), so every texel can be looked up in the middle of its
    own pixel.  Only fully opaque texels are compared: a texel that is partly or
    wholly transparent arrives as itself blended over whatever was behind it, so
    its stored colour is a property of the scene and not of the bitmap, and those
    texels are counted separately instead.

    A texel that does not match is reported as one of the three mistakes that
    produce a nearly right picture: red and blue exchanged (a B8G8R8A8 frame
    buffer read as if it were R8G8B8A8), the picture mirrored top to bottom (a
    projection that flips y) or mirrored left to right.  Returns the counts and
    up to five example mismatches."""
    x0, y0, x1, y1 = box
    src_w, src_h = src_size
    shot_w, shot_h = shot_size
    if src_w <= 0 or src_h <= 0 or x1 <= x0 or y1 <= y0:
        raise SystemExit("texel map wants a non empty source image and box")
    fx = (x1 - x0) / float(src_w)
    fy = (y1 - y0) / float(src_h)

    counts = {"match": 0, "swap_red_blue": 0, "mirror_vertical": 0,
              "mirror_horizontal": 0, "different": 0, "outside": 0,
              "skipped not opaque": 0}
    examples = []
    for j in range(src_h):
        for i in range(src_w):
            want = src[j][i * 4:i * 4 + 4]
            if want[3] != 255:
                counts["skipped not opaque"] += 1
                continue
            px = x0 + int((i + 0.5) * fx)
            py = y0 + int((j + 0.5) * fy)
            if not (0 <= px < shot_w and 0 <= py < shot_h):
                counts["outside"] += 1
                continue
            got = rows_shot[py][px * 4:px * 4 + 4]
            if got == want:
                counts["match"] += 1
                continue
            kind = "different"
            if got[0:3:2] == want[2:0:-1] and got[3] == want[3]:
                kind = "swap_red_blue"          # red and blue came out exchanged
            elif got == src[src_h - 1 - j][i * 4:i * 4 + 4]:
                kind = "mirror_vertical"        # the picture is written bottom up
            elif got == src[j][(src_w - 1 - i) * 4:(src_w - 1 - i) * 4 + 4]:
                kind = "mirror_horizontal"
            counts[kind] += 1
            if len(examples) < 5:
                examples.append((i, j, px, py, want, got, kind))
    return counts, examples


def compare_boxes(rows_a, rows_b, box, min_alpha):
    """How much of a rectangle do two pictures agree on?

    Pixels whose alpha in either picture is below `min_alpha` are skipped: a
    transparent pixel says nothing about which sprite was drawn last.  Returns
    (compared, identical, different, worst_channel_difference)."""
    x0, y0, x1, y1 = box
    same = total = worst = 0
    for y in range(y0, min(y1, len(rows_a))):
        row_a, row_b = rows_a[y], rows_b[y]
        for x in range(x0, min(x1, len(row_a) // 4)):
            pa = row_a[x * 4:x * 4 + 4]
            pb = row_b[x * 4:x * 4 + 4]
            if pa[3] < min_alpha or pb[3] < min_alpha:
                continue
            total += 1
            gap = max(abs(pa[c] - pb[c]) for c in range(3))
            worst = max(worst, gap)
            if gap <= 2:                 # the rounding two renders of the same frame may differ by
                same += 1                # one or two units per channel
    return total, same, total - same, worst



def main():
    args = sys.argv[1:]
    grid = "60x30"
    cell_box = None
    pixels = []
    path = None
    other = None            # --compare: the picture to diff against
    box = None              # --box: the rectangle the comparison looks at
    texel_src = None        # --texel-map: bitmap that should reappear inside --box
    min_alpha = 200
    i = 0
    while i < len(args):
        if args[i] == "--grid" and i + 1 < len(args):
            grid = args[i + 1]
            i += 2
        elif args[i] == "--pixel" and i + 1 < len(args):
            for spec in args[i + 1].split(","):
                x, y = spec.split(":")
                pixels.append((int(x), int(y)))
            i += 2
        elif args[i] == "--compare" and i + 1 < len(args):
            other = args[i + 1]
            i += 2
        elif args[i] == "--texel-map" and i + 1 < len(args):
            texel_src = args[i + 1]
            i += 2
        elif args[i] == "--box" and i + 4 < len(args):
            box = [int(v) for v in args[i + 1:i + 5]]
            i += 5
        elif args[i] == "--min-alpha" and i + 1 < len(args):
            min_alpha = int(args[i + 1])
            i += 2
        elif args[i] == "--cell-box" and i + 4 < len(args):
            cell_box = [int(v) for v in args[i + 1:i + 5]]
            i += 5
        else:
            path = args[i]
            i += 1
    if path is None:
        raise SystemExit(__doc__)

    gw, gh = (int(v) for v in grid.lower().split("x"))
    width, height, rows = read_png(path)

    colours = {}
    lit = None
    for y, row in enumerate(rows):
        for x in range(width):
            r, g, b, a = row[x * 4:x * 4 + 4]
            if a:
                colours[(r, g, b, a)] = colours.get((r, g, b, a), 0) + 1
            if brightness(r, g, b) * (a / 255.0) > 8.0:
                if lit is None:
                    lit = [x, y, x, y]
                else:
                    lit[0] = min(lit[0], x)
                    lit[1] = min(lit[1], y)
                    lit[2] = max(lit[2], x)
                    lit[3] = max(lit[3], y)

    print(f"{path}: {width}x{height}, {len(colours)} distinct colours", end="")
    print(f", content bbox {lit}" if lit else ", completely black")

    for x, y in pixels:
        if not (0 <= x < width and 0 <= y < height):
            print(f"pixel ({x},{y}): outside the image")
            continue
        r, g, b, a = rows[y][x * 4:x * 4 + 4]
        print(f"pixel ({x},{y}): #%02x%02x%02x alpha %d  brightness %.1f"
              % (r, g, b, a, brightness(r, g, b) * (a / 255.0)))

    if texel_src is not None:
        src_w, src_h, src_rows = read_png(texel_src)
        area = box if box else [0, 0, src_w, src_h]
        counts, examples = texel_map(rows, area, src_rows, (src_w, src_h), (width, height))
        total = sum(counts.values())
        checked = total - counts["skipped not opaque"]
        print(f"\ntexel map of {texel_src} ({src_w}x{src_h}) inside "
              f"{area[0]}:{area[2]} x {area[1]}:{area[3]} of {path} ({width}x{height}):")
        print(f"  {checked} opaque texels looked at: {counts['match']} exact, "
              f"{counts['swap_red_blue']} red/blue exchanged, "
              f"{counts['mirror_vertical']} mirrored top bottom, "
              f"{counts['mirror_horizontal']} mirrored left right, "
              f"{counts['different']} unrelated, {counts['outside']} outside the image")
        print(f"  ({counts['skipped not opaque']} texels of the bitmap are not fully "
              f"opaque and were skipped: what they blend to depends on the scene, "
              f"not on the bitmap)")
        for i, j, px, py, want, got, kind in examples:
            print("  texel (%d,%d) at pixel (%d,%d) [%s]: wanted #%02x%02x%02x alpha %d, "
                  "got #%02x%02x%02x alpha %d"
                  % (i, j, px, py, kind, want[0], want[1], want[2], want[3],
                     got[0], got[1], got[2], got[3]))
        return

    if other is not None:
        width2, height2, rows2 = read_png(other)
        area = box if box else [0, 0, min(width, width2), min(height, height2)]
        total, same, different, worst = compare_boxes(rows, rows2, area, min_alpha)
        share = 100.0 * same / total if total else 0.0
        print(f"\ncompare with {other} over {area[0]}:{area[2]} x {area[1]}:{area[3]} "
              f"(alpha >= {min_alpha}):")
        print(f"  {total} pixels compared, {same} identical ({share:.1f}%), "
              f"{different} different, worst channel gap {worst}")
        return

    top = 0 if lit is None else lit[1]
    bottom = height - 1 if lit is None else lit[3]
    span = max(1, bottom - top + 1)
    step = max(1, span // gh)
    print(f"\nASCII view ({gw}x{gh} cells, brightness of each cell):")
    for cy in range(gh):
        y0 = top + (span * cy) // gh
        y1 = max(y0 + 1, top + (span * (cy + 1)) // gh)
        line = []
        for cx in range(gw):
            x0 = (width * cx) // gw
            x1 = max(x0 + 1, (width * (cx + 1)) // gw)
            total = count = 0
            for y in range(y0, min(y1, height), max(1, (y1 - y0) // 8)):
                row = rows[y]
                for x in range(x0, x1, max(1, (x1 - x0) // 8)):
                    r, g, b, a = row[x * 4:x * 4 + 4]
                    total += brightness(r, g, b) * (a / 255.0)
                    count += 1
            mean = total / count if count else 0.0
            line.append(SHADES[min(len(SHADES) - 1, int(mean * len(SHADES) / 256.0))])
        print("".join(line))

    if cell_box:
        x0, y0, x1, y1 = cell_box
        print(f"\ncells covering [{x0}:{x1}] x [{y0}:{y1}] (mean brightness, dominant colour):")
        for cy in range(gh):
            row_start = y0 + (y1 - y0) * cy // gh
            row_end = max(row_start + 1, y0 + (y1 - y0) * (cy + 1) // gh)
            out = []
            for cx in range(gw):
                col_start = x0 + (x1 - x0) * cx // gw
                col_end = max(col_start + 1, x0 + (x1 - x0) * (cx + 1) // gw)
                total = count = 0
                best = (0, None)
                for y in range(row_start, min(row_end, height)):
                    row = rows[y]
                    for x in range(col_start, min(col_end, width)):
                        pixel = tuple(row[x * 4:x * 4 + 4])
                        value = brightness(*pixel[:3]) * (pixel[3] / 255.0)
                        total += value
                        count += 1
                        if value > best[0]:
                            best = (value, pixel)
                mean = total / count if count else 0.0
                colour = "%02x%02x%02x" % best[1][:3] if best[1] else "-"
                out.append(f"{mean:5.1f}/{colour}")
            print(f"row {cy:2d}: " + " ".join(out))


if __name__ == "__main__":
    main()
