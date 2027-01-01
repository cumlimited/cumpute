#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""dmg-window.py VOLUME: how the Finder shows the disk image: icon view, background picture, the app beside Applications.

Writes VOLUME/.DS_Store; the picture must already be VOLUME/.background/background.tiff. The Finder is not asked, so a build
needs no permission to control it. A .DS_Store is a B-tree in a buddy-allocated file, all big-endian; one leaf is enough here.
"""
import ctypes
import plistlib
import struct
import sys

WINDOW = (200, 160, 768, 540)  # x, y, width, height with the title bar; the picture is 768x512 points
ICONS = {"Essplode.app": (206, 321), "Applications": (566, 321)}  # centers, on the line of the picture's arrow


def alias(volume, path):
    """An alias record: how the Finder remembers the picture, by volume and file and not by where it is mounted."""
    cs = ctypes.CDLL("/System/Library/Frameworks/CoreServices.framework/CoreServices")
    cs.GetHandleSize.restype = ctypes.c_long
    cs.GetHandleSize.argtypes = [ctypes.c_void_p]
    cs.FSNewAliasFromPath.restype = ctypes.c_int32
    cs.FSNewAliasFromPath.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint32, ctypes.c_void_p, ctypes.c_void_p]
    handle, folder = ctypes.POINTER(ctypes.c_void_p)(), ctypes.c_ubyte()
    err = cs.FSNewAliasFromPath(volume.encode(), path.encode(), 0, ctypes.byref(handle), ctypes.byref(folder))
    if err:
        sys.exit(f"dmg-window.py: no alias for {path} (error {err})")
    return without_image_path(ctypes.string_at(handle[0], cs.GetHandleSize(handle)))


def without_image_path(data):
    """The alias without its tag 20, where macOS records the disk image's own path, and so the home folder of whoever built it."""
    start = {2: 150, 3: 58}.get(struct.unpack_from(">H", data, 6)[0])  # the fixed part's size by version; tagged fields follow
    if start is None:
        sys.exit("dmg-window.py: unknown alias version")
    kept, at = data[:start], start
    while (tag := struct.unpack_from(">h", data, at)[0]) != -1:
        end = at + 4 + (struct.unpack_from(">H", data, at + 2)[0] + 1 & ~1)
        if tag != 20:
            kept += data[at:end]
        at = end
    kept += data[at:]
    return kept[:4] + struct.pack(">H", len(kept)) + kept[6:]


def record(name, key, kind, data):
    if kind == b"blob":
        data = struct.pack(">I", len(data)) + data
    return struct.pack(">I", len(name)) + name.encode("utf-16-be") + key + kind + data


def ds_store(records):
    """Block 0 is the allocator's own table, 1 the tree's header, 2 the leaf. Offsets do not count the first 4 bytes."""
    leaf = struct.pack(">II", 0, len(records)) + b"".join(records)
    if len(leaf) > 4096:
        sys.exit("dmg-window.py: the records do not fit in one node")
    blocks = [2048 | 11, 32 | 5, 4096 | 12]  # offset | log2(size)
    free = {6: [64], 7: [128], 8: [256], 9: [512], 10: [1024]}  # 0-32 is the file's header
    free.update({n: [1 << n] for n in range(13, 31)})
    table = struct.pack(">II", len(blocks), 0) + struct.pack(">256I", *blocks, *[0] * (256 - len(blocks)))
    table += struct.pack(">I", 1) + b"\x04DSDB" + struct.pack(">I", 1)
    for n in range(32):
        at = free.get(n, [])
        table += struct.pack(f">I{len(at)}I", len(at), *at)
    out = bytearray(4096 * 2)
    out[0:32] = b"Bud1" + struct.pack(">III", 2048, 2048, 2048) + bytes(16)
    out[32:52] = struct.pack(">IIIII", 2, 0, len(records), 1, 4096)
    out[2048:2048 + len(table)] = table
    out[4096:4096 + len(leaf)] = leaf
    return struct.pack(">I", 1) + bytes(out)


def main(volume):
    x, y, w, h = WINDOW
    window = {"WindowBounds": f"{{{{{x}, {y}}}, {{{w}, {h}}}}}", "SidebarWidth": 0, "ShowSidebar": False,
              "ContainerShowSidebar": False, "ShowToolbar": False, "ShowStatusBar": False, "ShowPathbar": False,
              "ShowTabView": False, "PreviewPaneVisibility": False}
    icons = {"viewOptionsVersion": 1, "backgroundType": 2, "backgroundImageAlias": alias(volume, volume + "/.background/background.tiff"),
             "backgroundColorRed": 1.0, "backgroundColorGreen": 1.0, "backgroundColorBlue": 1.0,
             "gridOffsetX": 0.0, "gridOffsetY": 0.0, "gridSpacing": 100.0, "scrollPositionX": 0.0, "scrollPositionY": 0.0,
             "arrangeBy": "none", "iconSize": 128.0, "textSize": 13.0, "labelOnBottom": True, "showIconPreview": True, "showItemInfo": False}
    binary = lambda d: plistlib.dumps(d, fmt=plistlib.FMT_BINARY)
    records = [record(".", b"bwsp", b"blob", binary(window)), record(".", b"icvl", b"type", b"icnv"),
               record(".", b"icvp", b"blob", binary(icons)), record(".", b"vSrn", b"long", struct.pack(">I", 1))]
    for name in sorted(ICONS, key=str.lower):  # the tree is ordered by name, then by key
        records.append(record(name, b"Iloc", b"blob", struct.pack(">II", *ICONS[name]) + b"\xff" * 6 + bytes(2)))
    with open(volume + "/.DS_Store", "wb") as f:
        f.write(ds_store(records))


if len(sys.argv) != 2:
    sys.exit(__doc__)
main(sys.argv[1].rstrip("/"))
