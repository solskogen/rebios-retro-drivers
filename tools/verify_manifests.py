#!/usr/bin/env python3
"""
verify_manifests.py - Contract tests for boards/*.json, shared INFs, Makefile,
and runtime INF-patching strings in installer/inst98.c & installer/inst2k.c.

Prevents silent STOP 0x7B boot failures, broken /PREPAREBOOT CDDB wiring,
broken /XHCITAKEOVER INF patching, and Win98 NO_DRV PCI-bridge regressions.
"""

import glob
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HWID_RE = re.compile(r"(?:(?:PCI|USB|ACPI|LPUSBSTOR)\\[A-Z0-9&_]+|\*PNP[0-9A-F]{4})", re.IGNORECASE)
OUR_PROVIDERS = ("rebios retro", "radxa x2l", "lattepanda iota")


def find_source_inf(filename: str) -> str | None:
    hits = glob.glob(os.path.join(ROOT, "drivers", "*", filename))
    return hits[0] if hits else None


def parse_inf(path: str) -> tuple[dict[str, list[str]], dict[str, str]]:
    sections: dict[str, list[str]] = {}
    strings: dict[str, str] = {}
    cur = None
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for raw in f:
            in_q = False
            buf = []
            for ch in raw:
                if ch == '"':
                    in_q = not in_q
                elif ch == ";" and not in_q:
                    break
                buf.append(ch)
            st = "".join(buf).strip()
            if not st:
                continue
            if st.startswith("[") and st.endswith("]"):
                cur = st[1:-1].strip().lower()
                sections.setdefault(cur, [])
            elif cur is not None:
                sections[cur].append(st)
                if cur == "strings" and "=" in st:
                    k, v = st.split("=", 1)
                    strings[k.strip().lower()] = v.strip().strip('"')
    return sections, strings


def resolve_inf_str(val: str, strings: dict[str, str]) -> str:
    val = val.strip().strip('"')
    if val.startswith("%") and val.endswith("%") and len(val) > 2:
        return strings.get(val[1:-1].lower(), val)
    return val


def extract_inf_model_lines(sections: dict[str, list[str]]) -> list[tuple[str, list[str]]]:
    """Return list of (install_section_upper, [hwid_upper, ...]) from Manufacturer model sections."""
    out = []
    mfr_secs = []
    for line in sections.get("manufacturer", []):
        if "=" not in line:
            continue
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
            install_sec = rhs.split(",", 1)[0].strip().upper()
            hwids = [h.upper() for h in HWID_RE.findall(rhs)]
            if hwids:
                out.append((install_sec, hwids))
    return out


def check_runtime_inf_patches() -> list[str]:
    """Verify exact literal strings patched by inst98.c and inst2k.c exist in source INFs."""
    errs = []
    xhci98 = os.path.join(ROOT, "drivers/usb_xhci/xhci98.inf")
    with open(xhci98, "r", encoding="utf-8") as f:
        txt98 = f.read()
    if "hkr,,enablexhcitakeover,1,00" not in txt98.lower():
        errs.append("xhci98.inf missing 'HKR,,EnableXhciTakeover,1,00' required by inst98.c")

    xhci2k = os.path.join(ROOT, "drivers/usb_xhci/xhci2k.inf")
    with open(xhci2k, "r", encoding="utf-8") as f:
        txt2k = f.read()
    for needle in (
        "EnableXhciTakeover,0x00010001,0",
        "StartType=3",
        "LoadOrderGroup=Base",
    ):
        if needle not in txt2k:
            errs.append(f"xhci2k.inf missing literal '{needle}' required by inst2k.c patch_xhci_takeover_inf()")
    return errs


def check_makefile_sync(boards: dict[str, dict]) -> list[str]:
    errs = []
    mk_path = os.path.join(ROOT, "Makefile")
    with open(mk_path, "r", encoding="utf-8") as f:
        mk = f.read()

    m = re.search(r"^BOARDS\s*:=\s*(.+)$", mk, re.MULTILINE)
    if not m:
        return ["Makefile missing BOARDS := definition"]
    mk_boards = set(m.group(1).split())
    if mk_boards != set(boards.keys()):
        errs.append(f"Makefile BOARDS={sorted(mk_boards)} != boards/*.json={sorted(boards.keys())}")

    for bid, b in boards.items():
        var = f"EXE_{bid}"
        vm = re.search(rf"^{re.escape(var)}\s*:=\s*(\S+)$", mk, re.MULTILINE)
        expected = b.get("exe_name", "")
        if not expected:
            errs.append(f"boards/{bid}.json missing top-level exe_name")
        elif not vm:
            errs.append(f"Makefile missing {var}")
        elif vm.group(1) != expected:
            errs.append(f"Makefile {var}={vm.group(1)} != boards/{bid}.json ({expected})")
        for os_key in ("win98", "win2k", "winxp64", "nt4"):
            if b["os"][os_key].get("exe_name") != expected:
                errs.append(
                    f"boards/{bid}.json os.{os_key}.exe_name={b['os'][os_key].get('exe_name')} != {expected}"
                )
    return errs


def check_board(bid: str, board: dict) -> list[str]:
    errs = []
    raw_txt = json.dumps(board).lower()
    if "r8153" in raw_txt or "pid_8153" in raw_txt:
        errs.append(f"{bid}: dropped usb_r8153 still referenced in manifest")

    # --- Win98 checks ---
    w98 = board["os"]["win98"]
    seen98 = set()
    w98_files = {}
    for entry in w98["payload"]:
        fname, grp, dest = entry[0], entry[1], entry[2]
        fl = fname.lower()
        if fl in seen98:
            errs.append(f"{bid}/win98: duplicate payload entry '{fname}'")
        seen98.add(fl)
        w98_files[fl] = (grp, dest)
        if dest == "INF":
            inf_path = find_source_inf(fname)
            if not inf_path:
                errs.append(f"{bid}/win98: source INF not found for '{fname}'")
            else:
                secs, strs = parse_inf(inf_path)
                prov = ""
                for line in secs.get("version", []):
                    if line.lower().startswith("provider") and "=" in line:
                        prov = resolve_inf_str(line.split("=", 1)[1], strs)
                if not any(p in prov.lower() for p in OUR_PROVIDERS):
                    errs.append(
                        f"{bid}/win98: {fname} Provider='{prov}' not matched by inst98.c IsOurInfProvider()"
                    )

    irq_mp = w98.get("irq_miniport")
    if irq_mp is not None:
        mp_file = irq_mp["file"].lower()
        if mp_file not in w98_files or w98_files[mp_file][1] != "SYSTEM":
            errs.append(f"{bid}/win98: irq_miniport '{irq_mp['file']}' must be in payload with dest SYSTEM")
        if not re.fullmatch(r"[0-9A-Fa-f]{8}", irq_mp["key"]):
            errs.append(f"{bid}/win98: invalid irq_miniport key '{irq_mp['key']}'")

    chip98_path = find_source_inf("rebios_chipset.inf")
    if chip98_path:
        secs, _ = parse_inf(chip98_path)
        model_map = {}
        for inst_sec, hwids in extract_inf_model_lines(secs):
            for h in hwids:
                model_map[h] = inst_sec
        for bh in w98.get("pci_bridge_hwids", []):
            full_hwid = f"PCI\\{bh.upper()}"
            sec = model_map.get(full_hwid)
            if sec != "PCI_BRIDGE_DRV":
                errs.append(
                    f"{bid}/win98: pci_bridge_hwid '{full_hwid}' maps to '{sec}' in rebios_chipset.inf (must be PCI_BRIDGE_DRV)"
                )

    # --- Win2k / XP x64 /PREPAREBOOT boot-storage contract ---
    w2k = board["os"]["win2k"]
    seen2k = set()
    boot_sys = set()
    boot_infs = []
    for entry in w2k["payload"]:
        fname, grp, dest, is_boot = entry[0], entry[1], entry[2], bool(entry[3])
        fl = fname.lower()
        if fl in seen2k:
            errs.append(f"{bid}/win2k: duplicate payload entry '{fname}'")
        seen2k.add(fl)
        if is_boot:
            if dest == "SYS_DRIVERS":
                boot_sys.add(fl)
            elif dest == "INF":
                boot_infs.append(fname)

    boot_svc_names = set()
    for svc in w2k["boot_services"]:
        sname = svc["service"]
        sfile = svc["sys"].lower()
        boot_svc_names.add(sname)
        if sfile not in boot_sys:
            errs.append(
                f"{bid}/win2k: boot_service '{sname}' file '{svc['sys']}' missing or not boot_storage=true in payload"
            )

    # Collect HWIDs covered by boot_storage=true INFs
    boot_inf_hwids = set()
    for inf_name in boot_infs:
        inf_path = find_source_inf(inf_name)
        if not inf_path:
            errs.append(f"{bid}/win2k: source boot INF not found for '{inf_name}'")
            continue
        secs, _ = parse_inf(inf_path)
        for _, hwids in extract_inf_model_lines(secs):
            boot_inf_hwids.update(hwids)

    for cddb_key, svc_name, _guid in w2k["critical_db"]:
        if svc_name not in boot_svc_names:
            errs.append(f"{bid}/win2k: critical_db '{cddb_key}' references unknown boot_service '{svc_name}'")
        expected_hwid = cddb_key.replace("#", "\\").upper()
        if expected_hwid not in boot_inf_hwids:
            errs.append(
                f"{bid}/win2k: critical_db '{cddb_key}' ({expected_hwid}) not claimed by any boot_storage=true INF"
            )

    # --- NT 4.0 /PREPAREBOOT boot-storage contract ---
    nt4 = board["os"].get("nt4")
    if not nt4:
        errs.append(f"{bid}: missing os.nt4 section")
    else:
        seen_nt4 = set()
        nt4_boot_sys = set()
        for entry in nt4["payload"]:
            fname, grp, dest, is_boot = entry[0], entry[1], entry[2], bool(entry[3])
            fl = fname.lower()
            if fl in seen_nt4:
                errs.append(f"{bid}/nt4: duplicate payload entry '{fname}'")
            seen_nt4.add(fl)
            if is_boot and dest == "SYS_DRIVERS":
                nt4_boot_sys.add(fl)
        for svc in nt4.get("boot_services", []):
            sfile = svc["sys"].lower()
            if sfile not in nt4_boot_sys:
                errs.append(
                    f"{bid}/nt4: boot_service '{svc['service']}' file '{svc['sys']}' missing or not boot_storage=true in payload"
                )

    return errs


def main() -> int:
    print("=== Verifying Board Manifests & Installer/INF Contracts ===")
    board_files = sorted(glob.glob(os.path.join(ROOT, "boards", "*.json")))
    if not board_files:
        print("FAIL: no boards/*.json manifests found", file=sys.stderr)
        return 1

    boards = {}
    all_errs = []
    for bf in board_files:
        with open(bf, "r", encoding="utf-8") as f:
            b = json.load(f)
        bid = b["id"]
        boards[bid] = b
        errs = check_board(bid, b)
        if not errs:
            w2k = b["os"]["win2k"]
            print(
                f"  [PASS] boards/{bid}.json "
                f"(boot_svcs={len(w2k['boot_services'])}, cddb={len(w2k['critical_db'])}, "
                f"bridges={len(b['os']['win98'].get('pci_bridge_hwids', []))})"
            )
        all_errs.extend(errs)

    patch_errs = check_runtime_inf_patches()
    if not patch_errs:
        print("  [PASS] runtime INF patch targets (xhci98.inf + xhci2k.inf)")
    all_errs.extend(patch_errs)

    mk_errs = check_makefile_sync(boards)
    if not mk_errs:
        print(f"  [PASS] Makefile BOARDS/EXE sync ({', '.join(sorted(boards.keys()))})")
    all_errs.extend(mk_errs)

    if all_errs:
        for e in all_errs:
            print(f"  [FAIL] {e}", file=sys.stderr)
        return 1

    print("ALL MANIFEST & CONTRACT CHECKS PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
