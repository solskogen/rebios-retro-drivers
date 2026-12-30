#!/usr/bin/env python3
"""
gen_xp64_inf.py - Generate NTamd64-decorated Windows XP x64 INF files from
existing *2k.inf templates with zero INF drift.

Usage:
  gen_xp64_inf.py <src_inf> <dst_inf>
"""

import os
import re
import sys


def convert_inf_to_xp64(text: str) -> str:
    has_ogl_icd = "igfxgl2k.dll=1" in text.lower()
    lines = text.splitlines()
    # First pass: inspect [Manufacturer] entries
    cur_sec = ""
    mfr_targets = {}  # base_sec_lower -> (base_sec_orig, has_ntx86_51)
    for raw in lines:
        st = raw.split(";", 1)[0].strip()
        if not st:
            continue
        if st.startswith("[") and st.endswith("]"):
            cur_sec = st[1:-1].strip().lower()
            continue
        if cur_sec == "manufacturer" and "=" in st:
            rhs = st.split("=", 1)[1]
            parts = [p.strip() for p in rhs.split(",") if p.strip()]
            if parts:
                base = parts[0]
                has_xp32 = any(p.lower() == "ntx86.5.1" for p in parts[1:])
                mfr_targets[base.lower()] = (base, has_xp32)

    out_lines = []
    cur_sec = ""
    skip_section = False
    for raw in lines:
        st = raw.split(";", 1)[0].strip()
        sec_m = re.match(r"^\[([^\]]+)\]\s*$", st)
        if sec_m:
            sec_name = sec_m.group(1).strip()
            sec_low = sec_name.lower()
            cur_sec = sec_low
            skip_section = False

            # Check if this is a models section to drop or rename
            if sec_low in mfr_targets:
                base, has_xp32 = mfr_targets[sec_low]
                if has_xp32:
                    # Drop undecorated base section (e.g. [AcpiDevices]); use .NTx86.5.1 -> .NTamd64
                    skip_section = True
                    continue
                else:
                    out_lines.append(f"[{sec_name}.NTamd64]")
                    continue

            if sec_low.endswith(".ntx86.5.1"):
                base_low = sec_low[: -len(".ntx86.5.1")]
                if base_low in mfr_targets and mfr_targets[base_low][1]:
                    orig_prefix = sec_name[: -len(".NTx86.5.1")]
                    out_lines.append(f"[{orig_prefix}.NTamd64]")
                    continue

            out_lines.append(raw)
            continue

        if skip_section:
            continue

        if has_ogl_icd:
            if cur_sec == "destinationdirs" and st.lower() == "igfx2k.copydll=11":
                out_lines.append(raw)
                out_lines.append("Igfx2k.CopyWow64=16425")
                continue
            if cur_sec == "sourcedisksfiles" and st.lower() == "igfxgl2k.dll=1":
                out_lines.append(raw)
                out_lines.append("igfxgl32.dll=1")
                continue
            if cur_sec == "igfx2k.install" and st.lower() == "copyfiles=igfx2k.copy,igfx2k.copydll":
                out_lines.append("CopyFiles=Igfx2k.Copy,Igfx2k.CopyDll,Igfx2k.CopyWow64")
                continue
            if cur_sec == "igfx2k.copydll" and st.lower().startswith("igfxgl2k.dll"):
                out_lines.append(raw)
                out_lines.append("")
                out_lines.append("[Igfx2k.CopyWow64]")
                out_lines.append("igfxgl2k.dll,igfxgl32.dll,,0x00000004")
                continue
            if cur_sec == "igfx2k.openglreg" and '"flags"' in st.lower():
                out_lines.append(raw)
                out_lines.extend([
                    'HKLM,"SOFTWARE\\Wow6432Node\\Microsoft\\Windows NT\\CurrentVersion\\OpenGLDrivers","igfxgl2k",%REG_SZ%,"igfxgl2k.dll"',
                    'HKLM,"SOFTWARE\\Wow6432Node\\Microsoft\\Windows NT\\CurrentVersion\\OpenGLDrivers\\igfxgl2k","Dll",%REG_SZ%,"igfxgl2k"',
                    'HKLM,"SOFTWARE\\Wow6432Node\\Microsoft\\Windows NT\\CurrentVersion\\OpenGLDrivers\\igfxgl2k","Version",%REG_DWORD%,2',
                    'HKLM,"SOFTWARE\\Wow6432Node\\Microsoft\\Windows NT\\CurrentVersion\\OpenGLDrivers\\igfxgl2k","DriverVersion",%REG_DWORD%,1',
                    'HKLM,"SOFTWARE\\Wow6432Node\\Microsoft\\Windows NT\\CurrentVersion\\OpenGLDrivers\\igfxgl2k","Flags",%REG_DWORD%,1',
                ])
                continue

        if cur_sec == "manufacturer" and st and "=" in st:
            lhs, rhs = raw.split("=", 1)
            rhs_code = rhs.split(";", 1)[0].strip()
            parts = [p.strip() for p in rhs_code.split(",") if p.strip()]
            if parts:
                out_lines.append(f"{lhs}={parts[0]},NTamd64")
                continue

        if cur_sec == "strings" and "=" in st:
            lhs, rhs = raw.split("=", 1)
            # Only touch display strings on RHS of [Strings] entries
            rhs = rhs.replace("Windows 2000", "Windows XP x64")
            rhs = rhs.replace("Win2k/XP", "XP x64")
            rhs = rhs.replace("Win2k", "XP x64")
            # Drop unused ACPI ID strings when omitting inbox XP/x64 devices
            if any(k in mfr_targets and mfr_targets[k][1] for k in mfr_targets):
                lhs_up = lhs.strip().upper()
                if lhs_up in (
                    "ACPI\\PNP0C0C.DEVICEDESC",
                    "ACPI\\PNP0C0E.DEVICEDESC",
                ):
                    continue
            out_lines.append(f"{lhs}={rhs}")
            continue

        out_lines.append(raw)

    return "\r\n".join(out_lines) + "\r\n"


def main() -> int:
    if len(sys.argv) != 3:
        print("Usage: gen_xp64_inf.py <src_inf> <dst_inf>", file=sys.stderr)
        return 1
    src, dst = sys.argv[1], sys.argv[2]
    with open(src, "r", encoding="utf-8", errors="replace") as f:
        text = f.read()
    converted = convert_inf_to_xp64(text)
    os.makedirs(os.path.dirname(os.path.abspath(dst)), exist_ok=True)
    with open(dst, "w", encoding="utf-8", newline="") as f:
        f.write(converted)
    return 0


if __name__ == "__main__":
    sys.exit(main())
