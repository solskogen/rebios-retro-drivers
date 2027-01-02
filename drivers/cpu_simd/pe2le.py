#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
pe2le.py - Convert a 32-bit flat PE image (MinGW i686) into a single-object
           LCOD Windows 9x LE VxD accepted by both VMM32's real-mode static
           loader and VXDLDR's protected-mode dynamic loader.

Adapted from ages2001/WINSIMD (SRC/scripts/pe2le.py + lewrite.py, GPL-3.0):
  Copyright (C) 2025-2026 ages2001 (https://github.com/ages2001/WINSIMD)
  Copyright (C) 2026 ReBIOS Retro Drivers contributors

Key Win9x VMM32 real-mode static loader invariants:
  1. Single preloaded object (class 'LCOD', flags 0x2047 = R|W|X|PRELOAD|BIG),
     with LE header npreload (+0x84) == npages and 0x200-aligned data_pages_off.
  2. DDB carries the SDK 4.0 tail ('Prev', 0x50, 'Rsv1'..'Rsv3') and is
     exported at ordinal 1.
"""

import struct
import sys

PAGESZ = 0x1000
DATA_ALIGN = 0x200
LCOD_FLAGS = 0x2047  # READABLE(1) | WRITABLE(2) | EXECUTABLE(4) | PRELOAD(0x40) | BIG(0x2000)
MOD_FLAGS = 0x00038000


def make_fixrec(src_off: int, target: int) -> bytes:
    if target < 0x10000:
        return bytes([0x07, 0x00]) + struct.pack("<h", src_off) + bytes([1]) + struct.pack("<H", target)
    return bytes([0x07, 0x10]) + struct.pack("<h", src_off) + bytes([1]) + struct.pack("<I", target)


def write_single_object_le(
    dos: bytes,
    img_data: bytes,
    obj_vsize: int,
    obj_flags: int,
    resnames: bytes,
    entry: bytes,
    per_page_fixups: list[bytes],
    nonres: bytes,
    devid: int = 0,
    ddkver: int = 0x0400,
) -> bytes:
    le_off = len(dos)
    hdr_sz = 0xC4
    npages = max(1, (len(img_data) + PAGESZ - 1) // PAGESZ)
    if len(per_page_fixups) != npages:
        raise ValueError(f"fixup page count {len(per_page_fixups)} != npages {npages}")

    plist = [img_data[k * PAGESZ : (k + 1) * PAGESZ] for k in range(npages)]
    objtab = struct.pack("<IIIII", obj_vsize, 0, obj_flags, 1, npages) + b"LCOD"
    pagemap = b"".join(bytes([0, (i >> 8) & 0xFF, i & 0xFF, 0]) for i in range(1, npages + 1))

    fpt = bytearray()
    frt = bytearray()
    for rec in per_page_fixups:
        fpt += struct.pack("<I", len(frt))
        frt += rec
    fpt += struct.pack("<I", len(frt))

    o_objtab = hdr_sz
    o_pagemap = o_objtab + len(objtab)
    o_res = o_pagemap + len(pagemap)
    o_ent = o_res + len(resnames)
    o_fpt = o_ent + len(entry)
    o_frt = o_fpt + len(fpt)
    o_imp = o_frt + len(frt)

    loader = objtab + pagemap + resnames + entry + bytes(fpt) + bytes(frt)
    buf = bytearray(dos) + bytearray(hdr_sz) + loader
    dpo = ((len(buf) + DATA_ALIGN - 1) // DATA_ALIGN) * DATA_ALIGN
    buf += b"\x00" * (dpo - len(buf))

    for idx, page in enumerate(plist):
        buf += page if idx == npages - 1 else page.ljust(PAGESZ, b"\x00")
    last_page_sz = len(plist[-1])

    nro = len(buf)
    buf += nonres

    hdr = bytearray(hdr_sz)
    hdr[0:2] = b"LE"
    struct.pack_into("<HH", hdr, 0x08, 2, 4)        # CPU=386+, OS=Windows 386 (4)
    struct.pack_into("<II", hdr, 0x10, MOD_FLAGS, npages)
    struct.pack_into("<II", hdr, 0x28, PAGESZ, last_page_sz)
    struct.pack_into("<I", hdr, 0x30, o_imp - o_fpt)
    struct.pack_into("<I", hdr, 0x38, o_fpt - o_objtab)
    struct.pack_into("<II", hdr, 0x40, o_objtab, 1)  # 1 LCOD object
    struct.pack_into("<I", hdr, 0x48, o_pagemap)
    struct.pack_into("<II", hdr, 0x58, o_res, o_ent)
    struct.pack_into("<II", hdr, 0x68, o_fpt, o_frt)
    struct.pack_into("<I", hdr, 0x70, o_imp)
    struct.pack_into("<I", hdr, 0x78, o_imp)
    struct.pack_into("<II", hdr, 0x80, dpo, npages)  # npreload = npages
    struct.pack_into("<II", hdr, 0x88, nro, len(nonres))
    struct.pack_into("<HH", hdr, 0xC0, devid, ddkver)

    buf[le_off : le_off + hdr_sz] = hdr
    return bytes(buf)


def convert_pe_to_le(src_path: str, out_path: str) -> None:
    with open(src_path, "rb") as f:
        pe = f.read()

    lfa = struct.unpack_from("<I", pe, 0x3C)[0]
    if pe[lfa : lfa + 4] != b"PE\x00\x00":
        raise ValueError(f"{src_path}: missing PE signature")
    machine, nsec, _, _, _, optsz, _ = struct.unpack_from("<HHIIIHH", pe, lfa + 4)
    if machine != 0x014C:
        raise ValueError(f"{src_path}: expected i386 PE (0x14c), got 0x{machine:x}")
    opt = lfa + 24
    if struct.unpack_from("<H", pe, opt)[0] != 0x010B:
        raise ValueError(f"{src_path}: expected PE32 optional header")

    imagebase = struct.unpack_from("<I", pe, opt + 28)[0]
    import_rva, import_sz = struct.unpack_from("<II", pe, opt + 96 + 1 * 8)
    reloc_rva, reloc_sz = struct.unpack_from("<II", pe, opt + 96 + 5 * 8)

    secs = []
    for i in range(nsec):
        o = opt + optsz + i * 40
        name = pe[o : o + 8].rstrip(b"\x00").decode("ascii", errors="replace")
        vsz, va, rsz, rptr = struct.unpack_from("<IIII", pe, o + 8)
        secs.append((name, va, vsz, rsz, rptr))

    def rva_to_off(rva: int) -> int:
        for _, va, vsz, rsz, rptr in secs:
            span = max(vsz, rsz)
            if va <= rva < va + span:
                return rptr + (rva - va)
        raise ValueError(f"RVA 0x{rva:x} not mapped in sections")

    if import_sz != 0 and import_rva != 0:
        imp_off = rva_to_off(import_rva)
        if pe[imp_off : imp_off + 20] != b"\x00" * 20:
            raise ValueError(f"{src_path}: VxD PE image must have 0 DLL imports (import_rva=0x{import_rva:x})")

    skip_secs = {".reloc", ".edata", ".idata"}
    body = [s for s in secs if s[0] not in skip_secs and not s[0].startswith("/")]
    if not body:
        raise ValueError(f"{src_path}: no loadable sections found")

    start = min(s[1] for s in body)
    vsize_total = max(s[1] + max(s[2], s[3]) for s in body) - start
    # Trim trailing zero-only BSS bytes off physical file pages while keeping
    # full virtual size in the LE object table? No: VMM preloads npages based
    # on object pages, so keep all pages explicit in the image (~12 KB total).
    img = bytearray(vsize_total)
    for name, va, vsz, rsz, rptr in body:
        if rsz > 0 and rptr > 0:
            n = min(rsz, vsz) if vsz else rsz
            img[va - start : va - start + n] = pe[rptr : rptr + n]

    relocs = []
    if reloc_sz:
        p = rva_to_off(reloc_rva)
        end_p = p + reloc_sz
        while p + 8 <= end_p:
            page_rva, bsz = struct.unpack_from("<II", pe, p)
            if bsz < 8:
                break
            count = (bsz - 8) // 2
            for k in range(count):
                ent = struct.unpack_from("<H", pe, p + 8 + 2 * k)[0]
                typ, off = ent >> 12, ent & 0xFFF
                if typ == 0:
                    continue
                if typ != 3:
                    raise ValueError(f"{src_path}: unsupported PE reloc type {typ}")
                flat_off = page_rva + off - start
                if 0 <= flat_off <= len(img) - 4:
                    relocs.append(flat_off)
            p += bsz

    npages = max(1, (len(img) + PAGESZ - 1) // PAGESZ)
    recs = [bytearray() for _ in range(npages)]

    for f in sorted(set(relocs)):
        val = struct.unpack_from("<I", img, f)[0]
        target = val - imagebase - start
        if not (0 <= target < vsize_total):
            raise ValueError(
                f"{src_path}: reloc at +0x{f:x} points outside LCOD (0x{val:x} -> 0x{target:x})"
            )
        struct.pack_into("<I", img, f, target)
        pg, po = divmod(f, PAGESZ)
        recs[pg] += make_fixrec(po, target)
        if po > PAGESZ - 4:
            recs[pg + 1] += make_fixrec(po - PAGESZ, target)

    # Locate SDK 4.0 WINSIMD_DDB ('WINSIMD ' at +0x0C, 'verP' at +0x3C, 0x50 at +0x40)
    pos = 0
    ddb_off = -1
    while True:
        idx = img.find(b"WINSIMD ", pos)
        if idx < 0:
            break
        cand = idx - 0x0C
        if (
            cand >= 0
            and (cand % 4) == 0
            and cand + 0x50 <= len(img)
            and img[cand + 0x3C : cand + 0x40] == b"verP"
            and struct.unpack_from("<I", img, cand + 0x40)[0] == 0x50
        ):
            ddb_off = cand
            break
        pos = idx + 1
    if ddb_off < 0:
        raise ValueError(f"{src_path}: could not locate SDK 4.0 WINSIMD_DDB")

    msg = b"Windows 9x VxD.\r\n$"
    dos_code = bytes([0x0E, 0x1F, 0xBA, 0x0E, 0x00, 0xB4, 0x09, 0xCD, 0x21, 0xB8, 0x01, 0x4C, 0xCD, 0x21]) + msg
    mz = bytearray(0x40)
    struct.pack_into("<2sHHHHHHHHHHHHH", mz, 0, b"MZ", 0x80, 1, 0, 4, 0x10, 0xFFFF, 0, 0xB8, 0, 0, 0, 0x40, 0)
    struct.pack_into("<I", mz, 0x3C, 0x80)
    dos = (bytes(mz) + dos_code).ljust(0x80, b"\x00")

    resn = bytes([7]) + b"WINSIMD" + struct.pack("<H", 0) + b"\x00"
    ent = bytes([1, 3]) + struct.pack("<H", 1) + bytes([3]) + struct.pack("<I", ddb_off) + b"\x00"
    nonres = bytes([0x17]) + b"WINSIMD Virtual Device " + struct.pack("<H", 0) + b"\x00"

    le_bytes = write_single_object_le(
        dos=dos,
        img_data=bytes(img),
        obj_vsize=vsize_total,
        obj_flags=LCOD_FLAGS,
        resnames=resn,
        entry=ent,
        per_page_fixups=[bytes(r) for r in recs],
        nonres=nonres,
        devid=0,
        ddkver=0x0400,
    )
    with open(out_path, "wb") as f:
        f.write(le_bytes)


def main() -> int:
    if len(sys.argv) != 3:
        print("Usage: pe2le.py <in_vxd.dll> <out.vxd>", file=sys.stderr)
        return 1
    convert_pe_to_le(sys.argv[1], sys.argv[2])
    return 0


if __name__ == "__main__":
    sys.exit(main())
