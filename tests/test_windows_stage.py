"""Exercise the package staging gate without a cross-build or Windows SDK."""

import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
SSL = "libssl-3-x64.dll"
CRYPTO = "libcrypto-3-x64.dll"


class WindowsStageTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix=".windows-stage-test-", dir=Path.cwd())
        self.addCleanup(temp.cleanup)
        self.work = Path(temp.name)
        self.home = self.work / "test home"
        self.sdk = self.home / ".cache/remora-windows-sdk"
        self.bin = self.sdk / "openssl/bin"
        self.receipt = self.bin.parent / "dll-receipt"
        self.out = self.work / "staged package"
        self.build = self.work / "cross build"
        self.guest = self.work / "guest\nimage"
        self.commands = self.work / "commands"
        self.env = dict(os.environ, HOME=str(self.home), REMORA_WINDOWS_SDK=str(self.sdk))
        self.env["PATH"] = str(self.commands) + os.pathsep + os.environ["PATH"]
        self.env["CDPATH"] = str(self.work)

        for name in ("remora.exe", "remora-gui.exe", "remora-host-agent.exe", "test_link.exe"):
            self.write(self.build / name)
        for name in ("vmlinuz", "system.qcow2", "cmdline", "manifest.txt"):
            self.write(self.guest / name)
        for name in ("fwd", "uinput-kbd"):
            self.command(self.guest / "helpers" / name, "exit 0")
        for name in ("adb.exe", "AdbWinApi.dll", "AdbWinUsbApi.dll"):
            self.write(self.sdk / "platform-tools" / name)
        for name in ("qt/bin/opengl32sw.dll", "openssl/LICENSE.txt", "vdd/signpath.cer",
                     "qemu/qemu-img.exe"):
            self.write(self.sdk / name)
        self.command(self.sdk / "llvm-mingw/bin/llvm-objdump",
                     f'case "$2" in *.exe) printf "  DLL Name: {CRYPTO}\\n";; esac')
        self.command(self.commands / "git", 'printf "vendor/native/fwd.c\\0"')
        self.command(self.commands / "openssl", 'printf "SHA1 Fingerprint=01:02\\n"')
        self.write(self.bin / SSL, "current SSL")
        self.write(self.bin / CRYPTO, "current crypto")
        self.receipt.write_bytes(self.make_receipt())

    def write(self, path, contents="fixture"):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(contents)

    def command(self, path, body):
        self.write(path, "#!/bin/bash\n" + body + "\n")
        path.chmod(0o755)

    def make_receipt(self):
        return subprocess.check_output(
            ["bash", TOOLS / "windows-sdk.sh", "--openssl-receipt", self.bin], timeout=10
        )

    def stage(self, tests=False):
        options = ["--tests"] if tests else []
        return subprocess.run(
            ["bash", TOOLS / "windows-stage.sh", *options, self.build, self.out.name, self.guest],
            cwd=self.work, env=self.env, capture_output=True, text=True, timeout=10,
        )

    def rejected(self, diagnostic):
        result = self.stage()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn(diagnostic, result.stderr)
        self.assertNotIn(" files, ", result.stdout)

    def test_accepts_matching_pair_via_home_default(self):
        self.env["REMORA_WINDOWS_SDK"] = ""
        result = self.stage()
        self.assertEqual(result.returncode, 0, result.stderr)
        for name in (SSL, CRYPTO):
            self.assertEqual((self.out / name).read_bytes(), (self.bin / name).read_bytes())

    def test_rejects_missing_dlls(self):
        for name in (SSL, CRYPTO):
            with self.subTest(name=name):
                path = self.bin / name
                contents = path.read_bytes()
                path.unlink()
                self.rejected(name)
                path.write_bytes(contents)

    def test_rejects_unreadable_staged_dll(self):
        self.command(self.sdk / "llvm-mingw/bin/llvm-objdump", f"""
case "$2" in
    *.exe) printf '  DLL Name: {CRYPTO}\\n' ;;
    */{CRYPTO}) chmod 000 "$2" ;;
esac
""")
        if os.geteuid() == 0:
            # Root can read mode 000, so simulate a read failure at the checksum command.
            self.command(self.commands / "sha256sum", f'echo "{CRYPTO}: read error" >&2; exit 1')
        self.rejected(CRYPTO)

    def test_rejects_stale_pair_with_and_without_its_old_receipt(self):
        self.write(self.bin / SSL, "old SSL")
        self.write(self.bin / CRYPTO, "old crypto")
        self.rejected("pinned SDK receipt")
        old = re.sub(rb"openssl-\d+\.\d+\.\d+", b"openssl-3.0.0", self.make_receipt())
        self.receipt.write_bytes(old)
        self.rejected("pinned SDK receipt")

    def test_rejects_mixed_pair_in_either_order(self):
        for name in (SSL, CRYPTO):
            with self.subTest(name=name):
                path = self.bin / name
                contents = path.read_bytes()
                self.write(path, "old DLL")
                self.rejected("pinned SDK receipt")
                path.write_bytes(contents)

    def test_cache_hit_requires_current_receipt_and_dlls(self):
        # Hold the archive-list stamp constant to exercise the receipt check on a cache hit.
        self.command(self.commands / "sha256sum", """
if (($# == 0)); then
    cat >/dev/null
    printf '%064d  -\n' 0
else
    command -p sha256sum "$@"
fi
""")
        self.write(self.sdk / ".stamp", "0" * 16 + "\n")
        for name in ("7z", "bsdtar", "tar", "perl", "make"):
            self.command(self.commands / name, "exit 99")
        self.command(self.commands / "curl", 'echo "fixture stops before downloading" >&2; exit 99')

        def run_sdk():
            return subprocess.run(["bash", TOOLS / "windows-sdk.sh"], cwd=self.work,
                                  env=self.env, capture_output=True, text=True, timeout=10)

        good = self.receipt.read_bytes()
        result = run_sdk()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("up to date", result.stdout)

        for state in ("missing receipt", "mixed DLLs", "old receipt and DLLs"):
            with self.subTest(state=state):
                if state == "missing receipt":
                    self.receipt.unlink()
                elif state == "mixed DLLs":
                    self.receipt.write_bytes(good)
                    self.write(self.bin / SSL, "old SSL")
                else:
                    self.write(self.bin / CRYPTO, "old crypto")
                    old = re.sub(rb"openssl-\d+\.\d+\.\d+", b"openssl-3.0.0", self.make_receipt())
                    self.receipt.write_bytes(old)
                result = run_sdk()
                self.assertEqual(result.returncode, 99, result.stderr)
                self.assertIn("fixture stops before downloading", result.stderr)
                self.assertNotIn("up to date", result.stdout)
                self.assertNotIn("ready at", result.stdout)

    def test_rejects_empty_dll(self):
        self.write(self.bin / CRYPTO, "")
        self.rejected("pinned SDK receipt")

    def test_rejects_when_import_scan_never_finds_crypto(self):
        self.command(self.sdk / "llvm-mingw/bin/llvm-objdump", "exit 0")
        self.rejected(CRYPTO)

    def test_checks_staged_crypto_when_dependency_search_finds_another_copy(self):
        self.write(self.sdk / "qt/bin" / CRYPTO, "old crypto")
        self.rejected("pinned SDK receipt")
        self.assertEqual((self.out / CRYPTO).read_text(), "old crypto")

    def test_rejects_malformed_or_inexact_receipt(self):
        good = self.receipt.read_bytes()
        for contents in (b"", good.splitlines()[0] + b"\n", good + b"\n",
                         re.sub(rb"(openssl-\d+\.\d+\.\d+)", rb"\g<1>0", good)):
            with self.subTest(contents=contents):
                self.receipt.write_bytes(contents)
                self.rejected("pinned SDK receipt")

    def test_rejects_missing_directory_or_symlink_receipt(self):
        self.receipt.unlink()
        self.rejected("pinned SDK receipt")
        self.receipt.mkdir()
        self.rejected("pinned SDK receipt")
        self.receipt.rmdir()
        target = self.work / "valid receipt"
        target.write_bytes(self.make_receipt())
        self.receipt.symlink_to(target)
        self.rejected("pinned SDK receipt")

    def test_rejects_empty_partial_or_failed_checksum_output(self):
        lines = self.receipt.read_bytes().splitlines(keepends=True)
        for body, receipt_lines in (("exit 0", 1), (f'command -p sha256sum {SSL}', 2),
                                    ('command -p sha256sum "$@"\nexit 1', 3)):
            with self.subTest(body=body):
                self.command(self.commands / "sha256sum", body)
                self.receipt.write_bytes(b"".join(lines[:receipt_lines]))
                self.rejected("pinned SDK receipt")

    def test_rejects_failed_import_scan_with_plausible_output(self):
        self.command(self.sdk / "llvm-mingw/bin/llvm-objdump",
                     f"printf '  DLL Name: {CRYPTO}\\n'\nexit 1")
        self.rejected("could not read imports")

    def test_test_bundle_uses_same_gate(self):
        self.assertEqual(self.stage(tests=True).returncode, 0)
        self.write(self.bin / SSL, "old SSL")
        result = self.stage(tests=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("pinned SDK receipt", result.stderr)


if __name__ == "__main__":
    unittest.main()
