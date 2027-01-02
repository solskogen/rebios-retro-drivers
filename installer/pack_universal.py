#!/usr/bin/env python3
"""
pack_universal.py - Universal Multi-OS Board Installer Packer (UniLZ).

Concatenates a board's 4 verified per-OS sub-installers (Win98, NT4, Win2k/XP x86,
WinXP x64) into a single cross-deduplicated Long-Range LZ4 (UniLZ) stream and
emits universal_payload.h + universal_payload.c for installer/inst_universal.c.

Usage:
  pack_universal.py --board boards/<board>.json \
      <inst98.exe> <instnt4.exe> <inst2k.exe> <instxp64.exe> \
      <out_h> <out_c>
"""

import array
import json
import os
import struct
import sys
import zlib


def c_str(s: str) -> str:
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def _emit_len(out: bytearray, extra: int) -> None:
    while extra >= 255:
        out.append(255)
        extra -= 255
    out.append(extra)


def unilz_compress(data: bytes) -> bytes:
    """Compress `data` into UniLZ format (15-bit short + 31-bit long-range offsets)."""
    n = len(data)
    if n == 0:
        return b""

    mv = memoryview(data)
    out = bytearray()

    # Hash tables:
    #   ht4: 2^18 entries of recent 4-byte positions (for short <= 32767 matches)
    #   ht8: 2^19 entries of 8-byte positions across the entire multi-OS archive
    #        (deduplicates 760 KB OpenGL ICDs, winsinfo.exe, and shared cores!)
    HASH4_BITS = 18
    HASH4_MASK = (1 << HASH4_BITS) - 1
    HASH8_BITS = 19
    HASH8_MASK = (1 << HASH8_BITS) - 1

    ht4 = array.array("i", [-1]) * (1 << HASH4_BITS)
    ht8_a = array.array("i", [-1]) * (1 << HASH8_BITS)
    ht8_b = array.array("i", [-1]) * (1 << HASH8_BITS)

    anchor = 0
    ip = 0
    limit = n - 12  # keep safe tail for fast 4/8-byte peeks

    while ip < limit:
        v4 = struct.unpack_from("<I", mv, ip)[0]
        h4 = ((v4 * 2654435761) & 0xFFFFFFFF) >> (32 - HASH4_BITS)
        cand4 = ht4[h4]
        ht4[h4] = ip

        v8_lo, v8_hi = struct.unpack_from("<II", mv, ip)
        h8 = (((v8_lo ^ ((v8_hi * 2246822519) & 0xFFFFFFFF)) * 3266489917) & 0xFFFFFFFF) >> (
            32 - HASH8_BITS
        )
        cand8_a = ht8_a[h8]
        cand8_b = ht8_b[h8]
        if cand8_a != ip:
            ht8_b[h8] = cand8_a
            ht8_a[h8] = ip

        best_len = 0
        best_off = 0

        # 1. Check short-range 4-byte candidate (2-byte offset, min match 4)
        if cand4 >= 0:
            off = ip - cand4
            if 0 < off <= 0x7FFF and mv[cand4 : cand4 + 4] == mv[ip : ip + 4]:
                ml = 4
                max_ml = n - ip
                # Fast 64-bit / chunked comparison
                while ml + 64 <= max_ml and mv[cand4 + ml : cand4 + ml + 64] == mv[ip + ml : ip + ml + 64]:
                    ml += 64
                while ml + 8 <= max_ml and mv[cand4 + ml : cand4 + ml + 8] == mv[ip + ml : ip + ml + 8]:
                    ml += 8
                while ml < max_ml and mv[cand4 + ml] == mv[ip + ml]:
                    ml += 1
                best_len = ml
                best_off = off

        # 2. Check long-range 8-byte candidates across the entire archive (4-byte offset, min match 8)
        for cand8 in (cand8_a, cand8_b):
            if cand8 >= 0:
                off = ip - cand8
                if 0 < off <= 0x7FFFFFFF and mv[cand8 : cand8 + 8] == mv[ip : ip + 8]:
                    ml = 8
                    max_ml = n - ip
                    if best_len >= max_ml:
                        break
                    # Skip unless candidate can beat best_len at best_len
                    if best_len >= 8 and mv[cand8 + best_len - 1] != mv[ip + best_len - 1]:
                        continue
                    while ml + 256 <= max_ml and mv[cand8 + ml : cand8 + ml + 256] == mv[ip + ml : ip + ml + 256]:
                        ml += 256
                    while ml + 16 <= max_ml and mv[cand8 + ml : cand8 + ml + 16] == mv[ip + ml : ip + ml + 16]:
                        ml += 16
                    while ml < max_ml and mv[cand8 + ml] == mv[ip + ml]:
                        ml += 1
                    # Require at least +3 bytes advantage if switching from 2B to 4B offset
                    gain = ml - best_len
                    cost = (2 if off > 0x7FFF else 0) - (2 if best_off > 0x7FFF else 0)
                    if best_len == 0 or gain > cost:
                        best_len = ml
                        best_off = off

        if best_len == 0:
            ip += 1 + ((ip - anchor) >> 6)
            continue

        # Extend match backwards into uncommitted literals if possible
        while ip > anchor and ip > best_off and mv[ip - 1] == mv[ip - best_off - 1]:
            ip -= 1
            best_len += 1

        lit_len = ip - anchor
        ml_code = best_len - 4
        tok_lit = 15 if lit_len >= 15 else lit_len
        tok_ml = 15 if ml_code >= 15 else ml_code
        out.append((tok_lit << 4) | tok_ml)

        if lit_len >= 15:
            _emit_len(out, lit_len - 15)
        if lit_len > 0:
            out.extend(mv[anchor : anchor + lit_len])

        if best_off <= 0x7FFF:
            out.extend(struct.pack("<H", (best_off << 1) | 0))
        else:
            out.extend(struct.pack("<I", (best_off << 1) | 1))

        if ml_code >= 15:
            _emit_len(out, ml_code - 15)

        # Seed intermediate positions for long matches so subsequent OS payloads find interiors
        end_ip = ip + best_len
        step = 4 if best_len <= 128 else 16
        pos = ip + step
        while pos < min(end_ip, limit):
            sv4 = struct.unpack_from("<I", mv, pos)[0]
            ht4[((sv4 * 2654435761) & 0xFFFFFFFF) >> (32 - HASH4_BITS)] = pos
            sv8_lo, sv8_hi = struct.unpack_from("<II", mv, pos)
            sh8 = (((sv8_lo ^ ((sv8_hi * 2246822519) & 0xFFFFFFFF)) * 3266489917) & 0xFFFFFFFF) >> (
                32 - HASH8_BITS
            )
            prev_a = ht8_a[sh8]
            if prev_a != pos:
                ht8_b[sh8] = prev_a
                ht8_a[sh8] = pos
            pos += step

        ip = end_ip
        anchor = ip

    # Emit trailing literals block (no match follows when sp == src_len)
    lit_len = n - anchor
    if lit_len > 0:
        tok_lit = 15 if lit_len >= 15 else lit_len
        out.append(tok_lit << 4)
        if lit_len >= 15:
            _emit_len(out, lit_len - 15)
        out.extend(mv[anchor:n])

    return bytes(out)


def unilz_verify_decompress(src: bytes, expected_len: int) -> bytes:
    """Reference Python verifier matching installer/unilz.h bit-for-bit."""
    out = bytearray()
    sp = 0
    src_len = len(src)
    while sp < src_len:
        token = src[sp]
        sp += 1
        lit_len = token >> 4
        if lit_len == 15:
            while True:
                b = src[sp]
                sp += 1
                lit_len += b
                if b != 255:
                    break
        out.extend(src[sp : sp + lit_len])
        sp += lit_len
        if sp == src_len:
            break
        if (src[sp] & 1) == 0:
            offset = struct.unpack_from("<H", src, sp)[0] >> 1
            sp += 2
        else:
            offset = struct.unpack_from("<I", src, sp)[0] >> 1
            sp += 4
        assert 0 < offset <= len(out), f"invalid offset {offset} at dp={len(out)}"
        match_len = (token & 0x0F) + 4
        if (token & 0x0F) == 15:
            while True:
                b = src[sp]
                sp += 1
                match_len += b
                if b != 255:
                    break
        for _ in range(match_len):
            out.append(out[-offset])
    assert len(out) == expected_len, f"length mismatch {len(out)} != {expected_len}"
    return bytes(out)


def main() -> int:
    args = sys.argv[1:]
    board_path = None
    pos = []
    i = 0
    while i < len(args):
        if args[i] == "--board" and i + 1 < len(args):
            board_path = args[i + 1]
            i += 2
        else:
            pos.append(args[i])
            i += 1

    if not board_path or len(pos) != 6:
        print(
            "Usage: pack_universal.py --board boards/<b.json> "
            "<inst98> <instnt4> <inst2k> <instxp64> <out_h> <out_c>",
            file=sys.stderr,
        )
        return 1

    p98, pnt4, p2k, pxp64, out_h, out_c = pos
    with open(board_path, "r", encoding="utf-8") as f:
        board = json.load(f)

    slots = [
        ("OS_SLOT_WIN98", "Windows 98 / 98SE / Me", p98),
        ("OS_SLOT_NT4", "Windows NT 4.0", pnt4),
        ("OS_SLOT_WIN2K", "Windows 2000 SP4 / XP (32-bit)", p2k),
        ("OS_SLOT_WINXP64", "Windows XP x64 Edition (AMD64)", pxp64),
    ]

    combined = bytearray()
    meta = []
    for enum_name, label, path in slots:
        with open(path, "rb") as f:
            raw = f.read()
        off = len(combined)
        size = len(raw)
        crc = zlib.crc32(raw) & 0xFFFFFFFF
        combined.extend(raw)
        meta.append((enum_name, label, off, size, crc))

    raw_bytes = bytes(combined)
    comp_bytes = unilz_compress(raw_bytes)

    # Bit-exact roundtrip verification at build time!
    rt = unilz_verify_decompress(comp_bytes, len(raw_bytes))
    if rt != raw_bytes:
        print("pack_universal.py FATAL: UniLZ roundtrip mismatch!", file=sys.stderr)
        return 1

    os.makedirs(os.path.dirname(os.path.abspath(out_h)), exist_ok=True)
    os.makedirs(os.path.dirname(os.path.abspath(out_c)), exist_ok=True)

    exe_name = board["exe_name"]
    h_lines = [
        "/* Auto-generated by installer/pack_universal.py — do not edit manually. */",
        "#ifndef UNIVERSAL_PAYLOAD_H",
        "#define UNIVERSAL_PAYLOAD_H",
        "",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "",
        f"#define UNI_BOARD_ID       {c_str(board['id'])}",
        f"#define UNI_BOARD_NAME     {c_str(board['name'])}",
        f"#define UNI_BOARD_SOC      {c_str(board['soc'])}",
        f"#define UNI_EXE_NAME       {c_str(exe_name)}",
        f"#define UNI_TITLE          {c_str(board['name'] + ' Universal Retro Driver Installer')}",
        "",
        "#define OS_SLOT_WIN98      0u",
        "#define OS_SLOT_NT4        1u",
        "#define OS_SLOT_WIN2K      2u",
        "#define OS_SLOT_WINXP64    3u",
        "#define OS_SLOT_COUNT      4u",
        "",
        "typedef struct UNI_SLOT_META {",
        "    const char *label;",
        "    uint32_t    offset;",
        "    uint32_t    size;",
        "    uint32_t    crc32;",
        "} UNI_SLOT_META;",
        "",
        f"#define UNI_RAW_TOTAL_BYTES  {len(raw_bytes)}u",
        f"#define UNI_COMP_TOTAL_BYTES {len(comp_bytes)}u",
        "",
        "extern const UNI_SLOT_META g_UniSlots[OS_SLOT_COUNT];",
        "extern const uint8_t       g_UniCompData[UNI_COMP_TOTAL_BYTES];",
        "",
        "#endif /* UNIVERSAL_PAYLOAD_H */",
        "",
    ]

    with open(out_h, "w", encoding="utf-8") as fh:
        fh.write("\n".join(h_lines))

    c_lines = [
        "/* Auto-generated by installer/pack_universal.py — do not edit manually. */",
        '#include "universal_payload.h"',
        "",
        "const UNI_SLOT_META g_UniSlots[OS_SLOT_COUNT] = {",
    ]
    for _enum_name, label, off, size, crc in meta:
        c_lines.append(f"    {{ {c_str(label)}, {off}u, {size}u, 0x{crc:08X}u }},")
    c_lines.extend([
        "};",
        "",
        f"const uint8_t g_UniCompData[UNI_COMP_TOTAL_BYTES] = {{",
    ])
    for off in range(0, len(comp_bytes), 16):
        chunk = comp_bytes[off : off + 16]
        hexes = ", ".join(f"0x{b:02x}" for b in chunk)
        c_lines.append(f"    {hexes},")
    c_lines.extend(["};", ""])

    with open(out_c, "w", encoding="utf-8") as fc:
        fc.write("\n".join(c_lines))

    ratio = (len(comp_bytes) * 100.0 / len(raw_bytes)) if raw_bytes else 0.0
    print(
        f"pack_universal ({board['id']} -> {exe_name}): "
        f"{len(raw_bytes)} B -> {len(comp_bytes)} B ({ratio:.1f}%)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
