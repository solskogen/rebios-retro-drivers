#!/usr/bin/env python3
"""Run Clang Static Analyzer + focused clang-tidy checks across all MinGW CUs."""

import concurrent.futures
import json
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TIDY_CHECKS = ",".join([
    "-*",
    "bugprone-sizeof-expression",
    "bugprone-branch-clone",
    "bugprone-suspicious-memset-usage",
    "bugprone-infinite-loop",
    "bugprone-integer-division",
    "bugprone-redundant-branch-condition",
    "bugprone-too-small-loop-variable",
    "clang-analyzer-core.*",
    "-clang-analyzer-core.StackAddressEscape",
    "clang-analyzer-deadcode.*",
    "-clang-analyzer-deadcode.DeadStores",
])


def run_one(entry: dict) -> tuple[str, int, str]:
    rel = os.path.relpath(entry["file"], ROOT)
    # Use clang-tidy with clang-analyzer + bugprone checks against compile_commands.json
    cmd = [
        "clang-tidy",
        "-p", ROOT,
        f"-checks={TIDY_CHECKS}",
        "--header-filter=^(common|drivers|installer|tests)/.*",
        "--quiet",
        entry["file"],
    ]
    res = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    out = (res.stdout or "") + (res.stderr or "")
    # Filter clang-tidy summary noise lines ("N warnings generated.")
    lines = [
        ln for ln in out.splitlines()
        if not ln.startswith("Suppressed ")
        and not ln.endswith(" warnings generated.")
        and not ln.endswith(" warning generated.")
        and "Use -header-filter=" not in ln
        and "Use -system-headers" not in ln
    ]
    return rel, res.returncode, "\n".join(lines).strip()


def main() -> int:
    cc_path = os.path.join(ROOT, "compile_commands.json")
    if not os.path.isfile(cc_path):
        print("compile_commands.json missing; run tools/gen_compile_commands.py first", file=sys.stderr)
        return 1

    with open(cc_path, "r", encoding="utf-8") as f:
        entries = json.load(f)

    # Skip vmhal9x.c if ddraw headers aren't in mingw-w64; otherwise analyze everything
    findings = 0
    errors = 0
    workers = min(8, os.cpu_count() or 4)
    print(f"=== Running clang-tidy + Clang Static Analyzer on {len(entries)} files ({workers} workers) ===")
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
        for rel, rc, out in ex.map(run_one, entries):
            if rc != 0:
                errors += 1
                print(f"\n[ERROR] {rel} (exit {rc})")
                if out:
                    print(out)
            elif out:
                findings += 1
                print(f"\n[FINDINGS] {rel}")
                print(out)
            else:
                print(f"  [CLEAN] {rel}")

    print(f"\nSummary: {len(entries)} files checked, {findings} with findings, {errors} parse/tool errors.")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
