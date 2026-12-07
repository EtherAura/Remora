#!/usr/bin/env python3
"""windows-whpx-promote.py: promote a Remora prerelease once its installer passed under WHPX.

    windows-whpx-promote.py --config ~/.config/remora/whpx-promote.conf [--dry-run] [--retry TAG]

release.yml publishes every version as a PRERELEASE: its installer has passed the TCG smoke on
GitHub, but GitHub's runners have no Windows Hypervisor Platform. This program, run by a timer on a
machine that can reach a WHPX fixture host, finishes the job (bd remora-26w7.4): for the newest
prerelease it downloads the exact installer, runs tools/windows-whpx-fixture.sh on the first
configured host that is available now, and checks the receipt with tools/check-windows-receipts.py.
A pass uploads the receipt to the release and makes it the latest release; a failure is recorded
(and filed in the tracker) and that tag is not tried again until --retry names it. No host
available is not a failure: the next run tries again, which is why a host that is often offline is
fine.

The config is INI:

    [promote]
    repo = EtherAura/Remora
    work = /mnt/Games/scratch/remora-whpx-promote   ; downloads and results
    state = ~/.local/state/remora/whpx-promote.json
    tracker = /path/to/the/Remora/checkout             ; optional: where `bd create` files failures

    [host dev-host] ; tried in this order
    host = local               ; or an ssh name
    base = /mnt/Build/windows-vm/storage
    scratch = /mnt/Games/scratch
    qemu_image = dockurr/windows:6.06
    port = 2244
    known_hosts = ~/.local/state/remora/whpx-known-hosts-dev-host
    min_free_gib = 16          ; local hosts only: skip while the machine is short of memory

The last line of output is JSON: {"state": "promoted"|"failed"|"waiting"|"nothing", ...}.
Exit 0 unless a run failed. Stdlib only.
"""
from __future__ import annotations

import argparse
import configparser
import fcntl
import hashlib
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
TAG = re.compile(r"^v(\d{4}\.\d{2}\.\d+)$")


def say(msg: str) -> None:
    print(f"windows-whpx-promote: {msg}", flush=True)


def answer(state: str, **detail) -> int:
    print(json.dumps({"state": state, **detail}))
    return 1 if state == "failed" else 0


def run(argv: list[str], timeout: int = 120, **kw) -> subprocess.CompletedProcess:
    return subprocess.run(argv, capture_output=True, text=True, timeout=timeout, check=False, **kw)


def gh_json(args: list[str]):
    r = run(["gh", *args], timeout=120)
    if r.returncode != 0:
        raise RuntimeError(f"gh {' '.join(args[:3])}: {(r.stderr or r.stdout).strip()[-300:]}")
    return json.loads(r.stdout or "null")


def sha256_of(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def host_available(h: dict) -> tuple[bool, str]:
    """Whether this fixture host can take a run now, and why not."""
    if h["host"] == "local":
        try:
            meminfo = Path("/proc/meminfo").read_text()
            avail = int(re.search(r"^MemAvailable:\s+(\d+)", meminfo, re.M).group(1)) / (1 << 20)
        except (OSError, AttributeError):
            return False, "cannot read /proc/meminfo"
        need = float(h.get("min_free_gib", "16"))
        if avail < need:
            return False, f"{avail:.0f} GiB free, wants {need:.0f}"
        # The base must not be in use by a running VM of its own (its disk would change under us).
        running = run(["docker", "ps", "-q"]).stdout.split()
        if running:
            mounts = run(["docker", "inspect", "--format",
                          "{{.Name}} {{range .Mounts}}{{.Source}} {{end}}", *running]).stdout
            base = os.path.realpath(h["base"])
            for line in mounts.splitlines():
                name, *sources = line.split()
                if any(os.path.realpath(src) == base or base.startswith(os.path.realpath(src) + "/")
                       for src in sources):
                    return False, f"container {name.lstrip('/')} has {h['base']} mounted"
        return True, f"{avail:.0f} GiB free"
    r = run(["ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=8", h["host"], "true"], timeout=30)
    return (r.returncode == 0, "reachable" if r.returncode == 0 else "unreachable")


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--config", required=True, type=Path)
    ap.add_argument("--dry-run", action="store_true", help="test and report, but neither upload nor promote")
    ap.add_argument("--retry", metavar="TAG", help="try this tag again although it failed before")
    args = ap.parse_args(argv)

    cfg = configparser.ConfigParser(inline_comment_prefixes=(";", "#"))
    if not cfg.read(os.path.expanduser(str(args.config))):
        print(f"windows-whpx-promote: cannot read {args.config}", file=sys.stderr)
        return 2
    p = cfg["promote"]
    repo = p.get("repo", "EtherAura/Remora")
    work = Path(os.path.expanduser(p.get("work", "~/.cache/remora-whpx-promote")))
    state_path = Path(os.path.expanduser(p.get("state", "~/.local/state/remora/whpx-promote.json")))
    hosts = [dict(cfg[s], name=s.split(None, 1)[1]) for s in cfg.sections() if s.startswith("host ")]
    if not hosts:
        print("windows-whpx-promote: no [host …] sections", file=sys.stderr)
        return 2
    work.mkdir(parents=True, exist_ok=True)
    state_path.parent.mkdir(parents=True, exist_ok=True)

    # One run at a time: a fixture VM takes most of an hour and a host's port.
    lock = open(state_path.with_suffix(".lock"), "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        return answer("waiting", reason="another run holds the lock")

    state = json.loads(state_path.read_text()) if state_path.exists() else {}
    if args.retry:
        state.pop(args.retry, None)

    releases = gh_json(["release", "list", "-R", repo, "--limit", "20",
                        "--json", "tagName,isPrerelease,isDraft,publishedAt"])
    pre = [r for r in releases if r["isPrerelease"] and not r["isDraft"] and TAG.match(r["tagName"])]
    if not pre:
        return answer("nothing", reason="no prerelease to promote")
    # The newest only: an older prerelease is superseded by it, not promoted after it.
    tag = max(pre, key=lambda r: r["publishedAt"])["tagName"]
    version = TAG.match(tag).group(1)
    installer = f"Remora-{version}-windows-x64-setup.exe"
    receipt_asset = f"{installer}.whpx-receipt.json"
    if state.get(tag, {}).get("result") == "failed":
        return answer("nothing", tag=tag, reason=f"failed before ({state[tag].get('why', '')}); --retry {tag} to try again")

    assets = {a["name"] for a in gh_json(["release", "view", tag, "-R", repo, "--json", "assets"])["assets"]}
    if installer not in assets or f"{installer}.sha256" not in assets:
        return answer("failed", tag=tag, reason=f"{tag} has no {installer} with its .sha256")

    d = work / tag
    d.mkdir(parents=True, exist_ok=True)
    have_receipt = receipt_asset in assets
    if have_receipt:
        # A pass whose promotion did not finish last time: check the uploaded receipt and finish.
        say(f"{tag} already carries {receipt_asset}; checking it")
    r = run(["gh", "release", "download", tag, "-R", repo, "--clobber", "-D", str(d),
             "-p", installer, "-p", f"{installer}.sha256"] + (["-p", receipt_asset] if have_receipt else []),
            timeout=1800)
    if r.returncode != 0:
        return answer("waiting", tag=tag, reason=f"download failed: {(r.stderr or r.stdout).strip()[-200:]}")
    want = (d / f"{installer}.sha256").read_text().split()[0].lower()
    got = sha256_of(d / installer)
    if got != want:
        return answer("failed", tag=tag, reason=f"{installer} is {got[:12]}, its .sha256 says {want[:12]}")

    if have_receipt:
        receipt = d / receipt_asset
        host_name = "(uploaded before)"
    else:
        host = None
        for h in hosts:
            ok, why = host_available(h)
            say(f"host {h['name']}: {why}")
            if ok:
                host = h
                break
        if not host:
            return answer("waiting", tag=tag, reason="no WHPX fixture host is available now")
        host_name = host["name"]
        out = d / f"whpx-{host_name}-{time.strftime('%Y%m%dT%H%M%S')}"
        fixture = os.environ.get("REMORA_WHPX_FIXTURE") or str(HERE / "windows-whpx-fixture.sh")
        argv_fx = [fixture, "--host", host["host"], "--base", host["base"],
                   "--installer", str(d / installer), "--out", str(out)]
        for key, flag in (("scratch", "--scratch"), ("qemu_image", "--qemu-image"), ("port", "--port"),
                          ("known_hosts", "--known-hosts"), ("key", "--key"), ("user", "--user")):
            if host.get(key):
                argv_fx += [flag, os.path.expanduser(host[key])]
        say(f"testing {installer} ({got[:12]}) under WHPX on {host_name}")
        fx = subprocess.run(argv_fx, timeout=3 * 3600, check=False)
        receipt = out / "receipt.json"
        if not receipt.exists():
            # The fixture never got as far as a receipt (the host went away, Windows did not boot):
            # that says nothing about the installer, so the next run tries again.
            return answer("waiting", tag=tag, reason=f"no receipt from {host_name} (fixture exit {fx.returncode})")

    gate = run([sys.executable, str(HERE / "check-windows-receipts.py"), "--installer", got,
                "--require", "whpx", str(receipt)])
    print(gate.stdout, end="")
    if gate.returncode != 0:
        why = next((ln.split(": ", 2)[-1] for ln in gate.stdout.splitlines() if "does not count" in ln),
                   "the WHPX gate stayed closed")
        state[tag] = {"result": "failed", "why": why[:300], "host": host_name, "at": time.time()}
        state_path.write_text(json.dumps(state, indent=1))
        tracker = p.get("tracker")
        if tracker and not args.dry_run:
            run(["bd", "create", "--type=bug", "--priority=1",
                 f"--title=Windows installer {version} failed the WHPX smoke on {host_name}",
                 f"--description=tools/windows-whpx-promote.py left {tag} a prerelease: {why[:600]} "
                 f"Receipt and logs: {receipt.parent}. Retry with --retry {tag}."], cwd=tracker)
        return answer("failed", tag=tag, host=host_name, reason=why)

    if args.dry_run:
        return answer("promoted", tag=tag, host=host_name, dryRun=True)
    if not have_receipt:
        named = d / receipt_asset
        named.write_bytes(receipt.read_bytes())
        up = run(["gh", "release", "upload", tag, "-R", repo, "--clobber", str(named)], timeout=600)
        if up.returncode != 0:
            return answer("waiting", tag=tag, reason=f"receipt upload failed: {(up.stderr or up.stdout).strip()[-200:]}")
    ed = run(["gh", "release", "edit", tag, "-R", repo, "--prerelease=false", "--latest"], timeout=120)
    if ed.returncode != 0:
        return answer("waiting", tag=tag, reason=f"promotion failed: {(ed.stderr or ed.stdout).strip()[-200:]}")
    state[tag] = {"result": "promoted", "host": host_name, "at": time.time()}
    state_path.write_text(json.dumps(state, indent=1))
    say(f"{tag} passed under WHPX on {host_name} and is now the latest release")
    return answer("promoted", tag=tag, host=host_name)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
