"""Offline tests for the Windows publication gate (bd remora-26w7.4): which smoke receipts let an
installer be published. No Windows, no network.

What these pin: only a receipt for the exact installer digest counts; a receipt's own "result" is
never trusted over its stages; a failed DLL load, a stage skipped after a failure, a missing stage
or an uncaught negative control each close the gate and are named; and a required accelerator with
no passing receipt (an unrun WHPX run) closes it too.
"""
import copy
import hashlib
import importlib.util
import io
import json
from contextlib import redirect_stdout
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('check_windows_receipts', ROOT / 'tools/check-windows-receipts.py')
gate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gate)

SHA = hashlib.sha256(b'an installer').hexdigest()
OTHER = hashlib.sha256(b'another installer').hexdigest()


def receipt(accel='tcg', sha=SHA):
    """A passing receipt in the shape tools/windows-installer-smoke.ps1 writes."""
    return {
        'schema': 1, 'accel': accel, 'result': 'passed',
        'installer': {'name': 'Remora-setup.exe', 'sha256': sha},
        'host': {'windows': 'Microsoft Windows 11', 'build': 26100},
        'stages': [{'name': n, 'required': True, 'status': 'passed', 'seconds': 1.0, 'detail': ''}
                   for n in gate.REQUIRED_STAGES + gate.REQUIRED_BY_ACCEL.get(accel, ())],
        'negativeControls': [{'runtime': 'OpenSSL 3 (libssl)', 'dll': 'libssl-3-x64.dll',
                              'status': 'failed as required', 'detail': ''}],
    }


def stage(r, name):
    return next(s for s in r['stages'] if s['name'] == name)


class Gate(unittest.TestCase):
    def run_gate(self, receipts, require='tcg', installer=SHA):
        with tempfile.TemporaryDirectory() as d:
            paths = []
            for i, r in enumerate(receipts):
                p = Path(d) / f'receipt-{i}.json'
                p.write_text(json.dumps(r), encoding='utf-8')
                paths.append(str(p))
            out = io.StringIO()
            with redirect_stdout(out):
                code = gate.main(['--installer', installer, '--require', require, *paths])
            return code, out.getvalue()

    def test_a_passing_receipt_for_this_installer_opens_the_gate(self):
        code, out = self.run_gate([receipt()])
        self.assertEqual(code, 0, out)
        self.assertIn('GATE OPEN', out)

    def test_the_installer_may_be_given_as_a_file(self):
        with tempfile.TemporaryDirectory() as d:
            f = Path(d) / 'Remora-setup.exe'
            f.write_bytes(b'an installer')
            code, out = self.run_gate([receipt()], installer=str(f))
        self.assertEqual(code, 0, out)

    def test_a_receipt_for_another_build_does_not_count(self):
        code, out = self.run_gate([receipt(sha=OTHER)])
        self.assertEqual(code, 1)
        self.assertIn(f'it tested installer {OTHER[:12]}', out)
        self.assertIn('GATE CLOSED', out)

    def test_a_failed_dll_load_closes_the_gate_and_says_where(self):
        r = receipt()
        stage(r, 'loads')['status'] = 'failed'
        stage(r, 'loads')['detail'] = 'qemu-system-version: a DLL was not found (STATUS_DLL_NOT_FOUND, 0xC0000135)'
        for later in gate.REQUIRED_STAGES[gate.REQUIRED_STAGES.index('loads') + 1:]:
            stage(r, later)['status'] = 'skipped'
        code, out = self.run_gate([r])
        self.assertEqual(code, 1)
        self.assertIn('stage loads failed: qemu-system-version: a DLL was not found', out)

    def test_the_receipts_own_result_is_not_trusted(self):
        r = receipt()
        stage(r, 'guest-start')['status'] = 'failed'
        stage(r, 'guest-start')['detail'] = 'remora guest start failed: no exit within 1080 s.'
        r['result'] = 'passed'
        code, out = self.run_gate([r])
        self.assertEqual(code, 1)
        self.assertIn('stage guest-start failed', out)

    def test_a_skipped_stage_never_counts_as_passed(self):
        r = receipt()
        stage(r, 'restart-keeps-data')['status'] = 'skipped'
        code, out = self.run_gate([r])
        self.assertEqual(code, 1)
        self.assertIn('stage restart-keeps-data skipped', out)

    def test_a_receipt_missing_a_stage_does_not_count(self):
        r = receipt()
        r['stages'] = [s for s in r['stages'] if s['name'] != 'docker']
        code, out = self.run_gate([r])
        self.assertEqual(code, 1)
        self.assertIn('stage docker is missing', out)

    def test_an_uncaught_negative_control_closes_the_gate(self):
        r = receipt()
        r['negativeControls'].append({'runtime': 'SDL2', 'dll': 'SDL2.dll', 'status': 'NOT CAUGHT',
                                      'detail': 'every load check passed without SDL2.dll'})
        code, out = self.run_gate([r])
        self.assertEqual(code, 1)
        self.assertIn('negative control SDL2', out)

    def test_an_unrun_whpx_run_closes_a_gate_that_requires_it(self):
        code, out = self.run_gate([receipt('tcg')], require='tcg,whpx')
        self.assertEqual(code, 1)
        self.assertIn('no passing receipt for this installer under whpx', out)

    def test_a_failed_whpx_run_closes_a_gate_that_requires_it(self):
        w = receipt('whpx')
        stage(w, 'guest-start')['status'] = 'failed'
        stage(w, 'guest-start')['detail'] = 'the Linux guest still panicked during CPU initialization'
        code, out = self.run_gate([receipt('tcg'), w], require='tcg,whpx')
        self.assertEqual(code, 1)
        self.assertIn('[whpx]: does not count: stage guest-start failed', out)

    def test_a_whpx_receipt_without_android_does_not_count(self):
        w = receipt('whpx')
        w['stages'] = [s for s in w['stages'] if not s['name'].startswith('android-')]
        code, out = self.run_gate([receipt('tcg'), w], require='tcg,whpx')
        self.assertEqual(code, 1)
        self.assertIn('stage android-connect is missing', out)

    def test_an_optional_mirror_stage_that_failed_does_not_close_the_gate(self):
        w = receipt('whpx')
        w['stages'].append({'name': 'mirror', 'required': False, 'status': 'failed',
                            'seconds': 3.0, 'detail': 'remora up exited 1: no desktop session'})
        code, out = self.run_gate([receipt('tcg'), w], require='tcg,whpx')
        self.assertEqual(code, 0, out)

    def test_both_accelerators_passing_open_a_gate_that_requires_both(self):
        code, out = self.run_gate([receipt('tcg'), receipt('whpx')], require='tcg,whpx')
        self.assertEqual(code, 0, out)

    def test_one_good_receipt_is_enough_beside_failed_reruns(self):
        bad = copy.deepcopy(receipt())
        stage(bad, 'docker')['status'] = 'failed'
        code, out = self.run_gate([bad, receipt()])
        self.assertEqual(code, 0, out)

    def test_usage_errors(self):
        with redirect_stdout(io.StringIO()):
            self.assertEqual(gate.main(['--installer', 'not-a-sha-or-file', 'x.json']), 2)
            self.assertEqual(gate.main(['--installer', SHA, '--require', 'kvm']), 2)


if __name__ == '__main__':
    unittest.main()
