#!/usr/bin/env python3
"""Build the glTF fixture for tests/test_model3d.py.

The fixture is one self-contained .gltf file (no sidecars) holding two one-unit
quads laid side by side in the XY plane, x running 0..2 and y running 0..1, so
the model is 2.00 m wide and 1.00 m tall with nothing to stand up: the loader's
Z-up normalisation must leave it alone.  Each quad is a separate mesh with its
own material and its own picture, which is what makes the engine build two
draw groups instead of one.

Each picture is a 2x2 PNG whose four texels are four different saturated
colours, so a drawn quad says exactly which corner of the picture its own
corner landed on: the uvs are (0, 1), (1, 1), (0, 0) and (1, 0) on the top-left,
top-right, bottom-left and bottom-right corners, the glTF-native reading where v
runs from the top.  The pictures travel as data: URIs, which is why the fixture
needs no sidecar file and why a damaged geometry byte shows up as a broken
model instead of a missing file.

Regenerate the fixture with:

    python3 tests/assets/make_model_uv.py
"""

import base64
import json
import struct
import sys
import zlib

FIXTURE = "tests/assets/model_uv.gltf"

# name -> (top-left, top-right, bottom-left, bottom-right) texels
PIC_A = ("#ff0000", "#00ff00", "#0000ff", "#ffff00")
PIC_B = ("#ff00ff", "#00ffff", "#ffffff", "#000000")


def _png(palleted):
    """Write a 2x2 colour-palette PNG and return its bytes.

    A palette (colour type 3) keeps the whole picture about a hundred bytes,
    which is what makes it reasonable to carry inside a base64 data URI.
    """
    palette = b"".join(bytes(int(c[i:i + 2], 16) for i in (1, 3, 5))
                       for c in palleted)
    # rows run top to bottom, so the indices spell the quad corners in the
    # order the uv table maps them to.
    raw = b"\x00\x00\x01" + b"\x00\x02\x03"      # top row: left texel first
    def chunk(kind, body):
        payload = kind + body
        return struct.pack(">I", len(body)) + payload + \
            struct.pack(">I", zlib.crc32(payload) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 3, 0, 0, 0))
            + chunk(b"PLTE", palette)
            + chunk(b"IDAT", zlib.compress(raw, 9))
            + chunk(b"IEND", b""))


def _floats(values):
    return struct.pack("<%dP".replace("P", "f") % len(values), *values)


def _octet_uri(payload):
    return "data:application/octet-stream;base64," + \
        base64.b64encode(payload).decode("ascii")


def _png_uri(payload):
    return "data:image/png;base64," + base64.b64encode(payload).decode("ascii")


def _quad(base):
    """One unit quad at x offset `base`; four corners TL, TR, BL, BR.

    The vertex order matches the sample points in tests/test_model3d.py, and
    the triangles wind counter-clockwise when seen from +Z so the engine's
    back-face culling keeps the face that points at the camera.
    """
    pos = _floats([base, 0.0, 0.0,   base + 1.0, 0.0, 0.0,
                   base, 1.0, 0.0,   base + 1.0, 1.0, 0.0])
    uv = _floats([0.0, 1.0,   1.0, 1.0,   0.0, 0.0,   1.0, 0.0])
    idx = struct.pack("<6H", 0, 1, 2, 1, 3, 2)
    return pos, uv, idx


def build():
    pos_a, uv_a, idx_a = _quad(0.0)
    pos_b, uv_b, idx_b = _quad(1.0)
    png_a, png_b = _png(PIC_A), _png(PIC_B)

    buffer_views, accessors = [], []
    offset = 0
    def view(data, target=None):
        nonlocal offset
        item = {"buffer": 0, "byteOffset": offset, "byteLength": len(data)}
        if target:
            item["target"] = target
        buffer_views.append(item)
        offset += len(data)
        return len(buffer_views) - 1
    def accessor(view_index, component, count, kind, minimum=None,
                 maximum=None):
        item = {"bufferView": view_index, "componentType": component,
                "count": count, "type": kind}
        if minimum is not None:
            item["min"] = minimum
            item["max"] = maximum
        accessors.append(item)
        return len(accessors) - 1

    # ARRAY_BUFFER views so the loader may (or may not) stage them on the GPU;
    # the index views carry the ELEMENT_ARRAY_BUFFER target the spec mentions.
    va_pos, va_uv, va_idx = (view(pos_a, 34962), view(uv_a, 34962),
                             view(idx_a, 34963))
    vb_pos, vb_uv, vb_idx = (view(pos_b, 34962), view(uv_b, 34962),
                             view(idx_b, 34963))
    a_pos_a = accessor(va_pos, 5126, 4, "VEC3", [0.0, 0.0, 0.0], [1.0, 1.0, 0.0])
    a_uv_a = accessor(va_uv, 5126, 4, "VEC2")
    a_idx_a = accessor(va_idx, 5123, 6, "SCALAR")
    a_pos_b = accessor(vb_pos, 5126, 4, "VEC3", [1.0, 0.0, 0.0], [2.0, 1.0, 0.0])
    a_uv_b = accessor(vb_uv, 5126, 4, "VEC2")
    a_idx_b = accessor(vb_idx, 5123, 6, "SCALAR")

    return {
        "asset": {"version": "2.0",
                  "generator": "tests/assets/make_model_uv.py"},
        "scene": 0,
        "scenes": [{"nodes": [0, 1]}],
        "nodes": [{"mesh": 0}, {"mesh": 1}],
        "meshes": [
            {"primitives": [{"attributes": {"POSITION": a_pos_a,
                                            "TEXCOORD_0": a_uv_a},
                             "indices": a_idx_a, "material": 0}]},
            {"primitives": [{"attributes": {"POSITION": a_pos_b,
                                            "TEXCOORD_0": a_uv_b},
                             "indices": a_idx_b, "material": 1}]},
        ],
        "materials": [
            {"name": "PicA", "pbrMetallicRoughness":
                {"baseColorTexture": {"index": 0}, "baseColorFactor":
                 [1.0, 1.0, 1.0, 1.0]}},
            {"name": "PicB", "pbrMetallicRoughness":
                {"baseColorTexture": {"index": 1}, "baseColorFactor":
                 [1.0, 1.0, 1.0, 1.0]}},
        ],
        # glTF 2.0 wants a material's texture index to name a textures entry,
        # and a textures entry is where the image reference and the sampler
        # live; a material that points straight at an image is the 1.x shape
        # this engine (rightly) refuses to guess at.  NEAREST on purpose: a
        # texel the size of half the quad would blur into its neighbour under
        # LINEAR wherever the sample is not dead-centre.
        "textures": [
            {"name": "PicAPic", "sampler": 0, "source": 0},
            {"name": "PicBPic", "sampler": 0, "source": 1},
        ],
        "samplers": [{"name": "Nearest", "magFilter": 9728, "minFilter": 9728}],
        "images": [{"uri": _png_uri(png_a), "mimeType": "image/png"},
                   {"uri": _png_uri(png_b), "mimeType": "image/png"}],
        "accessors": accessors,
        "bufferViews": buffer_views,
        "buffers": [{"uri": _octet_uri(pos_a + uv_a + idx_a + pos_b + uv_b +
                                       idx_b), "byteLength": offset}],
    }


def main():
    doc = build()
    text = json.dumps(doc, indent=2) + "\n"
    with open(FIXTURE, "wb") as handle:
        handle.write(text.encode("ascii"))
    print("wrote %s (%d bytes, self-contained: 2 quads, 2 pictures in data: "
          "URIs)" % (FIXTURE, len(text)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
