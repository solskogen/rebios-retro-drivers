#!/usr/bin/env python3
"""
verify_win2k.py - Strict Windows 2000 SP4 Binary & INF Validator
Reuses PE parsing and checksum helpers from verify_win98.py.

Verifies:
  - Every PE32 driver (dist/win2k/*.sys):
      * i386 machine, PE32 format, NATIVE subsystem, OS/Subsys v5.0
      * Valid PE checksum (mandatory for ntldr), non-empty .reloc, non-zero entry
      * Every imported DLL & symbol is in the strict Windows 2000 SP4 whitelist
        (explicitly rejects XP-only APIs like ExFreePoolWithTag / KeFlushQueuedDpcs)
  - Installer EXE (dist/win2k/lpiota2k.exe):
      * i386 PE32 GUI, OS/Subsys v5.0, valid checksum
      * Imports only kernel32/user32/gdi32/advapi32/setupapi/newdev (no CRT DLLs)
  - INF files (dist/win2k/*2k.inf):
      * Signature="$WINDOWS NT$"
      * Every non-empty Install section has a matching .Services section
      * No Win9x-only directives (LayoutFile=, DevLoader=*NTKERN, *ios)
      * Every referenced .sys file exists in dist/win2k/
      * Covers all required LattePanda Iota HWIDs
"""

import glob
import json
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from verify_win98 import compute_pe_checksum, rva_to_off, read_cstr

WIN2K_KERNEL_WHITELIST = {
    "ntoskrnl.exe": {
        "ExAllocatePool",
        "ExFreePool",
        "MmMapIoSpace",
        "MmUnmapIoSpace",
        "MmGetPhysicalMemoryRanges",
        "MmAllocateContiguousMemory",
        "MmFreeContiguousMemory",
        "MmGetPhysicalAddress",
        "MmMapLockedPages",
        "MmMapLockedPagesSpecifyCache",
        "IoCreateDevice",
        "IoDeleteDevice",
        "IoCreateSymbolicLink",
        "IoDeleteSymbolicLink",
        "IoAttachDeviceToDeviceStack",
        "IoDetachDevice",
        "IoBuildDeviceIoControlRequest",
        "IoAllocateIrp",
        "IoFreeIrp",
        "IoCancelIrp",
        "ObfReferenceObject",
        "IoConnectInterrupt",
        "IoDisconnectInterrupt",
        "IoInvalidateDeviceRelations",
        "IoOpenDeviceRegistryKey",
        "IoRegisterDeviceInterface",
        "IoSetDeviceInterfaceState",
        "IoReleaseCancelSpinLock",
        "IofCallDriver",
        "IofCompleteRequest",
        "PoCallDriver",
        "PoStartNextPowerIrp",
        "PoSetPowerState",
        "PsCreateSystemThread",
        "PsSetCreateThreadNotifyRoutine",
        "PsTerminateSystemThread",
        "ObReferenceObjectByHandle",
        "ObfDereferenceObject",
        "KeInitializeEvent",
        "KeSetEvent",
        "KeClearEvent",
        "KeWaitForSingleObject",
        "KeInitializeSemaphore",
        "KeReleaseSemaphore",
        "KeInitializeSpinLock",
        "KeInitializeDpc",
        "KeGetCurrentThread",
        "KeNumberProcessors",
        "KeSetTargetProcessorDpc",
        "KeSetImportanceDpc",
        "KeInsertQueueDpc",
        "KeRemoveQueueDpc",
        "KeInitializeTimer",
        "KeSetTimerEx",
        "KeCancelTimer",
        "KeDelayExecutionThread",
        "KeQuerySystemTime",
        "KeInitializeMutex",
        "KeReleaseMutex",
        "KeSynchronizeExecution",
        "KeQueryActiveProcessors",
        "KeSetSystemAffinityThread",
        "KeRevertToUserAffinityThread",
        "ExQueueWorkItem",
        "RtlInitUnicodeString",
        "RtlFreeUnicodeString",
        "RtlCompareMemory",
        "RtlWriteRegistryValue",
        "RtlDeleteRegistryValue",
        "ZwClose",
        "ZwCreateKey",
        "ZwOpenKey",
        "ZwQueryValueKey",
        "ZwSetValueKey",
    },
    "hal.dll": {
        "KeStallExecutionProcessor",
        "KfAcquireSpinLock",
        "KfReleaseSpinLock",
        "KfRaiseIrql",
        "KfLowerIrql",
        "KeGetCurrentIrql",
        "HalGetBusDataByOffset",
    },
    "videoprt.sys": {
        "VideoPortGetDeviceBase",
        "VideoPortGetRegistryParameters",
        "VideoPortInitialize",
        "VideoPortInt10",
        "VideoPortMapMemory",
        "VideoPortQueryServices",
        "VideoPortReadRegisterBufferUchar",
        "VideoPortSetRegistryParameters",
        "VideoPortStallExecution",
        "VideoPortUnmapMemory",
        "VideoPortWriteRegisterBufferUchar",
        "VideoPortZeroMemory",
    },
    "win32k.sys": {
        "CLIPOBJ_bEnum",
        "CLIPOBJ_cEnumStart",
        "EngAllocMem",
        "EngAlphaBlend",
        "EngAssociateSurface",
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
        "EngGradientFill",
        "EngLineTo",
        "EngLockSurface",
        "EngPaint",
        "EngPlgBlt",
        "EngStretchBlt",
        "EngStretchBltROP",
        "EngStrokeAndFillPath",
        "EngStrokePath",
        "EngTextOut",
        "EngTransparentBlt",
        "EngUnlockSurface",
        "PALOBJ_cGetColors",
        "PATHOBJ_vGetBounds",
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
    "portcls.sys": {
        "PcInitializeAdapterDriver",
        "PcAddAdapterDevice",
        "PcNewPort",
        "PcNewInterruptSync",
        "PcNewServiceGroup",
        "PcRegisterSubdevice",
        "PcRegisterPhysicalConnection",
    },
    "ndis.sys": {
        "NdisInitializeWrapper",
        "NdisTerminateWrapper",
        "NdisMRegisterMiniport",
        "NdisMSetAttributesEx",
        "NdisMMapIoSpace",
        "NdisMUnmapIoSpace",
        "NdisMRegisterInterrupt",
        "NdisMDeregisterInterrupt",
        "NdisMSynchronizeWithInterrupt",
        "NdisMAllocateSharedMemory",
        "NdisMFreeSharedMemory",
        "NdisMAllocateMapRegisters",
        "NdisMFreeMapRegisters",
        "NdisMQueryAdapterResources",
        "NdisMInitializeTimer",
        "NdisMSetPeriodicTimer",
        "NdisMCancelTimer",
        "NdisMSleep",
        "NdisAllocateMemory",
        "NdisFreeMemory",
        "NdisAllocateSpinLock",
        "NdisFreeSpinLock",
        "NdisAcquireSpinLock",
        "NdisReleaseSpinLock",
        "NdisDprAcquireSpinLock",
        "NdisDprReleaseSpinLock",
        "NdisQueryBuffer",
        "NdisReadPciSlotInformation",
        "NdisWritePciSlotInformation",
        "NdisOpenConfiguration",
        "NdisCloseConfiguration",
        "NdisReadNetworkAddress",
        "NdisMGetDeviceProperty",
        "NdisMSendComplete",
        "NdisMSendResourcesAvailable",
        "NdisMIndicateStatus",
        "NdisMIndicateStatusComplete",
        "NdisMRegisterAdapterShutdownHandler",
        "NdisMDeregisterAdapterShutdownHandler",
    },
}

WIN2K_EXE_DLLS = {
    "kernel32.dll",
    "user32.dll",
    "gdi32.dll",
    "advapi32.dll",
    "setupapi.dll",
    "newdev.dll",
}

WIN2K_OGL_DLLS = {
    "kernel32.dll",
    "gdi32.dll",
    "user32.dll",
}

WIN2K_OGL_EXPORTS = {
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

XP_ONLY_FORBIDDEN = {
    "ExFreePoolWithTag",
    "KeFlushQueuedDpcs",
    "IoAllocateWorkItem",
    "IoQueueWorkItem",
    "MmGetSystemAddressForMdlSafe",
    "KeSetSystemAffinityThreadEx",
    "KeRevertToUserAffinityThreadEx",
}

REQUIRED_HWIDS_2K = {
    "PCI\\VEN_8086&DEV_31F0",
    "PCI\\VEN_8086&DEV_3185",
    "PCI\\VEN_8086&DEV_3198",
    "PCI\\VEN_8086&DEV_319A",
    "PCI\\VEN_8086&DEV_31E3",
    "PCI\\VEN_8086&DEV_31D8",
    "PCI\\VEN_8086&DEV_31D6",
    "PCI\\VEN_8086&DEV_31D7",
    "PCI\\VEN_8086&DEV_31A8",
    "PCI\\VEN_8086&DEV_31AC",
    "PCI\\VEN_8086&DEV_31AE",
    "PCI\\VEN_8086&DEV_31B0",
    "PCI\\VEN_8086&DEV_31B2",
    "PCI\\VEN_8086&DEV_31B4",
    "PCI\\VEN_8086&DEV_31B6",
    "PCI\\VEN_8086&DEV_31B8",
    "PCI\\VEN_8086&DEV_31BA",
    "PCI\\VEN_8086&DEV_31BC",
    "PCI\\VEN_8086&DEV_31BE",
    "PCI\\VEN_8086&DEV_31C0",
    "PCI\\VEN_8086&DEV_31EE",
    "PCI\\VEN_8086&DEV_31C2",
    "PCI\\VEN_8086&DEV_31C4",
    "PCI\\VEN_8086&DEV_31C6",
    "PCI\\VEN_8086&DEV_31CC",
    "PCI\\VEN_8086&DEV_31CA",
    "PCI\\VEN_8086&DEV_31D0",
    "PCI\\VEN_8086&DEV_31E8",
    "PCI\\VEN_8086&DEV_31D4",
    "PCI\\VEN_8086&DEV_F1A5",
    "PCI\\VEN_10EC&DEV_8168",
    "USB\\VID_0BDA&PID_5418",
    "USB\\VID_2E8A&PID_0005",
    "USB\\VID_2E8A&PID_000A",
    "LPUSBSTOR\\BOT",
    "ACPI\\INT3453",
    "ACPI\\ACPI0007",
}


def verify_pe_win2k(
    path: str,
    is_exe: bool = False,
    is_native_dll: bool = False,
    is_ogl_dll: bool = False,
) -> list[str]:
    errs = []
    with open(path, "rb") as f:
        data = f.read()

    if len(data) < 0x40 or data[0:2] != b"MZ":
        return [f"{path}: invalid MZ header"]
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_off + 24 + 96 > len(data) or data[pe_off : pe_off + 4] != b"PE\x00\x00":
        return [f"{path}: invalid PE signature"]

    coff_off = pe_off + 4
    machine, nsec, _, _, _, opt_size, chars = struct.unpack_from("<HHIIIHH", data, coff_off)
    if machine != 0x014C:
        errs.append(f"{path}: expected i386 (0x014c), got 0x{machine:04x}")
    is_any_dll = is_native_dll or is_ogl_dll
    if is_any_dll and not (chars & 0x2000):
        errs.append(f"{path}: expected IMAGE_FILE_DLL on .dll")
    if not is_any_dll and (chars & 0x2000):
        errs.append(f"{path}: unexpected IMAGE_FILE_DLL on non-.dll")
    if not is_exe and (chars & 0x0001):
        errs.append(f"{path}: relocations stripped")

    opt_off = coff_off + 20
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic != 0x010B:
        return [f"{path}: expected PE32 (0x010b)"]

    entry_rva = struct.unpack_from("<I", data, opt_off + 16)[0]
    os_maj, os_min = struct.unpack_from("<HH", data, opt_off + 40)
    sub_maj, sub_min = struct.unpack_from("<HH", data, opt_off + 48)
    csum_off = opt_off + 64
    stored_csum = struct.unpack_from("<I", data, csum_off)[0]
    subsys = struct.unpack_from("<H", data, opt_off + 68)[0]

    if entry_rva == 0:
        errs.append(f"{path}: zero entry point")
    if (os_maj, os_min) != (5, 0) or (sub_maj, sub_min) != (5, 0):
        errs.append(f"{path}: expected OS/Subsys 5.0, got {os_maj}.{os_min}/{sub_maj}.{sub_min}")
    expected_subsys = 2 if (is_exe or is_ogl_dll) else 1
    if subsys != expected_subsys:
        errs.append(f"{path}: expected subsystem {expected_subsys}, got {subsys}")

    calc_csum = compute_pe_checksum(data, csum_off)
    if stored_csum != calc_csum:
        errs.append(f"{path}: bad checksum 0x{stored_csum:08x} != 0x{calc_csum:08x}")

    sec_off = opt_off + opt_size
    sections = []
    for i in range(nsec):
        s_off = sec_off + i * 40
        vsize, va, rsize, roff = struct.unpack_from("<IIII", data, s_off + 8)
        sections.append((va, max(vsize, rsize), roff, rsize))

    num_rva = struct.unpack_from("<I", data, opt_off + 92)[0]
    exp_rva, exp_size = (0, 0)
    imp_rva, imp_size = (0, 0)
    rel_rva, rel_size = (0, 0)
    if num_rva > 0:
        exp_rva, exp_size = struct.unpack_from("<II", data, opt_off + 96)
    if num_rva > 1:
        imp_rva, imp_size = struct.unpack_from("<II", data, opt_off + 96 + 8)
    if num_rva > 5:
        rel_rva, rel_size = struct.unpack_from("<II", data, opt_off + 96 + 40)
    if not is_exe and rel_size == 0:
        errs.append(f"{path}: missing .reloc section")

    if is_ogl_dll:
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
        if not WIN2K_OGL_EXPORTS.issubset(exports):
            missing = sorted(WIN2K_OGL_EXPORTS - exports)
            errs.append(f"{path}: OpenGL ICD missing exports {missing}")

    imports_summary = []
    if imp_rva and imp_size:
        ioff = rva_to_off(imp_rva, sections)
        while ioff is not None and ioff + 20 <= len(data):
            oft, _, _, name_rva, ft = struct.unpack_from("<IIIII", data, ioff)
            if oft == 0 and name_rva == 0 and ft == 0:
                break
            noff = rva_to_off(name_rva, sections)
            dll_name = read_cstr(data, noff).lower() if noff is not None else "<bad>"
            thunk_rva = oft if oft else ft
            toff = rva_to_off(thunk_rva, sections)
            count = 0
            while toff is not None and toff + 4 <= len(data):
                val = struct.unpack_from("<I", data, toff)[0]
                if val == 0:
                    break
                if (val & 0x80000000) == 0:
                    ibn_off = rva_to_off(val, sections)
                    sym = read_cstr(data, ibn_off + 2) if ibn_off is not None else "<bad>"
                    if sym in XP_ONLY_FORBIDDEN:
                        errs.append(f"{path}: forbidden XP-only import {dll_name}!{sym}")
                    if not is_exe and not is_ogl_dll:
                        allowed = WIN2K_KERNEL_WHITELIST.get(dll_name)
                        if allowed is None:
                            errs.append(f"{path}: disallowed kernel DLL {dll_name}")
                        elif sym not in allowed:
                            errs.append(f"{path}: unwhitelisted import {dll_name}!{sym}")
                count += 1
                toff += 4
            if is_exe and dll_name not in WIN2K_EXE_DLLS:
                errs.append(f"{path}: disallowed EXE DLL {dll_name}")
            elif is_ogl_dll and dll_name not in WIN2K_OGL_DLLS:
                errs.append(f"{path}: disallowed OpenGL ICD DLL {dll_name}")
            imports_summary.append(f"{dll_name}({count})")
            ioff += 20

    if not errs:
        tag = "EXE32" if is_exe else ("ICD32" if is_ogl_dll else "PE32")
        print(f"  [PASS {tag:5s}] {os.path.basename(path):18s} {len(data):7d} B  csum=0x{stored_csum:08x}  imports: {', '.join(sorted(imports_summary))}")
    return errs


def verify_infs_win2k(dist_dir: str, required_hwids=None) -> list[str]:
    if required_hwids is None:
        required_hwids = REQUIRED_HWIDS_2K
    errs = []
    inf_files = sorted(glob.glob(os.path.join(dist_dir, "*.inf")))
    covered_hwids = set()
    hwid_re = re.compile(r"(?:PCI|USB|ACPI|LPUSBSTOR)\\[A-Z0-9&_]+", re.IGNORECASE)

    for inf_path in inf_files:
        name = os.path.basename(inf_path)
        with open(inf_path, "r", encoding="utf-8", errors="replace") as f:
            txt = f.read()

        if 'signature="$windows nt$"' not in txt.lower():
            errs.append(f"{name}: missing Signature=\"$WINDOWS NT$\"")
        for bad in ("layoutfile=", "devloader,,*ntkern", "devloader,,*ios"):
            if bad in txt.lower():
                errs.append(f"{name}: contains Win9x-only directive '{bad}'")

        sections = {}
        cur = None
        for raw_line in txt.splitlines():
            st = raw_line.split(";", 1)[0].strip()
            if not st:
                continue
            if st.startswith("[") and st.endswith("]"):
                cur = st[1:-1].strip().lower()
                sections.setdefault(cur, [])
            elif cur is not None:
                sections[cur].append(st)

        # Verify SourceDisksFiles exist in dist/win2k/
        for line in sections.get("sourcedisksfiles", []):
            if "=" in line:
                fname = line.split("=", 1)[0].strip()
                if not os.path.isfile(os.path.join(dist_dir, fname)):
                    errs.append(f"{name}: referenced file missing in {dist_dir}: {fname}")

        # Verify HWIDs and corresponding .Services sections (including decorated NTx86.5.1 sections)
        mfr_secs = []
        for line in sections.get("manufacturer", []):
            if "=" in line:
                parts = [p.strip().lower() for p in line.split("=", 1)[1].split(",") if p.strip()]
                if parts:
                    base = parts[0]
                    mfr_secs.append(base)
                    for deco in parts[1:]:
                        mfr_secs.append(f"{base}.{deco}")
        for ms in mfr_secs:
            for line in sections.get(ms, []):
                if "=" not in line:
                    continue
                rhs = line.split("=", 1)[1]
                install_sec = rhs.split(",", 1)[0].strip().lower()
                svc_sec = install_sec + ".services"
                if svc_sec not in sections:
                    errs.append(f"{name}: missing [{svc_sec}] section for {install_sec}")
                for tok in hwid_re.findall(rhs):
                    covered_hwids.add(tok.upper())

    for req in sorted(required_hwids):
        if not any(h == req or h.startswith(req + "&") for h in covered_hwids):
            errs.append(f"Missing required Win2k HWID coverage: {req}")

    if not errs:
        print(f"  [PASS INFs ] {len(inf_files)} Win2k INF files validated; all {len(required_hwids)} required HWIDs covered")
    return errs


def main() -> int:
    args = sys.argv[1:]
    board_path = None
    installer_override = None
    pos = []
    i = 0
    while i < len(args):
        if args[i] == "--board" and i + 1 < len(args):
            board_path = args[i + 1]
            i += 2
        elif args[i] == "--installer" and i + 1 < len(args):
            installer_override = args[i + 1]
            i += 2
        else:
            pos.append(args[i])
            i += 1
    dist_dir = pos[0] if pos else "dist/x2l/win2k"

    required_hwids = REQUIRED_HWIDS_2K
    exe_name = "x2l2k.exe"
    board_label = ""
    if board_path:
        with open(board_path, "r", encoding="utf-8") as bf:
            board = json.load(bf)
        os_cfg = board["os"]["win2k"]
        required_hwids = set(os_cfg["required_hwids"])
        exe_name = os_cfg["exe_name"]
        board_label = f" [{board['name']}]"

    print(f"=== Verifying Windows 2000 SP4 Driver Pack{board_label} ===")
    all_errs = []

    for sys_path in sorted(glob.glob(os.path.join(dist_dir, "*.sys"))):
        all_errs.extend(verify_pe_win2k(sys_path, is_exe=False))

    for dll_path in sorted(glob.glob(os.path.join(dist_dir, "*.dll"))):
        is_ogl = os.path.basename(dll_path).lower() == "igfxgl2k.dll"
        all_errs.extend(verify_pe_win2k(dll_path, is_native_dll=not is_ogl, is_ogl_dll=is_ogl))

    exe_path = installer_override if installer_override else os.path.join(dist_dir, exe_name)
    if os.path.isfile(exe_path):
        all_errs.extend(verify_pe_win2k(exe_path, is_exe=True))
    else:
        all_errs.append(f"Missing installer: {exe_path}")

    for util_exe in sorted(glob.glob(os.path.join(dist_dir, "*.exe"))):
        if os.path.basename(util_exe).lower() != exe_name.lower():
            all_errs.extend(verify_pe_win2k(util_exe, is_exe=True))

    all_errs.extend(verify_infs_win2k(dist_dir, required_hwids))

    if all_errs:
        print("\nVERIFICATION FAILED:")
        for e in all_errs:
            print(f"  [FAIL] {e}")
        return 1

    print("\nALL WINDOWS 2000 SP4 STATIC CHECKS PASSED.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
