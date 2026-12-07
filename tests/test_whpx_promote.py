"""Offline tests for tools/windows-whpx-promote.py (bd remora-26w7.4): when a prerelease becomes the
latest release. No GitHub, no Windows: `gh`, `ssh` and the fixture are stubs that record what they
were asked and answer from a scenario file.

What these pin: only a passing WHPX receipt for the exact installer promotes, and it is uploaded
before the release is edited; a failure is recorded and not retried until --retry names the tag;
a fixture that produced no receipt, or no host being available, is waiting rather than failure; a
download that does not match its checksum is refused; an already uploaded receipt is checked and
finished without another run.
"""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import textwrap
import unittest

ROOT = Path(__file__).resolve().parents[1]
PROMOTE = ROOT / 'tools/windows-whpx-promote.py'
INSTALLER = 'Remora-2030.01.1-windows-x64-setup.exe'
BYTES = b'an installer'
SHA = hashlib.sha256(BYTES).hexdigest()

GH = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path
s = json.loads(Path(os.environ['SCENARIO']).read_text())
with open(os.environ['CALLS'], 'a') as f:
    f.write(json.dumps(sys.argv[1:]) + '\n')
a = sys.argv[1:]
if a[:2] == ['release', 'list']:
    print(json.dumps(s['releases']))
elif a[:2] == ['release', 'view']:
    print(json.dumps({'assets': [{'name': n} for n in s['assets']]}))
elif a[:2] == ['release', 'download']:
    d = Path(a[a.index('-D') + 1])
    for i, x in enumerate(a):
        if x == '-p':
            name = a[i + 1]
            if name.endswith('.sha256'):
                (d / name).write_text(s['sha256'] + '  ' + name[:-7] + '\n')
            elif name.endswith('.json'):
                (d / name).write_text(json.dumps(s['uploadedReceipt']))
            else:
                (d / name).write_bytes(s['installerBytes'].encode())
elif a[:2] in (['release', 'upload'], ['release', 'edit']):
    pass
else:
    sys.exit('unexpected gh ' + ' '.join(a))
'''

SSH = '''#!/bin/sh
exit "${SSH_RC:-0}"
'''

FIXTURE = r'''#!/usr/bin/env python3
import json, os, sys
from pathlib import Path
a = sys.argv[1:]
out = Path(a[a.index('--out') + 1])
out.mkdir(parents=True, exist_ok=True)
with open(os.environ['CALLS'], 'a') as f:
    f.write(json.dumps(['FIXTURE'] + a) + '\n')
r = os.environ.get('FIXTURE_RECEIPT')
if r:
    (out / 'receipt.json').write_text(r)
sys.exit(int(os.environ.get('FIXTURE_RC', '0')))
'''


def receipt(sha=SHA, failed_stage=None):
    sys.path.insert(0, str(ROOT / 'tools'))
    import importlib.util
    spec = importlib.util.spec_from_file_location('gate', ROOT / 'tools/check-windows-receipts.py')
    gate = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(gate)
    stages = [{'name': n, 'required': True, 'status': 'passed', 'detail': ''}
              for n in gate.REQUIRED_STAGES + gate.REQUIRED_BY_ACCEL['whpx']]
    for s in stages:
        if s['name'] == failed_stage:
            s['status'] = 'failed'
            s['detail'] = 'the Linux guest still panicked during CPU initialization'
    return {'schema': 1, 'accel': 'whpx', 'result': 'passed', 'installer': {'sha256': sha},
            'host': {'windows': 'Windows 11', 'build': 26300}, 'stages': stages, 'negativeControls': []}


class Promote(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        t = Path(self.tmp.name)
        self.bin = t / 'bin'
        self.bin.mkdir()
        for name, body in (('gh', GH), ('ssh', SSH), ('fixture', FIXTURE)):
            p = self.bin / name
            p.write_text(body)
            p.chmod(0o755)
        self.scenario = t / 'scenario.json'
        self.calls = t / 'calls.jsonl'
        self.calls.touch()
        self.state = t / 'state.json'
        self.config = t / 'promote.conf'
        self.config.write_text(textwrap.dedent(f'''\
            [promote]
            repo = Example/Remora
            work = {t / 'work'}
            state = {self.state}

            [host stub]
            host = stubhost
            base = /fixture/base
            '''))
        self.set_scenario()

    def tearDown(self):
        self.tmp.cleanup()

    def set_scenario(self, prerelease=True, assets=(INSTALLER, INSTALLER + '.sha256'), sha256=SHA,
                     installer_bytes=BYTES, uploaded=None):
        self.scenario.write_text(json.dumps({
            'releases': [{'tagName': 'v2030.01.1', 'isPrerelease': prerelease, 'isDraft': False,
                          'publishedAt': '2030-01-02T00:00:00Z'},
                         {'tagName': 'v2030.01.0', 'isPrerelease': False, 'isDraft': False,
                          'publishedAt': '2030-01-01T00:00:00Z'}],
            'assets': list(assets), 'sha256': sha256, 'installerBytes': installer_bytes.decode(),
            'uploadedReceipt': uploaded,
        }))

    def promote(self, *extra, fixture_receipt=None, fixture_rc=0, ssh_rc=0):
        env = dict(os.environ, PATH=f'{self.bin}:{os.environ["PATH"]}', SCENARIO=str(self.scenario),
                   CALLS=str(self.calls), REMORA_WHPX_FIXTURE=str(self.bin / 'fixture'),
                   FIXTURE_RC=str(fixture_rc), SSH_RC=str(ssh_rc),
                   FIXTURE_RECEIPT=json.dumps(fixture_receipt) if fixture_receipt else '')
        r = subprocess.run([sys.executable, str(PROMOTE), '--config', str(self.config), *extra],
                           capture_output=True, text=True, env=env, timeout=120)
        verdict = json.loads(r.stdout.strip().splitlines()[-1])
        return r.returncode, verdict, r.stdout + r.stderr

    def gh_calls(self, *prefix):
        calls = [json.loads(line) for line in self.calls.read_text().splitlines()]
        return [c for c in calls if c[:len(prefix)] == list(prefix)]

    def test_nothing_to_do_without_a_prerelease(self):
        self.set_scenario(prerelease=False)
        code, v, out = self.promote()
        self.assertEqual((code, v['state']), (0, 'nothing'), out)

    def test_a_passing_receipt_uploads_then_promotes(self):
        code, v, out = self.promote(fixture_receipt=receipt())
        self.assertEqual((code, v['state'], v['tag']), (0, 'promoted', 'v2030.01.1'), out)
        upload = self.gh_calls('release', 'upload')
        edit = self.gh_calls('release', 'edit')
        self.assertEqual(len(upload), 1)
        self.assertTrue(upload[0][-1].endswith(INSTALLER + '.whpx-receipt.json'))
        self.assertEqual(edit, [['release', 'edit', 'v2030.01.1', '-R', 'Example/Remora',
                                 '--prerelease=false', '--latest']])
        calls = [json.loads(line) for line in self.calls.read_text().splitlines()]
        self.assertLess(calls.index(upload[0]), calls.index(edit[0]), 'the receipt goes up first')
        fixture = [c for c in calls if c[0] == 'FIXTURE'][0]
        self.assertEqual(fixture[fixture.index('--host') + 1], 'stubhost')

    def test_a_dry_run_neither_uploads_nor_promotes(self):
        code, v, out = self.promote('--dry-run', fixture_receipt=receipt())
        self.assertEqual((code, v['state'], v.get('dryRun')), (0, 'promoted', True), out)
        self.assertEqual(self.gh_calls('release', 'upload') + self.gh_calls('release', 'edit'), [])

    def test_a_failed_receipt_is_recorded_and_not_retried(self):
        code, v, out = self.promote(fixture_receipt=receipt(failed_stage='guest-start'))
        self.assertEqual((code, v['state']), (1, 'failed'), out)
        self.assertIn('stage guest-start failed', v['reason'])
        self.assertEqual(self.gh_calls('release', 'edit'), [])
        self.assertEqual(json.loads(self.state.read_text())['v2030.01.1']['result'], 'failed')
        code, v, out = self.promote(fixture_receipt=receipt())
        self.assertEqual(v['state'], 'nothing', out)
        self.assertIn('--retry v2030.01.1', v['reason'])
        code, v, out = self.promote('--retry', 'v2030.01.1', fixture_receipt=receipt())
        self.assertEqual(v['state'], 'promoted', out)

    def test_a_receipt_for_another_installer_does_not_promote(self):
        code, v, out = self.promote(fixture_receipt=receipt(sha='0' * 64))
        self.assertEqual(v['state'], 'failed', out)
        self.assertEqual(self.gh_calls('release', 'edit'), [])

    def test_no_receipt_is_waiting_not_failure(self):
        code, v, out = self.promote(fixture_rc=1)
        self.assertEqual((code, v['state']), (0, 'waiting'), out)
        self.assertFalse(self.state.exists())

    def test_no_host_available_is_waiting(self):
        code, v, out = self.promote(ssh_rc=255, fixture_receipt=receipt())
        self.assertEqual((code, v['state']), (0, 'waiting'), out)
        self.assertEqual([c for c in map(json.loads, self.calls.read_text().splitlines()) if c[0] == 'FIXTURE'], [])

    def test_a_download_that_does_not_match_its_checksum_is_refused(self):
        self.set_scenario(sha256='f' * 64)
        code, v, out = self.promote(fixture_receipt=receipt())
        self.assertEqual(v['state'], 'failed', out)
        self.assertIn('.sha256 says', v['reason'])

    def test_an_uploaded_receipt_is_finished_without_another_run(self):
        self.set_scenario(assets=(INSTALLER, INSTALLER + '.sha256', INSTALLER + '.whpx-receipt.json'),
                          uploaded=receipt())
        code, v, out = self.promote()
        self.assertEqual(v['state'], 'promoted', out)
        calls = [json.loads(line) for line in self.calls.read_text().splitlines()]
        self.assertEqual([c for c in calls if c[0] == 'FIXTURE'], [])
        self.assertEqual(self.gh_calls('release', 'upload'), [])
        self.assertEqual(len(self.gh_calls('release', 'edit')), 1)


if __name__ == '__main__':
    unittest.main()
