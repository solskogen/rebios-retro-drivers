#!/usr/bin/env python3
"""
verify_winxp64.py - Strict Windows XP Professional x64 Edition (NT 5.2 AMD64)
Binary & INF Validator.
Reuses PE checksum/offset helpers from verify_win98.py.

Verifies:
  - Every PE32+ driver (dist/winxp64/*.sys, dist/winxp64/*.dll):
      * AMD64 machine (0x8664), PE32+ magic (0x020B), NATIVE subsystem (1), OS/Subsys v5.2
      * IMAGE_FILE_32BIT_MACHINE clear, IMAGE_FILE_DLL set iff .dll
      * Valid PE checksum, non-empty .reloc, non-zero entry point
      * Every imported DLL & symbol is in the strict XP x64 kernel whitelist
        (explicitly rejects Vista+ APIs like ExAllocatePool2 / IoConnectInterruptEx)
  - Installer EXE (dist/winxp64/lpiotaxp64.exe):
      * AMD64 PE32+ GUI, OS/Subsys v5.2, valid checksum
      * Imports only kernel32/user32/gdi32/advapi32/setupapi/newdev (no CRT DLLs)
  - INF files (dist/winxp64/*.inf):
      * Signature="$WINDOWS NT$"
      * Every [Manufacturer] entry has NTamd64 decoration and matching [.NTamd64] section
      * Every referenced SourceDisksFiles entry exists in dist/winxp64/
      * Every Install section has a matching .Services section
      * All 19 required LattePanda Iota HWIDs covered
      * lpiota_acpi2k.inf omits ACPI0007/PNP0C0C/PNP0C0E (handled by inbox XP x64 INFs)
"""

import glob
import json
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from verify_win98 import compute_pe_checksum, rva_to_off, read_cstr
from verify_win2k import WIN2K_OGL_DLLS, WIN2K_OGL_EXPORTS, verify_pe_win2k

XP64_KERNEL_WHITELIST = {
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
        "KeAcquireSpinLockRaiseToDpc",
        "KeReleaseSpinLock",
        "KeInitializeDpc",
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

XP64_EXE_DLLS = {
    "kernel32.dll",
    "user32.dll",
    "gdi32.dll",
    "advapi32.dll",
    "setupapi.dll",
    "newdev.dll",
}

VISTA_PLUS_FORBIDDEN = {
    "ExAllocatePool2",
    "IoConnectInterruptEx",
    "KeSetSystemAffinityThreadEx",
    "KeRevertToUserAffinityThreadEx",
    "MmMapIoSpaceEx",
    "KfAcquireSpinLock",
    "KfReleaseSpinLock",
    "KfRaiseIrql",
    "KfLowerIrql",
}

REQUIRED_HWIDS_XP64 = {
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

ACPI_INBOX_OMIT = {
    "ACPI\\PNP0C0C",
    "ACPI\\PNP0C0E",
}


def verify_pe_xp64(
    path: str,
    is_exe: bool = False,
    is_dll: bool = False,
    is_ogl_dll: bool = False,
) -> list[str]:
    errs = []
    with open(path, "rb") as f:
        data = f.read()

    if len(data) < 0x40 or data[0:2] != b"MZ":
        return [f"{path}: invalid MZ header"]
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_off + 24 + 112 > len(data) or data[pe_off : pe_off + 4] != b"PE\x00\x00":
        return [f"{path}: invalid PE signature"]

    coff_off = pe_off + 4
    machine, nsec, _, _, _, opt_size, chars = struct.unpack_from("<HHIIIHH", data, coff_off)
    if machine != 0x8664:
        errs.append(f"{path}: expected AMD64 (0x8664), got 0x{machine:04x}")
    if chars & 0x0100:
        errs.append(f"{path}: IMAGE_FILE_32BIT_MACHINE should be clear on AMD64")
    if is_dll and not (chars & 0x2000):
        errs.append(f"{path}: expected IMAGE_FILE_DLL on .dll")
    if not is_dll and (chars & 0x2000):
        errs.append(f"{path}: unexpected IMAGE_FILE_DLL on non-.dll")
    if not is_exe and (chars & 0x0001):
        errs.append(f"{path}: relocations stripped")

    opt_off = coff_off + 20
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic != 0x020B:
        return [f"{path}: expected PE32+ (0x020b), got 0x{magic:04x}"]

    entry_rva = struct.unpack_from("<I", data, opt_off + 16)[0]
    os_maj, os_min = struct.unpack_from("<HH", data, opt_off + 40)
    sub_maj, sub_min = struct.unpack_from("<HH", data, opt_off + 48)
    csum_off = opt_off + 64
    stored_csum = struct.unpack_from("<I", data, csum_off)[0]
    subsys = struct.unpack_from("<H", data, opt_off + 68)[0]

    if entry_rva == 0:
        errs.append(f"{path}: zero entry point")
    if (os_maj, os_min) != (5, 2) or (sub_maj, sub_min) != (5, 2):
        errs.append(f"{path}: expected OS/Subsys 5.2, got {os_maj}.{os_min}/{sub_maj}.{sub_min}")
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

    # PE32+ DataDirectory starts at opt_off + 112 (NumberOfRvaAndSizes at +108)
    num_rva = struct.unpack_from("<I", data, opt_off + 108)[0]
    exp_rva, exp_size = (0, 0)
    imp_rva, imp_size = (0, 0)
    rel_rva, rel_size = (0, 0)
    if num_rva > 0:
        exp_rva, exp_size = struct.unpack_from("<II", data, opt_off + 112)
    if num_rva > 1:
        imp_rva, imp_size = struct.unpack_from("<II", data, opt_off + 112 + 8)
    if num_rva > 5:
        rel_rva, rel_size = struct.unpack_from("<II", data, opt_off + 112 + 40)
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
            errs.append(f"{path}: XP x64 OpenGL ICD missing exports {missing}")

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
            while toff is not None and toff + 8 <= len(data):
                val = struct.unpack_from("<Q", data, toff)[0]
                if val == 0:
                    break
                if (val & (1 << 63)) == 0:
                    ibn_off = rva_to_off(int(val & 0x7FFFFFFF), sections)
                    sym = read_cstr(data, ibn_off + 2) if ibn_off is not None else "<bad>"
                    if sym in VISTA_PLUS_FORBIDDEN:
                        errs.append(f"{path}: forbidden API on XP x64: {dll_name}!{sym}")
                    if not is_exe and not is_ogl_dll:
                        allowed = XP64_KERNEL_WHITELIST.get(dll_name)
                        if allowed is None:
                            errs.append(f"{path}: disallowed kernel DLL {dll_name}")
                        elif sym not in allowed:
                            errs.append(f"{path}: unwhitelisted import {dll_name}!{sym}")
                count += 1
                toff += 8
            if is_exe and dll_name not in XP64_EXE_DLLS:
                errs.append(f"{path}: disallowed EXE DLL {dll_name}")
            elif is_ogl_dll and dll_name not in WIN2K_OGL_DLLS:
                errs.append(f"{path}: disallowed OpenGL ICD DLL {dll_name}")
            imports_summary.append(f"{dll_name}({count})")
            ioff += 20

    if not errs:
        tag = "EXE64" if is_exe else ("ICD64" if is_ogl_dll else "PE64")
        print(f"  [PASS {tag:5s}] {os.path.basename(path):18s} {len(data):7d} B  csum=0x{stored_csum:08x}  imports: {', '.join(sorted(imports_summary))}")
    return errs


def verify_infs_xp64(dist_dir: str, required_hwids=None) -> list[str]:
    if required_hwids is None:
        required_hwids = REQUIRED_HWIDS_XP64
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

        # Verify SourceDisksFiles exist in dist/winxp64/
        for line in sections.get("sourcedisksfiles", []):
            if "=" in line:
                fname = line.split("=", 1)[0].strip()
                if not os.path.isfile(os.path.join(dist_dir, fname)):
                    errs.append(f"{name}: referenced file missing in {dist_dir}: {fname}")

        # Verify every [Manufacturer] entry has NTamd64 decoration & matching section
        mfr_lines = sections.get("manufacturer", [])
        if not mfr_lines:
            errs.append(f"{name}: missing [Manufacturer] section")
        mfr_secs = []
        for line in mfr_lines:
            if "=" in line:
                parts = [p.strip().lower() for p in line.split("=", 1)[1].split(",") if p.strip()]
                if len(parts) < 2 or "ntamd64" not in parts[1:]:
                    errs.append(f"{name}: [Manufacturer] entry missing NTamd64 decoration: {line}")
                    continue
                target_sec = f"{parts[0]}.ntamd64"
                if target_sec not in sections:
                    errs.append(f"{name}: missing [{target_sec}] section")
                else:
                    mfr_secs.append(target_sec)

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
                    tu = tok.upper()
                    if name.lower() == "rebios_acpi2k.inf" and tu in ACPI_INBOX_OMIT:
                        errs.append(f"{name}: must omit inbox XP x64 ACPI ID {tu}")
                    covered_hwids.add(tu)

    for req in sorted(required_hwids):
        if not any(h == req or h.startswith(req + "&") for h in covered_hwids):
            errs.append(f"Missing required XP x64 HWID coverage: {req}")

    if not errs:
        print(f"  [PASS INFs ] {len(inf_files)} XP x64 NTamd64 INF files validated; all {len(required_hwids)} required HWIDs covered")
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
    dist_dir = pos[0] if pos else "dist/x2l/winxp64"

    required_hwids = REQUIRED_HWIDS_XP64
    exe_name = "x2lxp64.exe"
    board_label = ""
    if board_path:
        with open(board_path, "r", encoding="utf-8") as bf:
            board = json.load(bf)
        os_cfg = dict(board["os"]["win2k"])
        os_cfg.update(board["os"]["winxp64"])
        required_hwids = set(os_cfg["required_hwids"])
        exe_name = os_cfg["exe_name"]
        board_label = f" [{board['name']}]"

    print(f"=== Verifying Windows XP x64 (NT 5.2 AMD64) Driver Pack{board_label} ===")
    all_errs = []

    for sys_path in sorted(glob.glob(os.path.join(dist_dir, "*.sys"))):
        all_errs.extend(verify_pe_xp64(sys_path, is_exe=False, is_dll=False))

    for dll_path in sorted(glob.glob(os.path.join(dist_dir, "*.dll"))):
        bname = os.path.basename(dll_path).lower()
        if bname == "igfxgl32.dll":
            all_errs.extend(verify_pe_win2k(dll_path, is_ogl_dll=True))
        elif bname == "igfxgl2k.dll":
            all_errs.extend(verify_pe_xp64(dll_path, is_exe=False, is_dll=True, is_ogl_dll=True))
        else:
            all_errs.extend(verify_pe_xp64(dll_path, is_exe=False, is_dll=True))

    exe_path = installer_override if installer_override else os.path.join(dist_dir, exe_name)
    if os.path.isfile(exe_path):
        all_errs.extend(verify_pe_xp64(exe_path, is_exe=True, is_dll=False))
    else:
        all_errs.append(f"Missing installer: {exe_path}")

    for util_exe in sorted(glob.glob(os.path.join(dist_dir, "*.exe"))):
        if os.path.basename(util_exe).lower() != exe_name.lower():
            all_errs.extend(verify_pe_xp64(util_exe, is_exe=True, is_dll=False))

    all_errs.extend(verify_infs_xp64(dist_dir, required_hwids))

    if all_errs:
        print("\nVERIFICATION FAILED:")
        for e in all_errs:
            print(f"  [FAIL] {e}")
        return 1

    print("\nALL WINDOWS XP x64 STATIC CHECKS PASSED.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
