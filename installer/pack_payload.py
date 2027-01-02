#!/usr/bin/env python3
"""
pack_payload.py - Board-manifest-driven payload packer for ReBIOS Retro Drivers.

Reads a board manifest (boards/<board>.json), optionally stages that board's
selected binaries & INFs into dist/<board>/<os>/, and generates a self-contained
C data module (payload_data.h / payload_data.c) with embedded file blobs,
board branding/configuration constants, boot-storage tables, and HWID -> INF
matching tables extracted directly from the board's INFs.
"""

import json
import os
import re
import shutil
import sys

GROUP_MAP = {
    "CHIPSET":  1 << 0,
    "EMMC":     1 << 1,
    "USB":      1 << 2,
    "AUDIO":    1 << 3,
    "DISPLAY":  1 << 4,
    "NET":      1 << 5,
    "PLATFORM": 1 << 6,
}

DEST_MAP = {
    "INF":         0,
    "STAGE":       1,
    "SYS_DRIVERS": 2,
    "IOSUBSYS":    3,
    "SYSTEM":      4,
}

BOOT_KIND_MAP = {
    "scsi_pnp":    0,
    "xhci_boot":   1,
    "usbsto_boot": 2,
}

STAGE_CLEAN_EXTS = {".inf", ".oem", ".sys", ".mpd", ".drv", ".vxd", ".pdr", ".dll", ".pci", ".exe"}
HWID_TOKEN_RE = re.compile(r"(?:(?:PCI|USB|ACPI|LPUSBSTOR)\\[A-Z0-9&_]+|\*PNP[0-9A-F]{4})", re.IGNORECASE)


def c_ident(name: str) -> str:
    return "g_blob_" + re.sub(r"[^A-Za-z0-9]", "_", name)


def c_str(s: str) -> str:
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def extract_inf_hwids(inf_path: str) -> list[str]:
    """Extract HWIDs from model install lines (excluding [Strings] and HKR lines)."""
    hwids = []
    seen = set()
    with open(inf_path, "r", encoding="utf-8", errors="replace") as f:
        txt = f.read()
    cur_sec = ""
    for raw_line in txt.splitlines():
        in_q = False
        chars = []
        for ch in raw_line:
            if ch == '"':
                in_q = not in_q
            elif ch == ";" and not in_q:
                break
            chars.append(ch)
        st = "".join(chars).strip()
        if not st:
            continue
        if st.startswith("[") and st.endswith("]"):
            cur_sec = st[1:-1].strip().lower()
            continue
        if cur_sec == "strings" or st.upper().startswith("HKR,"):
            continue
        if "=" not in st:
            continue
        rhs = st.split("=", 1)[1]
        for tok in HWID_TOKEN_RE.findall(rhs):
            tu = tok.upper()
            if tu not in seen:
                seen.add(tu)
                hwids.append(tu)
    return hwids


def get_os_cfg(board: dict, target_os: str) -> dict:
    """Resolve per-OS config, letting winxp64 inherit shared fields from win2k."""
    if target_os == "winxp64":
        cfg = dict(board["os"]["win2k"])
        cfg.update(board["os"]["winxp64"])
        if "payload" not in board["os"]["winxp64"]:
            expanded = []
            has_wow32 = any(e[0].lower() == "igfxgl32.dll" for e in cfg["payload"])
            for e in cfg["payload"]:
                expanded.append(e)
                if e[0].lower() == "igfxgl2k.dll" and not has_wow32:
                    expanded.append(["igfxgl32.dll", e[1], e[2], False])
            cfg["payload"] = expanded
        return cfg
    return dict(board["os"][target_os])


def build_nt4_txtsetup_oem(board: dict, os_cfg: dict) -> bytes:
    """Generate an NT 4.0 F6 TXTSETUP.OEM for the board's boot storage miniports."""
    svcs = os_cfg.get("boot_services", [])
    board_name = board["name"]
    disk_tag = svcs[0]["sys"] if svcs else "txtsetup.oem"
    lines = [
        f"; TXTSETUP.OEM - Windows NT 4.0 F6 Storage Drivers for {board_name}",
        "",
        "[Disks]",
        f'd1 = "{board_name} Windows NT 4.0 Storage Driver Disk", \\{disk_tag}, \\',
        "",
        "[Defaults]",
        f'scsi = {svcs[0]["service"]}' if svcs else "",
        "",
        "[scsi]",
    ]
    for s in svcs:
        desc = s.get("desc", f"{board_name} {s['service']} Storage Controller (NT4)")
        lines.append(f'{s["service"]} = "{desc}"')
    lines.append("")
    for s in svcs:
        svc = s["service"]
        sysf = s["sys"]
        lines.extend([
            f"[Files.scsi.{svc}]",
            f"driver = d1, {sysf}, {svc}",
            "",
            f"[Config.{svc}]",
            'value = "", Tag, REG_DWORD, 20',
            "",
        ])
    return ("\r\n".join(lines) + "\r\n").encode("ascii")


def main() -> int:
    args = sys.argv[1:]
    board_path = None
    target_os = None
    stage_dist = None
    pos = []

    i = 0
    while i < len(args):
        if args[i] == "--board" and i + 1 < len(args):
            board_path = args[i + 1]
            i += 2
        elif args[i] == "--os" and i + 1 < len(args):
            target_os = args[i + 1].lower()
            i += 2
        elif args[i] == "--stage-dist" and i + 1 < len(args):
            stage_dist = args[i + 1]
            i += 2
        else:
            pos.append(args[i])
            i += 1

    if not board_path or target_os not in ("win98", "win2k", "winxp64", "nt4") or len(pos) != 3:
        print(
            "Usage: pack_payload.py --board <boards/x.json> --os win98|win2k|winxp64|nt4 "
            "[--stage-dist <dist_dir>] <drv_stage_dir> <out_h> <out_c>",
            file=sys.stderr,
        )
        return 1

    drv_stage_dir, out_h, out_c = pos
    with open(board_path, "r", encoding="utf-8") as bf:
        board = json.load(bf)

    os_cfg = get_os_cfg(board, target_os)
    win98_exe = board["os"]["win98"]["exe_name"]
    nt4_exe = board["os"]["nt4"]["exe_name"]
    win2k_exe = board["os"]["win2k"]["exe_name"]
    winxp64_exe = board["os"]["winxp64"]["exe_name"]

    hdr_name = os.path.basename(out_h)
    guard = re.sub(r"[^A-Za-z0-9]", "_", hdr_name).upper()
    os.makedirs(os.path.dirname(os.path.abspath(out_h)), exist_ok=True)
    os.makedirs(os.path.dirname(os.path.abspath(out_c)), exist_ok=True)

    if stage_dist:
        os.makedirs(stage_dist, exist_ok=True)
        for existing in os.listdir(stage_dist):
            ext = os.path.splitext(existing)[1].lower()
            p = os.path.join(stage_dist, existing)
            if (ext in STAGE_CLEAN_EXTS or existing.lower() == "winsinfo.exe") and os.path.isfile(p):
                os.remove(p)

    payload_rows = []
    hwid_rows = []
    seen_hwids = set()
    total_bytes = 0
    inf_count = 0
    bin_count = 0

    for entry in os_cfg["payload"]:
        fname = entry[0]
        group_bit = GROUP_MAP[entry[1]]
        dest_kind = DEST_MAP[entry[2]]
        is_boot = bool(entry[3]) if len(entry) >= 4 else False
        flags = 1 if is_boot else 0

        full_path = os.path.join(drv_stage_dir, fname)
        if not os.path.isfile(full_path):
            print(f"pack_payload.py error: missing {full_path}", file=sys.stderr)
            return 1

        if stage_dist:
            shutil.copy2(full_path, os.path.join(stage_dist, fname))

        with open(full_path, "rb") as f:
            raw = f.read()
        total_bytes += len(raw)
        sym = c_ident(fname)
        payload_rows.append((sym, fname, group_bit, dest_kind, flags, raw))

        if dest_kind == DEST_MAP["INF"]:
            inf_count += 1
            for hw in extract_inf_hwids(full_path):
                if hw not in seen_hwids:
                    seen_hwids.add(hw)
                    hwid_rows.append((hw, fname, group_bit))
        else:
            bin_count += 1

    if target_os == "nt4" and os_cfg.get("boot_services"):
        oem_bytes = build_nt4_txtsetup_oem(board, os_cfg)
        if stage_dist:
            with open(os.path.join(stage_dist, "txtsetup.oem"), "wb") as f_oem:
                f_oem.write(oem_bytes)
        total_bytes += len(oem_bytes)
        payload_rows.append((c_ident("txtsetup.oem"), "txtsetup.oem", GROUP_MAP["EMMC"], DEST_MAP["INF"], 1, oem_bytes))

    group_labels = os_cfg["group_labels"]
    if len(group_labels) != 7:
        print(f"pack_payload.py error: expected 7 group_labels in {board_path}", file=sys.stderr)
        return 1

    h_lines = [
        "/* Auto-generated by installer/pack_payload.py — do not edit manually. */",
        f"#ifndef {guard}",
        f"#define {guard}",
        "",
        f"#define BOARD_ID             {c_str(board['id'])}",
        f"#define BOARD_NAME           {c_str(board['name'])}",
        f"#define BOARD_SOC            {c_str(board['soc'])}",
        f"#define BOARD_EXE_NAME       {c_str(os_cfg['exe_name'])}",
        f"#define BOARD_WIN98_EXE_NAME {c_str(win98_exe)}",
        f"#define BOARD_NT4_EXE_NAME   {c_str(nt4_exe)}",
        f"#define BOARD_WIN2K_EXE_NAME {c_str(win2k_exe)}",
        f"#define BOARD_WINXP64_EXE_NAME {c_str(winxp64_exe)}",
        f"#define BOARD_STAGE_DIR      {c_str(os_cfg['stage_dir'])}",
        f"#define BOARD_CLASS_NAME     {c_str(os_cfg['class_name'])}",
        f"#define BOARD_TITLE          {c_str(os_cfg['title'])}",
        f"#define BOARD_SHORT_NAME     {c_str(os_cfg['short_name'])}",
        f"#define BOARD_BANNER         {c_str(os_cfg['banner'])}",
        f"#define BOARD_XHCI_LABEL     {c_str(os_cfg['xhci_label'])}",
        f"#define BOARD_XHCI_HELP      {c_str(os_cfg['xhci_help'])}",
        f"#define BOARD_INF_COUNT      {inf_count}u",
        f"#define BOARD_BIN_COUNT      {bin_count}u",
        f"#define BOARD_PACK_SUMMARY   {c_str(f'Contains {bin_count} driver binaries and {inf_count} INFs for ' + board['name'] + '.')}",
        "",
    ]

    for idx, lbl in enumerate(group_labels):
        h_lines.append(f"#define BOARD_GROUP_LABEL_{idx}  {c_str(lbl)}")
    h_lines.append("")

    if target_os == "win98":
        h_lines.append(f"#define BOARD_INTRO          {c_str(os_cfg['intro'])}")
        irq_mp = os_cfg.get("irq_miniport")
        if irq_mp:
            h_lines.append(f"#define BOARD_IRQ_MINIPORT_KEY  {c_str(irq_mp['key'])}")
            h_lines.append(f"#define BOARD_IRQ_MINIPORT_FILE {c_str(irq_mp['file'])}")
            h_lines.append(f"#define BOARD_IRQ_MINIPORT_NAME {c_str(irq_mp['name'])}")
        bridge_hwids = os_cfg.get("pci_bridge_hwids", [])
        h_lines.append(f"#define PCI_BRIDGE_HWID_COUNT {len(bridge_hwids)}u")
        h_lines.append("extern const char * const g_PciBridgeHwids[PCI_BRIDGE_HWID_COUNT];")
        h_lines.append("")
    else:
        boot_svcs = os_cfg.get("boot_services", [])
        cddb = os_cfg.get("critical_db", [])
        h_lines.extend([
            f"#define BOARD_PREP_LABEL     {c_str(os_cfg['prep_label'])}",
            f"#define BOARD_PREP_STATUS    {c_str(os_cfg['prep_status'])}",
            f"#define BOARD_PREP_HELP      {c_str(os_cfg['prep_help'])}",
            "",
            "#define BOOT_SVC_KIND_SCSI_PNP   0u",
            "#define BOOT_SVC_KIND_XHCI_BOOT  1u",
            "#define BOOT_SVC_KIND_USBSTO_BOOT 2u",
            "",
            "typedef struct BOOT_SERVICE_ENTRY {",
            "    const char  *service_name;",
            "    const char  *sys_file;",
            "    const char  *load_group;",
            "    unsigned int kind;",
            "} BOOT_SERVICE_ENTRY;",
            "",
            "typedef struct CRITICAL_DB_ENTRY {",
            "    const char *cddb_key;",
            "    const char *service_name;",
            "    const char *class_guid;",
            "} CRITICAL_DB_ENTRY;",
            "",
            f"#define BOOT_SVC_COUNT    {len(boot_svcs)}u",
            f"#define CRITICAL_DB_COUNT {len(cddb)}u",
            "extern const BOOT_SERVICE_ENTRY g_BootServices[BOOT_SVC_COUNT];",
        ])
        if cddb:
            h_lines.append("extern const CRITICAL_DB_ENTRY  g_CriticalDbEntries[CRITICAL_DB_COUNT];")
        h_lines.append("")

    h_lines.extend([
        "#define GRP_CHIPSET   (1u << 0)",
        "#define GRP_EMMC      (1u << 1)",
        "#define GRP_USB       (1u << 2)",
        "#define GRP_AUDIO     (1u << 3)",
        "#define GRP_DISPLAY   (1u << 4)",
        "#define GRP_NET       (1u << 5)",
        "#define GRP_PLATFORM  (1u << 6)",
        "#define GRP_ALL       0x7Fu",
        "",
        "#define DEST_INF         0u",
        "#define DEST_STAGE       1u",
        "#define DEST_SYS_DRIVERS 2u",
        "#define DEST_IOSUBSYS    3u",
        "#define DEST_SYSTEM      4u",
        "",
        "#define PAYLOAD_FLAG_BOOT_STORAGE (1u << 0)",
        "",
        "typedef struct PAYLOAD_ENTRY {",
        "    const char          *name;",
        "    unsigned int         group_mask;",
        "    unsigned int         dest_kind;",
        "    unsigned int         flags;",
        "    unsigned int         size;",
        "    const unsigned char *data;",
        "} PAYLOAD_ENTRY;",
        "",
        "typedef struct HWID_ENTRY {",
        "    const char  *hwid;",
        "    const char  *inf_name;",
        "    unsigned int group_bit;",
        "} HWID_ENTRY;",
        "",
        f"#define PAYLOAD_COUNT      {len(payload_rows)}u",
        f"#define PAYLOAD_TOTAL_SIZE {total_bytes}u",
        f"#define HWID_COUNT         {len(hwid_rows)}u",
        "",
        "extern const PAYLOAD_ENTRY g_PayloadEntries[PAYLOAD_COUNT];",
        "extern const HWID_ENTRY    g_HwidEntries[HWID_COUNT];",
        "",
        f"#endif /* {guard} */",
        "",
    ])

    with open(out_h, "w", encoding="utf-8") as fh:
        fh.write("\n".join(h_lines))

    c_lines = [
        "/* Auto-generated by installer/pack_payload.py — do not edit manually. */",
        f'#include "{hdr_name}"',
        "",
    ]
    for sym, _, _, _, _, raw in payload_rows:
        c_lines.append(f"static const unsigned char {sym}[{len(raw)}] = {{")
        for off in range(0, len(raw), 16):
            chunk = raw[off : off + 16]
            c_lines.append("    " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
        c_lines.append("};")
        c_lines.append("")

    c_lines.append("const PAYLOAD_ENTRY g_PayloadEntries[PAYLOAD_COUNT] = {")
    for sym, fname, group_bit, dest_kind, flags, raw in payload_rows:
        c_lines.append(
            f"    {{ {c_str(fname)}, 0x{group_bit:02x}u, {dest_kind}u, 0x{flags:02x}u, {len(raw)}u, {sym} }},"
        )
    c_lines.append("};")
    c_lines.append("")

    c_lines.append("const HWID_ENTRY g_HwidEntries[HWID_COUNT] = {")
    for hw, inf_name, group_bit in hwid_rows:
        c_lines.append(f"    {{ {c_str(hw)}, {c_str(inf_name)}, 0x{group_bit:02x}u }},")
    c_lines.append("};")
    c_lines.append("")

    if target_os == "win98":
        bridge_hwids = os_cfg.get("pci_bridge_hwids", [])
        c_lines.append("const char * const g_PciBridgeHwids[PCI_BRIDGE_HWID_COUNT] = {")
        for bh in bridge_hwids:
            c_lines.append(f"    {c_str(bh)},")
        c_lines.append("};")
        c_lines.append("")
    else:
        c_lines.append("const BOOT_SERVICE_ENTRY g_BootServices[BOOT_SVC_COUNT] = {")
        for svc in os_cfg.get("boot_services", []):
            kind_val = BOOT_KIND_MAP[svc["kind"]]
            c_lines.append(
                f"    {{ {c_str(svc['service'])}, {c_str(svc['sys'])}, {c_str(svc['group'])}, {kind_val}u }},"
            )
        c_lines.append("};")
        c_lines.append("")

        if os_cfg.get("critical_db"):
            c_lines.append("const CRITICAL_DB_ENTRY g_CriticalDbEntries[CRITICAL_DB_COUNT] = {")
            for key, svc_name, guid in os_cfg.get("critical_db", []):
                c_lines.append(f"    {{ {c_str(key)}, {c_str(svc_name)}, {c_str(guid)} }},")
            c_lines.append("};")
            c_lines.append("")

    with open(out_c, "w", encoding="utf-8") as fc:
        fc.write("\n".join(c_lines))

    print(
        f"pack_payload ({board['id']}/{target_os}): packed {len(payload_rows)} files "
        f"({total_bytes} B), {len(hwid_rows)} HWIDs"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
