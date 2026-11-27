#!/usr/bin/env python3
"""Trim a Doom 1 IWAD (Freedoom: Phase 1) for the ESP32-P4 board.

The board reads its microSD at ~27 KB/s, so the WAD is cut to what one
episode needs and a P4HDRS lump is added with the header of every wall
patch and sprite (width, height, offsets and column table).  The P4 build
of Doom reads that one lump at start-up instead of reading every patch.

Kept: the maps of the chosen episodes; the textures their sidedefs use,
plus switches, animated textures and skies; the patches those textures
need; all flats, sprites, sounds and other graphics.  Dropped: other maps,
music (D_*), PC-speaker sounds (DP*).

  trim_wad.py IN.wad OUT.wad [--episodes 1] [--keep-music]
"""
import argparse
import struct
import sys

MAP_LUMPS = ("THINGS", "LINEDEFS", "SIDEDEFS", "VERTEXES", "SEGS",
             "SSECTORS", "NODES", "SECTORS", "REJECT", "BLOCKMAP")
# Texture names the engine looks up itself (p_spec.c animations, skies).
ANIM_TEXTURES = [
    ("BLODGR1", "BLODGR4"), ("SLADRIP1", "SLADRIP3"), ("BLODRIP1", "BLODRIP4"),
    ("FIREWALA", "FIREWALL"), ("GSTFONT1", "GSTFONT3"), ("FIRELAVA", "FIRELAV3"),
    ("FIREMAG1", "FIREMAG3"), ("FIREBLU1", "FIREBLU2"), ("ROCKRED1", "ROCKRED3"),
    ("BFALL1", "BFALL4"), ("SFALL1", "SFALL4"), ("WFALL1", "WFALL4"),
    ("DBRAIN1", "DBRAIN4"),
]
SKIES = ("SKY1", "SKY2", "SKY3", "SKY4")


def name8(b):
    return b.split(b"\0", 1)[0].decode("latin1").upper()


def read_wad(path):
    with open(path, "rb") as f:
        data = f.read()
    ident, n, off = struct.unpack_from("<4sii", data, 0)
    if ident != b"IWAD":
        sys.exit(f"{path}: not an IWAD ({ident!r})")
    lumps = []
    for i in range(n):
        pos, size, nm = struct.unpack_from("<ii8s", data, off + 16 * i)
        lumps.append([name8(nm), data[pos:pos + size]])
    return lumps


def parse_textures(blob):
    n = struct.unpack_from("<i", blob, 0)[0]
    offs = struct.unpack_from(f"<{n}i", blob, 4)
    out = []
    for o in offs:
        nm, masked, w, h, obs, pc = struct.unpack_from("<8sihhih", blob, o)
        patches = [struct.unpack_from("<hhhhh", blob, o + 22 + 10 * k) for k in range(pc)]
        out.append((name8(nm), blob[o:o + 22 + 10 * pc], patches))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("inp")
    ap.add_argument("out")
    ap.add_argument("--episodes", default="1", help="e.g. 1 or 12")
    ap.add_argument("--keep-music", action="store_true")
    a = ap.parse_args()
    eps = set(a.episodes)

    lumps = read_wad(a.inp)
    names = [l[0] for l in lumps]

    # Maps: an ExMy marker followed by its map lumps.
    keep = [True] * len(lumps)
    used_tex = set()
    i = 0
    while i < len(lumps):
        nm = names[i]
        if len(nm) == 4 and nm[0] == "E" and nm[2] == "M" and nm[1].isdigit():
            j = i + 1
            while j < len(lumps) and names[j] in MAP_LUMPS:
                j += 1
            if nm[1] not in eps:
                for k in range(i, j):
                    keep[k] = False
            else:
                for k in range(i + 1, j):
                    if names[k] == "SIDEDEFS":
                        sd = lumps[k][1]
                        for s in range(0, len(sd) - 29, 30):
                            for t in struct.unpack_from("<8s8s8s", sd, s + 4):
                                used_tex.add(name8(t))
            i = j
            continue
        if (nm.startswith("D_") and not a.keep_music) or nm.startswith("DP"):
            keep[i] = False
        i += 1

    # Attract-mode demos recorded on dropped episodes would end the game
    # with an error when they come up: play the first kept demo instead.
    demos = [k for k, nm in enumerate(names) if nm.startswith("DEMO") and len(lumps[k][1]) > 3]
    good = [k for k in demos if chr(ord("0") + lumps[k][1][2]) in eps]
    for k in demos:
        if k not in good and good:
            lumps[k][1] = lumps[good[0]][1]
            print(f"{names[k]}: episode {lumps[k][1][2]} demo replaced by {names[good[0]]}")

    pnames_blob = lumps[names.index("PNAMES")][1]
    npn = struct.unpack_from("<i", pnames_blob, 0)[0]
    pnames = [name8(pnames_blob[4 + 8 * k:12 + 8 * k]) for k in range(npn)]

    textures = parse_textures(lumps[names.index("TEXTURE1")][1])
    if "TEXTURE2" in names:
        textures += parse_textures(lumps[names.index("TEXTURE2")][1])
    tex_names = [t[0] for t in textures]

    want = set(used_tex) | set(SKIES)
    want |= {t for t in tex_names if t.startswith("SW1") or t.startswith("SW2")}
    for first, last in ANIM_TEXTURES:
        if first in tex_names and last in tex_names:
            want.update(tex_names[tex_names.index(first):tex_names.index(last) + 1])
    want.discard("-")
    missing = sorted(t for t in used_tex if t != "-" and t not in tex_names)
    if missing:
        print("warning: maps use textures not in TEXTURE1/2:", missing)

    # Texture 0 stays first: the engine treats index 0 as "no texture".
    kept_tex = [textures[0]] + [t for t in textures[1:] if t[0] in want]

    # New PNAMES with only the patches those textures use.
    new_pn, pn_index = [], {}
    rebuilt = []
    for nm, raw, patches in kept_tex:
        out = bytearray(raw[:22])
        for (ox, oy, p, sd, cm) in patches:
            pn = pnames[p]
            if pn not in pn_index:
                pn_index[pn] = len(new_pn)
                new_pn.append(pn)
            out += struct.pack("<hhhhh", ox, oy, pn_index[pn], sd, cm)
        rebuilt.append(bytes(out))
    tex_blob = bytearray(struct.pack("<i", len(rebuilt)))
    base = 4 + 4 * len(rebuilt)
    offs = []
    for r in rebuilt:
        offs.append(base)
        base += len(r)
    tex_blob += struct.pack(f"<{len(offs)}i", *offs)
    for r in rebuilt:
        tex_blob += r
    pn_blob = struct.pack("<i", len(new_pn)) + b"".join(
        n.encode("latin1").ljust(8, b"\0") for n in new_pn)

    # Patch lumps: keep only those in the new PNAMES (inside P*_START/END).
    in_p = in_s = False
    for k, nm in enumerate(names):
        if nm in ("P_START", "PP_START"):
            in_p = True
        elif nm in ("P_END", "PP_END"):
            in_p = False
        elif nm in ("S_START", "SS_START"):
            in_s = True
        elif nm in ("S_END", "SS_END"):
            in_s = False
        elif in_p and not nm.endswith("_START") and not nm.endswith("_END"):
            if nm not in pn_index:
                keep[k] = False
        if nm == "TEXTURE2":
            keep[k] = False
        if nm == "TEXTURE1":
            lumps[k][1] = bytes(tex_blob)
        if nm == "PNAMES":
            lumps[k][1] = pn_blob

    out_lumps = [l for k, l in enumerate(lumps) if keep[k]]
    missing_p = [p for p in new_pn if p not in {l[0] for l in out_lumps}]
    if missing_p:
        sys.exit(f"patches named in PNAMES but not in the WAD: {missing_p[:10]}")

    # P4HDRS: header of every patch and sprite, by lump number in OUT.
    # Record: lumpnum u16, length u16, then the bytes: width, height,
    # leftoffset, topoffset (4 x i16) and width x u32 column offsets.
    recs = bytearray()
    count = 0
    in_p = in_s = False
    for k, (nm, blob) in enumerate(out_lumps):
        if nm in ("P_START", "PP_START"):
            in_p = True; continue
        if nm in ("P_END", "PP_END"):
            in_p = False; continue
        if nm in ("S_START", "SS_START"):
            in_s = True; continue
        if nm in ("S_END", "SS_END"):
            in_s = False; continue
        if not (in_p or in_s) or nm.endswith("_START") or nm.endswith("_END"):
            continue
        if len(blob) < 8:
            continue
        w = struct.unpack_from("<h", blob, 0)[0]
        hl = 8 + 4 * w if in_p else 8
        hdr = blob[:hl]
        recs += struct.pack("<HH", k, len(hdr)) + hdr
        count += 1
    p4 = struct.pack("<4sI", b"P4H1", count) + bytes(recs)
    out_lumps.append(["P4HDRS", p4])

    # Write the WAD: header, lump data, directory.
    body = bytearray()
    dirent = bytearray()
    pos = 12
    for nm, blob in out_lumps:
        dirent += struct.pack("<ii8s", pos, len(blob), nm.encode("latin1"))
        body += blob
        pos += len(blob)
    with open(a.out, "wb") as f:
        f.write(struct.pack("<4sii", b"IWAD", len(out_lumps), pos))
        f.write(body)
        f.write(dirent)

    print(f"{a.inp}: {len(lumps)} lumps -> {a.out}: {len(out_lumps)} lumps, "
          f"{(pos + len(dirent)) / 1e6:.2f} MB")
    print(f"textures {len(textures)} -> {len(kept_tex)}, patches {npn} -> {len(new_pn)}, "
          f"P4HDRS {count} headers, {len(p4) / 1024:.0f} KB")


if __name__ == "__main__":
    main()
