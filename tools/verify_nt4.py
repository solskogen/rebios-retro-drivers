#!/usr/bin/env python3
"""
verify_nt4.py - Strict Windows NT 4.0 (x86) Binary, TXTSETUP.OEM & INF Validator.

Verifies:
  - Every PE32 kernel driver (*.sys) and the user-mode WinMM audio DLL (hdant4.dll):
      * i386 machine, PE32 format, NATIVE subsystem (GUI for hdant4.dll), OS/Subsys v4.0
      * Valid PE checksum, non-empty .reloc, non-zero entry point
      * Every imported DLL & symbol is in the strict Windows NT 4.0 whitelist
        (explicitly rejects Win2k+ APIs: MmGetPhysicalMemoryRanges, NdisMSleep,
         NdisMQueryAdapterResources, EngAlphaBlend, EngGradientFill,
         EngTransparentBlt, EngStretchBltROP)
  - Installer EXE (<board>nt4.exe):
      * i386 PE32 GUI, OS/Subsys v4.0, valid checksum
      * Imports ONLY kernel32/user32/gdi32/advapi32 (no CRT, no Win2k setupapi/newdev)
  - Packaging files:
      * txtsetup.oem references every boot storage service & .sys file
      * igfxnt4.inf references igfxnt4.sys + framebuf
      * oemsetup.inf references r8168nt4.sys
"""

import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from verify_win98 import compute_pe_checksum, rva_to_off, read_cstr

NT4_KERNEL_WHITELIST = {
    "ntoskrnl.exe": {
        "ExAllocatePool",
        "ExFreePool",
        "IoConnectInterrupt",
        "IoCreateDevice",
        "IoCreateSymbolicLink",
        "IoDeleteDevice",
        "IoDeleteSymbolicLink",
        "IoDisconnectInterrupt",
        "IofCompleteRequest",
        "IoRegisterShutdownNotification",
        "IoUnregisterShutdownNotification",
        "KeCancelTimer",
        "KeGetCurrentThread",
        "KeInitializeDpc",
        "KeInitializeMutex",
        "KeInitializeSpinLock",
        "KeInitializeTimer",
        "KeInsertQueueDpc",
        "KeNumberProcessors",
        "KeReleaseMutex",
        "KeRemoveQueueDpc",
        "KeSetTargetProcessorDpc",
        "KeSetTimer",
        "KeSynchronizeExecution",
        "KeWaitForSingleObject",
        "MmAllocateContiguousMemory",
        "MmFreeContiguousMemory",
        "MmGetPhysicalAddress",
        "MmMapIoSpace",
        "MmUnmapIoSpace",
        "PsSetCreateThreadNotifyRoutine",
        "RtlInitUnicodeString",
        "ZwClose",
        "ZwCreateKey",
        "ZwOpenKey",
        "ZwQueryValueKey",
        "ZwSetValueKey",
    },
    "hal.dll": {
        "HalGetBusDataByOffset",
        "HalGetInterruptVector",
        "HalSetBusDataByOffset",
        "HalTranslateBusAddress",
        "KeStallExecutionProcessor",
        "KfAcquireSpinLock",
        "KfLowerIrql",
        "KfRaiseIrql",
        "KfReleaseSpinLock",
    },
    "videoprt.sys": {
        "VideoPortGetDeviceBase",
        "VideoPortGetRegistryParameters",
        "VideoPortInitialize",
        "VideoPortInt10",
        "VideoPortMapMemory",
        "VideoPortReadRegisterBufferUchar",
        "VideoPortSetRegistryParameters",
        "VideoPortStallExecution",
        "VideoPortUnmapMemory",
        "VideoPortWriteRegisterBufferUchar",
        "VideoPortZeroMemory",
    },
    "scsiport.sys": {
        "ScsiPortCompleteRequest",
        "ScsiPortGetBusData",
        "ScsiPortGetDeviceBase",
        "ScsiPortGetPhysicalAddress",
        "ScsiPortGetUncachedExtension",
        "ScsiPortInitialize",
        "ScsiPortMoveMemory",
        "ScsiPortNotification",
        "ScsiPortSetBusDataByOffset",
        "ScsiPortStallExecution",
    },
    "ndis.sys": {
        "NdisAcquireSpinLock",
        "NdisAllocateMemory",
        "NdisAllocateSpinLock",
        "NdisCloseConfiguration",
        "NdisDprAcquireSpinLock",
        "NdisDprReleaseSpinLock",
        "NdisFreeMemory",
        "NdisFreeSpinLock",
        "NdisInitializeWrapper",
        "NdisMAllocateMapRegisters",
        "NdisMAllocateSharedMemory",
        "NdisMCancelTimer",
        "NdisMDeregisterAdapterShutdownHandler",
        "NdisMDeregisterInterrupt",
        "NdisMFreeMapRegisters",
        "NdisMFreeSharedMemory",
        "NdisMIndicateStatus",
        "NdisMIndicateStatusComplete",
        "NdisMInitializeTimer",
        "NdisMMapIoSpace",
        "NdisMPciAssignResources",
        "NdisMRegisterAdapterShutdownHandler",
        "NdisMRegisterInterrupt",
        "NdisMRegisterMiniport",
        "NdisMSendResourcesAvailable",
        "NdisMSetAttributesEx",
        "NdisMSetPeriodicTimer",
        "NdisMSynchronizeWithInterrupt",
        "NdisMUnmapIoSpace",
        "NdisOpenConfiguration",
        "NdisQueryBuffer",
        "NdisReadConfiguration",
        "NdisReadNetworkAddress",
        "NdisReadPciSlotInformation",
        "NdisReleaseSpinLock",
        "NdisTerminateWrapper",
        "NdisWritePciSlotInformation",
    },
}

NT4_KERNEL_WHITELIST["win32k.sys"] = {
    "CLIPOBJ_bEnum",
    "CLIPOBJ_cEnumStart",
    "EngAllocMem",
    "EngBitBlt",
    "EngCopyBits",
    "EngCreateBitmap",
    "EngCreateDeviceSurface",
    "EngCreatePalette",
    "EngDeletePalette",
    "EngDeleteSurface",
    "EngDeviceIoControl",
    "EngFillPath",
    "EngFreeMem",
    "EngLineTo",
    "EngLockSurface",
    "EngPaint",
    "EngStrokeAndFillPath",
    "EngStrokePath",
    "EngStretchBlt",
    "EngTextOut",
    "EngUnlockSurface",
    "EngAssociateSurface",
    "PALOBJ_cGetColors",
    "PATHOBJ_bEnum",
    "PATHOBJ_vEnumStart",
    "PATHOBJ_vGetBounds",
    "STROBJ_bEnum",
    "STROBJ_vEnumStart",
}

NT4_GUI_DLLS = {"kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll"}
NT4_WINMM_DLLS = {"kernel32.dll", "winmm.dll"}
NT4_WINMM_EXPORTS = {"DriverProc", "wodMessage", "widMessage", "mxdMessage", "modMessage"}
NT4_OGL_DLLS = {"kernel32.dll", "gdi32.dll", "user32.dll"}
NT4_OGL_EXPORTS = {
    "DrvCopyContext",
    "DrvCreateContext",
    "DrvCreateLayerContext",
    "DrvDeleteContext",
    "DrvDescribeLayerPlane",
    "DrvDescribePixelFormat",
    "DrvGetLayerPaletteEntries",
    "DrvGetProcAddress",
    "DrvRealizeLayerPalette",
    "DrvReleaseContext",
    "DrvSetCallbackProcs",
    "DrvSetContext",
    "DrvSetLayerPaletteEntries",
    "DrvSetPixelFormat",
    "DrvShareLists",
    "DrvSwapBuffers",
    "DrvSwapLayerBuffers",
    "DrvValidateVersion",
}


def verify_pe32_nt4(
    path: str,
    is_exe: bool = False,
    is_winmm_dll: bool = False,
    is_native_dll: bool = False,
    is_ogl_dll: bool = False,
) -> list[str]:
    errs = []
    with open(path, "rb") as f:
        data = f.read()

    if len(data) < 0x100 or data[:2] != b"MZ":
        return [f"{path}: invalid MZ header"]

    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_off + 24 + 96 > len(data) or data[pe_off : pe_off + 4] != b"PE\x00\x00":
        return [f"{path}: invalid PE signature"]

    coff_off = pe_off + 4
    machine, num_sec, _, _, _, opt_size, chars = struct.unpack_from("<HHIIIHH", data, coff_off)
    if machine != 0x014C:
        errs.append(f"{path}: machine 0x{machine:04x} != i386 (0x014c)")
    is_any_dll = is_winmm_dll or is_native_dll or is_ogl_dll
    if not is_exe and (chars & 0x0001):
        errs.append(f"{path}: IMAGE_FILE_RELOCS_STRIPPED set")
    if is_any_dll and not (chars & 0x2000):
        errs.append(f"{path}: IMAGE_FILE_DLL missing on DLL")
    if not is_exe and not is_any_dll and (chars & 0x2000):
        errs.append(f"{path}: IMAGE_FILE_DLL unexpectedly set on .sys")

    opt_off = coff_off + 20
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic != 0x010B:
        return [f"{path}: expected PE32 magic 0x010b, got 0x{magic:04x}"]

    entry_rva = struct.unpack_from("<I", data, opt_off + 16)[0]
    os_maj, os_min = struct.unpack_from("<HH", data, opt_off + 40)
    sub_maj, sub_min = struct.unpack_from("<HH", data, opt_off + 48)
    csum = struct.unpack_from("<I", data, opt_off + 64)[0]
    subsys = struct.unpack_from("<H", data, opt_off + 68)[0]

    if entry_rva == 0:
        errs.append(f"{path}: zero entry point")
    if (os_maj, os_min) != (4, 0) or (sub_maj, sub_min) != (4, 0):
        errs.append(f"{path}: expected OS/Subsys 4.0, got OS={os_maj}.{os_min} Subsys={sub_maj}.{sub_min}")
    expected_subsys = 2 if (is_exe or is_winmm_dll or is_ogl_dll) else 1
    if subsys != expected_subsys:
        errs.append(f"{path}: expected subsystem {expected_subsys}, got {subsys}")

    calc_csum = compute_pe_checksum(data, opt_off + 64)
    if csum != calc_csum:
        errs.append(f"{path}: PE checksum mismatch (header=0x{csum:08x}, calc=0x{calc_csum:08x})")

    sections = []
    sec_off = opt_off + opt_size
    for i in range(num_sec):
        sh = sec_off + i * 40
        vsize, vaddr, rsize, rptr = struct.unpack_from("<IIII", data, sh + 8)
        sections.append((vaddr, max(vsize, rsize), rptr, rsize))

    exp_rva, exp_size = struct.unpack_from("<II", data, opt_off + 96)
    imp_rva, imp_size = struct.unpack_from("<II", data, opt_off + 96 + 8)
    reloc_rva, reloc_size = struct.unpack_from("<II", data, opt_off + 96 + 40)
    if not is_exe and (reloc_rva == 0 or reloc_size == 0):
        errs.append(f"{path}: missing base relocation table (.reloc)")

    if is_any_dll:
        exports = set()
        if exp_rva and exp_size:
            exp_off = rva_to_off(exp_rva, sections)
            if exp_off is not None and exp_off + 40 <= len(data):
                num_names, _, names_rva = struct.unpack_from("<III", data, exp_off + 24)
                names_off = rva_to_off(names_rva, sections)
                for ni in range(num_names):
                    if names_off is not None and names_off + ni * 4 + 4 <= len(data):
                        nrva = struct.unpack_from("<I", data, names_off + ni * 4)[0]
                        noff = rva_to_off(nrva, sections)
                        if noff is not None:
                            exports.add(read_cstr(data, noff))
        if is_winmm_dll and not NT4_WINMM_EXPORTS.issubset(exports):
            missing = sorted(NT4_WINMM_EXPORTS - exports)
            errs.append(f"{path}: NT 4.0 WinMM DLL missing exports {missing} (found: {sorted(exports)})")
        if is_native_dll and "DrvEnableDriver" not in exports:
            errs.append(f"{path}: NT 4.0 display DLL missing DrvEnableDriver export (found: {sorted(exports)})")
        if is_ogl_dll and not NT4_OGL_EXPORTS.issubset(exports):
            missing = sorted(NT4_OGL_EXPORTS - exports)
            errs.append(f"{path}: NT 4.0 OpenGL ICD missing exports {missing} (found: {sorted(exports)})")

    imports: dict[str, list[str]] = {}
    if imp_rva and imp_size:
        imp_off = rva_to_off(imp_rva, sections)
        while imp_off is not None and imp_off + 20 <= len(data):
            orig_first, _, _, name_rva, first_thunk = struct.unpack_from("<IIIII", data, imp_off)
            if orig_first == 0 and name_rva == 0 and first_thunk == 0:
                break
            name_off = rva_to_off(name_rva, sections)
            dll_name = read_cstr(data, name_off).lower() if name_off is not None else "<unknown>"
            thunk_rva = orig_first if orig_first else first_thunk
            thunk_off = rva_to_off(thunk_rva, sections)
            syms = []
            while thunk_off is not None and thunk_off + 4 <= len(data):
                val = struct.unpack_from("<I", data, thunk_off)[0]
                if val == 0:
                    break
                if val & 0x80000000:
                    syms.append(f"ORD#{val & 0xFFFF}")
                else:
                    sym_off = rva_to_off(val, sections)
                    syms.append(read_cstr(data, sym_off + 2) if sym_off is not None else "<bad>")
                thunk_off += 4
            imports[dll_name] = syms
            imp_off += 20

    if is_exe:
        for dll in imports:
            if dll not in NT4_GUI_DLLS:
                errs.append(f"{path}: disallowed EXE import DLL '{dll}'")
    elif is_winmm_dll:
        for dll in imports:
            if dll not in NT4_WINMM_DLLS:
                errs.append(f"{path}: disallowed WinMM DLL import '{dll}'")
    elif is_ogl_dll:
        for dll in imports:
            if dll not in NT4_OGL_DLLS:
                errs.append(f"{path}: disallowed OpenGL ICD import DLL '{dll}'")
    else:
        for dll, syms in imports.items():
            if dll not in NT4_KERNEL_WHITELIST:
                errs.append(f"{path}: disallowed NT 4.0 kernel import DLL '{dll}'")
                continue
            allowed = NT4_KERNEL_WHITELIST[dll]
            for s in syms:
                if s not in allowed:
                    errs.append(f"{path}: disallowed NT 4.0 import {dll}!{s}")

    if not errs:
        if is_exe:
            tag = "EXE32"
        elif is_winmm_dll:
            tag = "WINMM"
        elif is_ogl_dll:
            tag = "OGLICD"
        elif is_native_dll:
            tag = "GDI32"
        else:
            tag = "PE32 "
        imp_summary = ", ".join(f"{k}({len(v)})" for k, v in sorted(imports.items()))
        print(f"  [PASS {tag:<6}] {os.path.basename(path):<18} {len(data):>7} B  csum=0x{csum:08x}  imports: {imp_summary}")
    return errs


def main() -> int:
    args = sys.argv[1:]
    board_path = None
    installer_override = None
    exe_only = False
    pos = []
    i = 0
    while i < len(args):
        if args[i] == "--board" and i + 1 < len(args):
            board_path = args[i + 1]
            i += 2
        elif args[i] == "--installer" and i + 1 < len(args):
            installer_override = args[i + 1]
            i += 2
        elif args[i] == "--exe-only":
            exe_only = True
            i += 1
        else:
            pos.append(args[i])
            i += 1

    if exe_only and len(pos) == 1:
        errs = verify_pe32_nt4(pos[0], is_exe=True)
        if errs:
            for e in errs:
                print(f"  [FAIL] {e}", file=sys.stderr)
            return 1
        return 0

    if not board_path or len(pos) != 1:
        print(
            "Usage: verify_nt4.py --board <boards/x.json> [--installer <inst.exe>] <dist_nt4_dir>",
            file=sys.stderr,
        )
        return 1

    dist_dir = pos[0]
    with open(board_path, "r", encoding="utf-8") as f:
        board = json.load(f)
    nt4 = board["os"]["nt4"]

    print(f"=== Verifying Windows NT 4.0 (x86) Driver Pack [{board['name']}] ===")
    errs = []

    for entry in nt4["payload"]:
        fname = entry[0]
        full = os.path.join(dist_dir, fname)
        if not os.path.isfile(full):
            errs.append(f"Missing staged file: {full}")
            continue
        ext = os.path.splitext(fname)[1].lower()
        if ext == ".sys":
            errs.extend(verify_pe32_nt4(full, is_exe=False))
        elif ext == ".exe":
            errs.extend(verify_pe32_nt4(full, is_exe=True))
        elif ext == ".dll":
            low = fname.lower()
            if low == "igfxnt4d.dll":
                errs.extend(verify_pe32_nt4(full, is_native_dll=True))
            elif low == "igfxglnt4.dll":
                errs.extend(verify_pe32_nt4(full, is_ogl_dll=True))
            else:
                errs.extend(verify_pe32_nt4(full, is_winmm_dll=True))

    exe_path = installer_override if installer_override else os.path.join(dist_dir, nt4["exe_name"])
    if not os.path.isfile(exe_path):
        errs.append(f"Missing NT4 installer EXE: {exe_path}")
    else:
        errs.extend(verify_pe32_nt4(exe_path, is_exe=True))

    # Validate TXTSETUP.OEM, igfxnt4.inf, oemsetup.inf
    oem_path = os.path.join(dist_dir, "txtsetup.oem")
    if not os.path.isfile(oem_path):
        errs.append(f"Missing {oem_path}")
    else:
        oem_txt = open(oem_path, "r", encoding="ascii", errors="replace").read()
        for svc in nt4["boot_services"]:
            if svc["sys"] not in oem_txt or f"[Files.scsi.{svc['service']}]" not in oem_txt:
                errs.append(f"txtsetup.oem missing service/file entry for {svc['service']} ({svc['sys']})")

    igfx_inf = os.path.join(dist_dir, "igfxnt4.inf")
    if not os.path.isfile(igfx_inf):
        errs.append(f"Missing {igfx_inf}")
    else:
        txt = open(igfx_inf, "r", encoding="utf-8", errors="replace").read()
        for needle in ("igfxnt4.sys", "igfxnt4d", "igfxglnt4.dll", "InstalledDisplayDrivers"):
            if needle not in txt:
                errs.append(f"igfxnt4.inf missing '{needle}'")

    net_inf = os.path.join(dist_dir, "oemsetup.inf")
    if not os.path.isfile(net_inf):
        errs.append(f"Missing {net_inf}")
    else:
        txt = open(net_inf, "r", encoding="utf-8", errors="replace").read()
        for needle in ("r8168nt4.sys", "GetPCIInformation", "OptionType = NetAdapter"):
            if needle not in txt:
                errs.append(f"oemsetup.inf missing '{needle}'")

    if errs:
        for e in errs:
            print(f"  [FAIL] {e}", file=sys.stderr)
        return 1

    print(f"  [PASS PKG  ] txtsetup.oem ({len(nt4['boot_services'])} boot storage svcs), igfxnt4.inf, oemsetup.inf validated")
    print("\nALL WINDOWS NT 4.0 STATIC CHECKS PASSED.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
