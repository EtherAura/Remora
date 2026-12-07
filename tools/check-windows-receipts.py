#!/usr/bin/env python3
"""check-windows-receipts.py: may this Windows installer be published? (bd remora-26w7.4)

    check-windows-receipts.py --installer Remora-X-windows-x64-setup.exe --require tcg[,whpx] RECEIPT...

Each RECEIPT is the receipt.json tools/windows-installer-smoke.ps1 wrote. The gate passes only when,
for every accelerator --require names, some receipt for THIS installer passed every stage a passing
run must have. "This installer" is its SHA-256: a receipt for any other build, an earlier one
included, is evidence about something else and is ignored, with a note saying so.

A receipt's own "result" is not trusted. Every stage is read again: a required stage that failed,
was skipped, or is missing fails the gate, and the first such stage is named with its detail so the
log says where the install or boot went wrong. Negative controls that exist must each have been
caught. Exit 0 when the gate passes, 1 when it does not, 2 on usage errors. Stdlib only.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import sys
from pathlib import Path

# The stages a run must have passed to count, in the order the harness runs them. A receipt that
# lacks one came from a run that never got there, or from a harness too old to check it.
REQUIRED_STAGES = ("host", "installer", "clean-profile", "install", "digests", "loads", "guest-start",
                   "docker", "warm-start", "stop", "restart-keeps-data", "final-stop", "uninstall",
                   "restore-profile")
# A WHPX receipt is the first-Connect evidence (bd remora-26w7.3): it counts only if Android booted
# on the default runner and opened an app. Under TCG Android is not practical, so it is not asked.
REQUIRED_BY_ACCEL = {"whpx": ("android-connect", "android-app")}
ACCELS = ("tcg", "whpx")


def sha256_of(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def judge(receipt: dict, want_sha: str) -> tuple[bool, str]:
    """(counts, why): whether this receipt is passing evidence for the installer with want_sha."""
    if receipt.get("schema") != 1:
        return False, f"unknown receipt schema {receipt.get('schema')!r}"
    got_sha = str((receipt.get("installer") or {}).get("sha256", "")).lower()
    if got_sha != want_sha:
        return False, f"it tested installer {got_sha[:12] or '(none)'}, not {want_sha[:12]}"
    stages = {s.get("name"): s for s in receipt.get("stages") or [] if isinstance(s, dict)}
    for name in REQUIRED_STAGES + REQUIRED_BY_ACCEL.get(receipt.get("accel"), ()):
        s = stages.get(name)
        if s is None:
            return False, f"stage {name} is missing from the receipt"
        if s.get("status") != "passed":
            detail = str(s.get("detail") or "").strip()
            return False, f"stage {name} {s.get('status', 'has no status')}: {detail}" if detail else \
                f"stage {name} {s.get('status', 'has no status')}"
    for s in stages.values():
        if s.get("required") and s.get("status") != "passed" and s.get("name") not in REQUIRED_STAGES:
            return False, f"stage {s.get('name')} {s.get('status')}: {s.get('detail', '')}".rstrip(": ")
    for c in receipt.get("negativeControls") or []:
        if c.get("status") == "NOT CAUGHT":
            return False, f"negative control {c.get('runtime')}: {c.get('detail', 'not caught')}"
    return True, f"passed on {(receipt.get('host') or {}).get('windows', 'Windows')} " \
                 f"build {(receipt.get('host') or {}).get('build', '?')}"


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--installer", required=True, help="the installer to be published (path), or its sha256")
    ap.add_argument("--require", default="tcg", help="comma-separated accelerators that need a passing receipt")
    ap.add_argument("receipts", nargs="*", type=Path)
    args = ap.parse_args(argv)

    want = args.installer.strip().lower()
    p = Path(args.installer)
    if p.is_file():
        want = sha256_of(p)
    elif len(want) != 64 or any(c not in "0123456789abcdef" for c in want):
        print(f"check-windows-receipts: {args.installer} is neither a file nor a sha256", file=sys.stderr)
        return 2
    required = [a.strip() for a in args.require.split(",") if a.strip()]
    unknown = [a for a in required if a not in ACCELS]
    if not required or unknown:
        print(f"check-windows-receipts: --require takes {', '.join(ACCELS)}", file=sys.stderr)
        return 2

    print(f"installer sha256 {want}")
    evidence: dict[str, list[str]] = {a: [] for a in required}
    for path in args.receipts:
        try:
            receipt = json.loads(path.read_text(encoding="utf-8-sig"))
        except (OSError, ValueError) as e:
            print(f"  {path}: unreadable ({e})")
            continue
        accel = receipt.get("accel")
        ok, why = judge(receipt, want)
        print(f"  {path} [{accel}]: {'counts' if ok else 'does not count'}: {why}")
        if ok and accel in evidence:
            evidence[accel].append(str(path))

    missing = [a for a in required if not evidence[a]]
    if missing:
        print(f"GATE CLOSED: no passing receipt for this installer under {', '.join(missing)}")
        return 1
    print(f"GATE OPEN: passing receipts under {', '.join(required)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
