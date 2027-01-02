#!/usr/bin/env python3
"""Generate compile_commands.json for clangd / clang-tidy / clang --analyze.

Uses Clang cross-target flags matching the MinGW-w64 XP x64 (AMD64) and Win98/x86
build rules in Makefile. Open Watcom 16-bit Win98 files are excluded.
"""

import glob
import json
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

XP64_COMMON = [
    "clang",
    "--target=x86_64-w64-mingw32",
    "-std=gnu23",
    "-O2",
    "-Wall",
    "-Wextra",
    "-Wno-unused-parameter",
    "-Wno-unknown-pragmas",
    "-fno-builtin",
    "-ffreestanding",
    "-mno-red-zone",
    "-mno-mmx",
    "-mno-80387",
    "-D_AMD64_=1",
    "-D_WIN64",
    "-DWIN2K",
    "-DWINXP64",
    f"-I{ROOT}/buildxp64/fix_inc",
    "-isystem", "/usr/x86_64-w64-mingw32/include/ddk",
    "-isystem", "/usr/x86_64-w64-mingw32/include",
    f"-I{ROOT}/common",
    f"-I{ROOT}/common/hwcore",
]

X86_WIN98_COMMON = [
    "clang",
    "--target=i686-w64-mingw32",
    "-std=gnu23",
    "-O2",
    "-Wall",
    "-Wextra",
    "-Wno-unused-parameter",
    "-Wno-unknown-pragmas",
    "-fno-builtin",
    "-ffreestanding",
    "-march=i586",
    "-D_X86_=1",
    f"-I{ROOT}/build/fix_inc",
    "-isystem", "/usr/i686-w64-mingw32/include/ddk",
    "-isystem", "/usr/i686-w64-mingw32/include",
    f"-I{ROOT}/common",
    f"-I{ROOT}/common/hwcore",
]

# Open Watcom 16-bit / VxD files (not parseable by Clang)
WATCOM_EXCLUDES = {
    "drivers/usb_storage/usbmsc98.c",
}


def is_watcom_file(rel: str) -> bool:
    if rel in WATCOM_EXCLUDES:
        return True
    if rel.startswith("drivers/display_igfx/") and rel != "drivers/display_igfx/vmhal9x.c":
        return True
    return False


def build_entries() -> list[dict]:
    entries: list[dict] = []

    def add(rel: str, args: list[str]) -> None:
        abs_path = os.path.join(ROOT, rel)
        if not os.path.isfile(abs_path):
            return
        entries.append({
            "directory": ROOT,
            "file": abs_path,
            "arguments": args + ["-c", abs_path],
        })

    # Shared hwcore + CRT (analyzed under XP x64 AMD64)
    for path in sorted(glob.glob(os.path.join(ROOT, "common/hwcore/*.c"))):
        rel = os.path.relpath(path, ROOT)
        add(rel, XP64_COMMON)
    add("common/win98_crt.c", XP64_COMMON)

    # All drivers
    for path in sorted(glob.glob(os.path.join(ROOT, "drivers/*/*.c"))):
        rel = os.path.relpath(path, ROOT)
        if is_watcom_file(rel):
            continue
        if rel == "drivers/usb_storage/usbstor98.c":
            add(rel, X86_WIN98_COMMON)
        elif rel == "drivers/audio_hda/hdant4.c":
            add(rel, X86_WIN98_COMMON + ["-DWIN2K", "-DWINNT4"])
        elif rel == "drivers/audio_hda/hdant4_dll.c":
            add(rel, [
                "clang", "--target=i686-w64-mingw32", "-O2", "-Wall", "-Wextra",
                "-Wno-unused-parameter", "-fno-builtin", "-ffreestanding", "-march=i586",
                "-D_X86_=1",
                "-isystem", "/usr/i686-w64-mingw32/include",
                f"-I{ROOT}/drivers/audio_hda",
            ])
        elif rel == "drivers/display_igfx/vmhal9x.c":
            add(rel, [
                "clang", "--target=i686-w64-mingw32", "-std=gnu23", "-O2", "-Wall", "-Wextra",
                "-Wno-unused-parameter", "-fno-builtin", "-march=i586", "-D_X86_=1",
                "-isystem", "/usr/i686-w64-mingw32/include",
                f"-I{ROOT}/drivers/display_igfx",
                f"-I{ROOT}/drivers/display_igfx2k",
            ])
        elif rel == "drivers/display_igfx2k/igfxnt4d.c":
            add(rel, [
                "clang", "--target=i686-w64-mingw32", "-O2", "-Wall", "-Wextra",
                "-Wno-unused-parameter", "-fno-builtin", "-ffreestanding",
                "-march=i586", "-mno-mmx", "-mno-80387",
                "-D_X86_=1", "-DWINNT4",
                "-isystem", "/usr/i686-w64-mingw32/include",
                f"-I{ROOT}/common",
                f"-I{ROOT}/drivers/display_igfx2k/inc",
                f"-I{ROOT}/drivers/display_igfx2k",
            ])
        elif rel.startswith("drivers/opengl_nt4/"):
            flags = [
                "clang", "--target=i686-w64-mingw32", "-O2", "-Wall", "-Wextra",
                "-Wno-unused-parameter", "-fno-builtin", "-ffreestanding", "-march=i586",
                "-D_X86_=1", "-DWINNT4",
                "-isystem", "/usr/i686-w64-mingw32/include",
                f"-I{ROOT}/drivers/opengl_nt4",
            ]
            if rel == "drivers/opengl_nt4/igfxgl_sse2.c":
                flags.append("-msse2")
            elif rel == "drivers/opengl_nt4/igfxgl_sse41.c":
                flags.append("-msse4.1")
            elif rel == "drivers/opengl_nt4/igfxgl_avx2.c":
                flags.extend(["-mavx2", "-mfma"])
            elif rel == "drivers/opengl_nt4/igfxgl_mmx.c":
                flags.extend(["-mmmx", "-mno-sse", "-mno-sse2"])
            add(rel, flags)
        elif rel.startswith("drivers/cpu_simd/"):
            if rel == "drivers/cpu_simd/winsinfo.c":
                add(rel, [
                    "clang", "--target=i686-w64-mingw32", "-O2", "-Wall", "-Wextra",
                    "-Wno-unused-parameter", "-fno-builtin", "-ffreestanding", "-march=i586",
                    "-D_X86_=1",
                    "-isystem", "/usr/i686-w64-mingw32/include",
                    f"-I{ROOT}/drivers/cpu_simd",
                ])
            elif rel == "drivers/cpu_simd/winsimd_vxd.c":
                add(rel, [
                    "clang", "--target=i686-w64-mingw32", "-std=gnu23", "-O2", "-Wall", "-Wextra",
                    "-Wno-unused-parameter", "-fno-builtin", "-ffreestanding", "-march=i586",
                    "-mno-mmx", "-mno-sse", "-mno-sse2", "-mno-80387",
                    "-D_X86_=1", "-DWINSIMD_VXD=1",
                    "-isystem", "/usr/i686-w64-mingw32/include",
                    f"-I{ROOT}/drivers/cpu_simd",
                ])
            else:
                add(rel, [
                    "clang", "--target=i686-w64-mingw32", "-std=gnu23", "-O2", "-Wall", "-Wextra",
                    "-Wno-unused-parameter", "-fno-builtin", "-ffreestanding", "-march=i586",
                    "-mno-mmx", "-mno-sse", "-mno-sse2", "-mno-80387",
                    "-D_X86_=1", "-DWIN2K", "-DWINNT4",
                    "-isystem", "/usr/i686-w64-mingw32/include/ddk",
                    "-isystem", "/usr/i686-w64-mingw32/include",
                    f"-I{ROOT}/drivers/cpu_simd",
                ])
        elif rel.startswith("drivers/display_igfx2k/"):
            add(rel, XP64_COMMON + [f"-I{ROOT}/drivers/display_igfx2k/inc"])
        else:
            add(rel, XP64_COMMON)

    # Installers (analyzed against generated x2l board headers)
    add("installer/inst98.c", [
        "clang", "--target=i686-w64-mingw32", "-O2", "-Wall", "-Wextra",
        "-Wno-unused-parameter", "-fno-builtin", "-ffreestanding", "-march=i586",
        "-D_X86_=1",
        "-isystem", "/usr/i686-w64-mingw32/include",
        f"-I{ROOT}/build/boards/x2l/win98",
    ])
    add("installer/inst2k.c", [
        "clang", "--target=x86_64-w64-mingw32", "-O2", "-Wall", "-Wextra",
        "-Wno-unused-parameter", "-fno-builtin", "-ffreestanding",
        "-D_AMD64_=1", "-D_WIN64", "-DWINXP64",
        "-isystem", "/usr/x86_64-w64-mingw32/include",
        f"-I{ROOT}/common",
        f"-I{ROOT}/installer",
        f"-I{ROOT}/build/boards/x2l/winxp64",
    ])
    add("installer/instnt4.c", [
        "clang", "--target=i686-w64-mingw32", "-O2", "-Wall", "-Wextra",
        "-Wno-unused-parameter", "-fno-builtin", "-ffreestanding", "-march=i586",
        "-D_X86_=1",
        "-isystem", "/usr/i686-w64-mingw32/include",
        f"-I{ROOT}/common",
        f"-I{ROOT}/installer",
        f"-I{ROOT}/build/boards/x2l/nt4",
    ])
    add("installer/inst_universal.c", [
        "clang", "--target=i686-w64-mingw32", "-O2", "-Wall", "-Wextra",
        "-Wno-unused-parameter", "-fno-builtin", "-ffreestanding", "-march=i586",
        "-D_X86_=1",
        "-isystem", "/usr/i686-w64-mingw32/include",
        f"-I{ROOT}/installer",
        f"-I{ROOT}/build/boards/x2l/universal",
    ])

    # Host tests
    add("tests/host/test_d3d_rast.c", [
        "clang", "-O2", "-g", "-Wall", "-Wextra", f"-I{ROOT}/drivers/display_igfx2k",
    ])
    add("tests/host/test_rebios_mtrr.c", [
        "clang", "-O2", "-g", "-Wall", "-Wextra", f"-I{ROOT}/common",
    ])
    add("tests/host/test_hdant4_synth.c", [
        "clang", "-O2", "-g", "-Wall", "-Wextra", f"-I{ROOT}/drivers/audio_hda",
    ])
    add("tests/host/test_hdant4_ring.c", [
        "clang", "-O2", "-g", "-Wall", "-Wextra", f"-I{ROOT}/drivers/audio_hda",
    ])
    add("tests/host/test_igfxnt4d_clip.c", [
        "clang", "-O2", "-g", "-Wall", "-Wextra", f"-I{ROOT}/common",
    ])
    add("tests/host/test_igfxgl_rast.c", [
        "clang", "-O2", "-g", "-Wall", "-Wextra", "-D__IGFXGL_HOST_TEST__=1",
        f"-I{ROOT}/drivers/opengl_nt4",
    ])
    add("tests/host/test_sdhci_hs.c", [
        "clang", "-O2", "-g", "-Wall", "-Wextra", "-DOSAL_MOCK_MMIO",
        f"-I{ROOT}/common/hwcore",
    ])
    add("tests/host/test_nvme_core.c", [
        "clang", "-O2", "-g", "-Wall", "-Wextra", "-DOSAL_MOCK_MMIO",
        f"-I{ROOT}/common/hwcore",
    ])
    add("tests/host/test_vmhal9x.c", [
        "clang", "--target=i686-w64-mingw32", "-O2", "-Wall", "-Wextra",
        "-Wno-unused-parameter", "-march=i586", "-D_X86_=1",
        "-isystem", "/usr/i686-w64-mingw32/include",
        f"-I{ROOT}/drivers/display_igfx",
        f"-I{ROOT}/drivers/display_igfx2k",
    ])
    add("tests/host/test_winsimd_core.c", [
        "clang", "-O2", "-g", "-Wall", "-Wextra", "-DILF_HOST_TEST=1",
        f"-I{ROOT}/drivers/cpu_simd",
    ])
    add("tests/host/test_unilz.c", [
        "clang", "-O2", "-g", "-Wall", "-Wextra",
        f"-I{ROOT}/installer",
        f"-I{ROOT}/build/boards/x2l/universal",
    ])
    add("tests/host/test_cli_parse.c", [
        "clang", "-O2", "-g", "-Wall", "-Wextra",
        f"-I{ROOT}/installer",
    ])
    add("tests/host/test_fat_trim.c", [
        "clang", "-O2", "-g", "-Wall", "-Wextra",
        f"-I{ROOT}/common",
    ])

    return entries


def main() -> int:
    out_path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "compile_commands.json")
    entries = build_entries()
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(entries, f, indent=2)
        f.write("\n")
    print(f"Generated {out_path} ({len(entries)} translation units)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
