"""Offline security/transaction tests. No Google binaries or Docker daemon required."""
import contextlib
import copy
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import struct
import subprocess
import tarfile
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zipfile

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('play', ROOT / 'vendor/play/install.py')
play = importlib.util.module_from_spec(spec)
spec.loader.exec_module(play)
MANIFEST = json.loads((ROOT / 'vendor/play/package.json').read_text())


def axml(package, utf8=True, typed=False):
    strings = ['manifest', 'package', package]
    pool, offsets = b'', []
    for s in strings:
        offsets.append(len(pool))
        b = s.encode('utf-8' if utf8 else 'utf-16le')
        pool += (bytes([len(s), len(b)]) + b + b'\0') if utf8 else struct.pack('<H', len(s)) + b + b'\0\0'
    start = 28 + 4 * len(strings)
    sp = struct.pack('<HHIIIIII', 1, 28, start + len(pool), len(strings), 0, 0x100 if utf8 else 0, start, 0)
    sp += struct.pack('<III', *offsets) + pool
    node = struct.pack('<HHIII', 0x102, 16, 56, 0, 0xffffffff)
    node += struct.pack('<IIHHHHHH', 0xffffffff, 0, 20, 20, 1, 0, 0, 0)
    node += struct.pack('<IIIHBBI', 0xffffffff, 1, 0xffffffff if typed else 2, 8, 0, 3, 2)
    return struct.pack('<HHI', 3, 8, 8 + len(sp) + len(node)) + sp + node


def fixture(directory, extra=None, omit=False):
    payload = b'<permissions/>'
    name = 'system/product/etc/permissions/test.xml'
    m = {'files': {name: {'bytes': len(payload), 'sha256': hashlib.sha256(payload).hexdigest()}},
         'apks': [], 'tar_entry': 'files/files.tar.xz', 'tar_prefix': 'x86_64/37/'}
    b = io.BytesIO()
    with tarfile.open(fileobj=b, mode='w:xz') as tar:
        if not omit:
            i = tarfile.TarInfo(m['tar_prefix'] + name)
            i.size = len(payload)
            tar.addfile(i, io.BytesIO(payload))
        if extra:
            tar.addfile(extra, io.BytesIO(b''))
    archive = directory / 'package.zip'
    with zipfile.ZipFile(archive, 'w') as z:
        z.writestr(m['tar_entry'], b.getvalue())
        z.writestr('install.sh', 'exit 99')  # deliberately never extracted/executed
    m['archive_bytes'], m['archive_sha256'] = play.digest_file(archive)
    return archive, m


class InstallerTests(unittest.TestCase):
    def test_no_side_effect_before_acceptance(self):
        with patch.object(play, 'docker') as docker, patch.object(Path, 'mkdir') as mkdir:
            with self.assertRaises(play.InstallError):
                play.main(['--base', 'base:clean'])
            docker.assert_not_called()
            mkdir.assert_not_called()

    def test_manifest_utf8_utf16_and_typed_strings(self):
        for utf8 in [True, False]:
            for typed in [True, False]:
                self.assertEqual(play.axml_package(axml('com.google.android.gms', utf8, typed)), 'com.google.android.gms')
        for data in [b'', b'<manifest/>', axml('invalid'), axml('com.example')[:-1]]:
            with self.assertRaises(play.InstallError):
                play.axml_package(data)

    def test_extract_allowlist_and_permissions_under_private_umask(self):
        import os
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            archive, m = fixture(root)
            old = os.umask(0o077)
            try:
                play.extract_payload(archive, m, root / 'out')
            finally:
                os.umask(old)
            self.assertFalse((root / 'out/install.sh').exists())
            self.assertEqual((root / 'out/system/product').stat().st_mode & 0o777, 0o755)
            self.assertEqual((root / 'out' / next(iter(m['files']))).stat().st_mode & 0o777, 0o644)

    def test_reject_archive_corruption_missing_and_wrong_file(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            a, m = fixture(root)
            play.verify_archive(a, m)
            bad = copy.deepcopy(m)
            bad['files'][next(iter(bad['files']))]['sha256'] = '0' * 64
            with self.assertRaises(play.InstallError):
                play.extract_payload(a, bad, root / 'bad')
            a.write_bytes(a.read_bytes() + b'corrupt')
            with self.assertRaises(play.InstallError):
                play.verify_archive(a, m)
            a, m = fixture(root, omit=True)
            with self.assertRaises(play.InstallError):
                play.extract_payload(a, m, root / 'missing')

    def test_reject_traversal_links_devices_duplicates(self):
        for name, kind in [('../escape', tarfile.REGTYPE), ('/escape', tarfile.REGTYPE),
                           ('symlink', tarfile.SYMTYPE), ('hardlink', tarfile.LNKTYPE),
                           ('device', tarfile.CHRTYPE),
                           ('x86_64/37/system/product/etc/permissions/test.xml', tarfile.REGTYPE)]:
            with self.subTest(name=name), tempfile.TemporaryDirectory() as d:
                root = Path(d)
                entry = tarfile.TarInfo(name)
                entry.type = kind
                entry.linkname = '/outside'
                a, m = fixture(root, entry)
                with self.assertRaises(play.InstallError):
                    play.extract_payload(a, m, root / 'out')

    def test_malicious_members_write_nothing_outside_destination(self):
        # Through the real extract_payload: every attack carries bytes and aims at a sentinel
        # beside the destination, placed both before and after the allowlisted member.
        name = 'system/product/etc/permissions/test.xml'
        allowed = 'x86_64/37/' + name
        payload = b'<permissions/>'

        def snapshot(top):
            return {str(p.relative_to(top)): (p.is_symlink(), p.read_bytes() if p.is_file() else None)
                    for p in sorted(top.rglob('*')) if 'out' not in p.relative_to(top).parts}

        def attacks(sentinel):
            def member(n, kind=tarfile.REGTYPE, link=''):
                i = tarfile.TarInfo(n)
                i.type, i.linkname = kind, link
                return i
            return {
                'symlink to outside file': member('evil', tarfile.SYMTYPE, str(sentinel)),
                'symlink named as payload': member(allowed, tarfile.SYMTYPE, str(sentinel)),
                'symlink parent dir': member('x86_64/37/system', tarfile.SYMTYPE, str(sentinel.parent)),
                'hardlink to outside file': member('evil', tarfile.LNKTYPE, str(sentinel)),
                'hardlink named as payload': member(allowed, tarfile.LNKTYPE, '../outside.txt'),
                'parent traversal': member('../outside.txt'),
                'prefixed traversal': member('x86_64/37/../../../outside.txt'),
                'absolute name': member(str(sentinel)),
            }

        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            archive, m = fixture(root)
            play.extract_payload(archive, m, root / 'out')  # positive control
            self.assertEqual((root / 'out' / name).read_bytes(), payload)
            self.assertFalse((root / 'out' / name).is_symlink())

        for label, evil in attacks(Path('/nonexistent')).items():
            for first in [True, False]:
                with self.subTest(attack=label, before_payload=first), tempfile.TemporaryDirectory() as d:
                    top = Path(d)
                    work = top / 'work'
                    work.mkdir()
                    sentinel = top / 'outside.txt'
                    sentinel.write_bytes(b'original')
                    evil = attacks(sentinel)[label]
                    evil.size = len(b'attacker') if evil.isfile() else 0
                    b = io.BytesIO()
                    with tarfile.open(fileobj=b, mode='w:xz') as tar:
                        good = tarfile.TarInfo(allowed)
                        good.size = len(payload)
                        members = [(good, payload), (evil, b'attacker')]
                        for info, data in (members[::-1] if first else members):
                            tar.addfile(info, io.BytesIO(data) if info.isfile() else None)
                    archive = work / 'package.zip'
                    with zipfile.ZipFile(archive, 'w') as z:
                        z.writestr('files/files.tar.xz', b.getvalue())
                    m = {'files': {name: {'bytes': len(payload), 'sha256': hashlib.sha256(payload).hexdigest()}},
                         'apks': [], 'tar_entry': 'files/files.tar.xz', 'tar_prefix': 'x86_64/37/'}
                    before = snapshot(top)
                    with self.assertRaises(play.InstallError):
                        play.extract_payload(archive, m, work / 'out')
                    self.assertEqual(snapshot(top), before)
                    self.assertEqual(sentinel.read_bytes(), b'original')
                    out = work / 'out'
                    self.assertFalse(any(p.is_symlink() for p in out.rglob('*')) if out.exists() else False)

    def test_reject_https_downgrade(self):
        with self.assertRaises(play.InstallError):
            play.HttpsOnly().redirect_request(None, None, 302, '', {}, 'http://example.com/pkg')

    def test_download_is_pinned_atomic_bounded_and_cache_is_rechecked(self):
        payload = b'pinned archive'
        m = {'archive_bytes': len(payload), 'archive_sha256': hashlib.sha256(payload).hexdigest(),
             'source_url': 'https://provider.example/package.zip'}
        with tempfile.TemporaryDirectory() as d:
            cache = Path(d)
            with patch.object(play.urllib.request, 'build_opener') as opener:
                opener.return_value.open.return_value = io.BytesIO(payload)
                downloaded = play.download(m, cache)
                self.assertEqual(downloaded.read_bytes(), payload)
                play.download(m, cache)
                self.assertEqual(opener.return_value.open.call_count, 1)
                downloaded.write_bytes(b'corrupted cache')
                with self.assertRaises(play.InstallError):
                    play.download(m, cache)
                downloaded.unlink()
                opener.return_value.open.return_value = io.BytesIO(payload + b'too many bytes')
                with self.assertRaises(play.InstallError):
                    play.download(m, cache)
                self.assertEqual(list(cache.iterdir()), [])

    def test_reject_public_names_and_option_injection(self):
        for tag in ['docker.io/user/play:latest', 'remora-local:bad\nRUN x', '-f', 'remora-local:']:
            with self.assertRaises(play.InstallError):
                play.local_tag(tag)
        with patch.object(play, 'docker') as docker:
            with self.assertRaises(play.InstallError):
                play.inspect_image('--help')
            docker.assert_not_called()

    # The signature audit is development-repository evidence: it also records comparisons against
    # private payload caches, so the public tree leaves it out and this skips there.
    AUDIT = ROOT / 'docs' / 'investigations' / 'google-play-source-terms' / 'audit.json'

    @unittest.skipUnless(AUDIT.exists(), 'signature audit evidence is kept in the development repository')
    def test_pinned_apks_match_verified_signature_audit(self):
        audit = json.loads(self.AUDIT.read_text())
        audited = {a['sha256']: a for a in audit['candidate_gapps']['base_apks']}
        for apk in MANIFEST['apks']:
            evidence = audited[apk['sha256']]
            self.assertTrue(evidence['apk_signature_verified'])
            self.assertEqual(apk['certificate_lineage_sha256'], evidence['certificate_lineage_sha256'])

    def test_base_preflight_refuses_microg_wrong_sdk_links_and_onbuild(self):
        from types import SimpleNamespace
        base = {'Id': 'sha256:base', 'Architecture': 'amd64', 'Os': 'linux', 'Config': {}}
        for scenario in ['microg', 'sdk', 'abi', 'link', 'onbuild', 'clean']:
            with self.subTest(scenario=scenario):
                image = copy.deepcopy(base)
                if scenario == 'onbuild':
                    image['Config']['OnBuild'] = ['RUN touch /bad']
                b = io.BytesIO()
                with tarfile.open(fileobj=b, mode='w') as tar:
                    sdk = 36 if scenario == 'sdk' else 37
                    abi = 'arm64-v8a' if scenario == 'abi' else 'x86_64'
                    props = f'ro.build.version.sdk={sdk}\nro.product.cpu.abilist={abi}\n'.encode()
                    entry = tarfile.TarInfo('system/build.prop')
                    entry.size = len(props)
                    tar.addfile(entry, io.BytesIO(props))
                    if scenario == 'link':
                        entry = tarfile.TarInfo('system/product')
                        entry.type = tarfile.SYMTYPE
                        entry.linkname = '/escape'
                        tar.addfile(entry)
                    if scenario == 'microg':
                        apk = io.BytesIO()
                        with zipfile.ZipFile(apk, 'w') as z:
                            z.writestr('AndroidManifest.xml', axml('com.google.android.gms'))
                        # Hidden behind an unrelated filename in baked user data.
                        entry = tarfile.TarInfo('data/app/unrelated/base.apk')
                        entry.size = len(apk.getvalue())
                        tar.addfile(entry, io.BytesIO(apk.getvalue()))
                process = SimpleNamespace(stdout=io.BytesIO(b.getvalue()), wait=lambda: 0, poll=lambda: 0)
                with patch.object(play, 'docker', return_value=SimpleNamespace(stdout='cid')), patch.object(play.subprocess, 'Popen', return_value=process):
                    if scenario == 'clean':
                        self.assertEqual(play.base_preflight(image, MANIFEST)['sdk'], 37)
                    else:
                        with self.assertRaises(play.InstallError):
                            play.base_preflight(image, MANIFEST)

    def test_companion_permission_is_denied_without_weakening_enforcement(self):
        import xml.etree.ElementTree as ET
        xml = ET.fromstring(next(iter(play.LOCAL_FILES.values())))
        self.assertEqual(xml.find('privapp-permissions').get('package'), 'com.google.android.gms')
        self.assertEqual(xml.find('.//deny-permission').get('name'), 'android.permission.ACCESS_COMPANION_INFO')
        self.assertIsNone(xml.find('.//permission'))

    def test_rollback_refuses_container_use_and_missing_base(self):
        image = {'Id': 'sha256:overlay', 'Config': {'Labels': {
            'org.remora.play.local_only': 'true', 'org.remora.play.base': 'sha256:base'}}}
        with tempfile.TemporaryDirectory() as d, patch.object(play, 'inspect_image', side_effect=[image, None]), patch.object(play, 'docker') as docker:
            with self.assertRaises(play.InstallError):
                play.rollback('remora-local:play', Path(d))
            docker.assert_not_called()
        from types import SimpleNamespace
        with tempfile.TemporaryDirectory() as d, patch.object(play, 'inspect_image', side_effect=[image, {'Id': 'sha256:base'}]), patch.object(play, 'docker') as docker:
            docker.side_effect = [SimpleNamespace(stdout='cid\n'), SimpleNamespace(stdout='[{"Image":"sha256:overlay"}]')]
            with self.assertRaises(play.InstallError):
                play.rollback('remora-local:play', Path(d))
            self.assertFalse(any(c.args[:2] == ('image', 'rm') for c in docker.call_args_list))

    def test_rollback_preserves_untagged_parent_images(self):
        from types import SimpleNamespace
        image = {'Id': 'sha256:overlay', 'Config': {'Labels': {
            'org.remora.play.local_only': 'true', 'org.remora.play.base': 'sha256:untagged-base'}}}
        with tempfile.TemporaryDirectory() as d, patch.object(play, 'inspect_image', side_effect=[image, {'Id': 'sha256:untagged-base'}]), patch.object(play, 'docker', return_value=SimpleNamespace(stdout='')) as docker:
            play.rollback('remora-local:play', Path(d))
            docker.assert_any_call('image', 'rm', '--no-prune', 'remora-local:play')


class DownloadTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.cache = Path(tmp.name)
        self.body = b'pinned archive'
        self.m = MANIFEST | {'archive_bytes': len(self.body),
                             'archive_sha256': hashlib.sha256(self.body).hexdigest()}
        self.archive = self.cache / (self.m['archive_sha256'] + '.zip')

    def download(self):
        with patch.object(play.urllib.request, 'build_opener') as opener:
            opener.return_value.open.return_value = io.BytesIO(self.body)
            self.assertEqual(play.download(self.m, self.cache), self.archive)
        self.assertEqual(self.archive.read_bytes(), self.body)

    def test_new_download_removes_only_top_level_partial_files(self):
        keep = ['install.lock', 'e' * 64 + '.json', 'f' * 64 + '.zip', 'download', 'old-download-x']
        for name in keep:
            (self.cache / name).write_bytes(b'keep')
        folder = self.cache / 'download-dir'
        folder.mkdir()
        nested = folder / 'download-nested'
        nested.write_bytes(b'nested')
        pipe = self.cache / 'download-pipe'
        os.mkfifo(pipe)
        for name in ('download-old', 'download-', 'download-with\nnewline'):
            (self.cache / name).write_bytes(b'partial')

        self.download()
        self.assertEqual({p.name for p in self.cache.iterdir()},
                         {*keep, folder.name, pipe.name, self.archive.name})
        for name in keep:
            self.assertEqual((self.cache / name).read_bytes(), b'keep')
        self.assertEqual(nested.read_bytes(), b'nested')
        self.assertTrue(pipe.is_fifo())

    def test_new_download_unlinks_links_without_touching_their_targets(self):
        with tempfile.TemporaryDirectory() as d:
            target = Path(d) / 'download-target'
            target.write_bytes(b'keep')
            (self.cache / 'download-x').symlink_to(target)
            (self.cache / 'download-dir').symlink_to(d)
            (self.cache / 'download-dangling').symlink_to(Path(d) / 'missing')
            (self.cache / 'download-loop').symlink_to('download-loop')
            self.download()
            self.assertEqual(list(self.cache.iterdir()), [self.archive])
            self.assertEqual(target.read_bytes(), b'keep')

    def test_unremovable_partial_does_not_prevent_a_new_download(self):
        stuck = self.cache / 'download-stuck'
        stuck.write_bytes(b'partial')
        (self.cache / 'download-other').touch()
        real_unlink, refused = os.unlink, []

        def unlink(path, **kwargs):
            if Path(path).name == stuck.name:
                refused.append(path)
                raise PermissionError('cannot remove partial')
            return real_unlink(path, **kwargs)

        with patch.object(os, 'unlink', unlink):
            self.download()
        self.assertTrue(refused)
        self.assertEqual(stuck.read_bytes(), b'partial')
        self.assertEqual(set(self.cache.iterdir()), {stuck, self.archive})

    def test_old_partials_are_cleared_before_allocating_the_new_file(self):
        (self.cache / 'download-old').touch()
        with patch.object(tempfile, 'mkstemp', side_effect=OSError('no space')), \
                self.assertRaisesRegex(OSError, 'no space'):
            self.download()
        self.assertEqual(list(self.cache.iterdir()), [])

    def test_cleanup_skips_a_file_or_link_in_place_of_the_cache(self):
        partial = self.cache / 'download-old'
        partial.write_bytes(b'keep')
        link = self.cache / 'linked-cache'
        link.symlink_to(self.cache)
        for path in (partial, link):
            with self.subTest(path=path):
                play.remove_partial_downloads(path)
                self.assertEqual(partial.read_bytes(), b'keep')

    def test_unreadable_directory_listing_does_not_prevent_a_new_download(self):
        with patch.object(os, 'scandir', side_effect=PermissionError) as listing:
            self.download()
        listing.assert_called_once()
        self.assertEqual(list(self.cache.iterdir()), [self.archive])

    def test_cached_archive_leaves_partial_files_alone(self):
        self.archive.write_bytes(self.body)
        partial = self.cache / 'download-old'
        partial.write_bytes(b'partial')
        with patch.object(play.urllib.request, 'build_opener') as opener:
            self.assertEqual(play.download(self.m, self.cache), self.archive)
        opener.assert_not_called()
        self.assertEqual(partial.read_bytes(), b'partial')


class FakeHost:
    """A Docker host for the real install(). Only the docker command, the base inspection and the
    HTTP download are replaced; `steps` records what ran, in order. A built image carries the
    labels of the Dockerfile it was built from, and moving a tag leaves the old image in place."""
    BASE = 'sha256:' + 'b' * 64
    OLD = 'sha256:' + '1' * 64
    NEW = 'sha256:' + '2' * 64
    OTHER = 'sha256:' + 'e' * 64

    def __init__(self, directory):
        self.archive, self.m = fixture(directory)
        self.m |= {'terms_version': 'test-v1', 'provider': 'test', 'source_url': 'https://provider.example/package.zip'}
        self.cache = directory / 'cache'
        self.cache.mkdir()
        self.images = {i: {'Id': i, 'Config': {'Labels': None}} for i in (self.BASE, self.OTHER)}
        self.tags = {'base:clean': self.BASE}
        self.builds = self.OLD
        self.reports_id = len(self.OLD)  # characters of the id the build leaves; None for no file
        self.build_fails = self.tag_fails = self.daemon_gone = False
        self.base_check = lambda base, m: {'sdk': 37}
        self.during_build = lambda: None
        self.steps, self.printed = [], ''

    def run(self, argv, check=False, **_):
        def done(code=0, out='', err=''):
            if check and code:
                raise subprocess.CalledProcessError(code, argv)
            return subprocess.CompletedProcess(argv, code, out, err)
        if argv[:3] == ['docker', 'image', 'inspect']:
            if self.daemon_gone:
                return done(1, '[]', 'Cannot connect to the Docker daemon')
            image = self.images.get(self.tags.get(argv[3], argv[3]))
            return done(out=json.dumps([image])) if image else done(1, '[]', 'Error: No such image: ' + argv[3])
        if argv[:2] == ['docker', 'build']:
            self.steps.append('build')
            context = Path(argv[-1])
            for name in [*self.m['files'], *play.LOCAL_FILES]:
                assert (context / 'payload' / name).is_file(), name
            self.during_build()
            if self.build_fails:
                return done(1)
            labels = dict(line[len('LABEL '):].split('=', 1) for line in
                          (context / 'Dockerfile').read_text().splitlines() if line.startswith('LABEL '))
            self.images[self.builds] = {'Id': self.builds, 'Config': {
                'Labels': {k: json.loads(v) for k, v in labels.items()}}}
            if self.reports_id is not None:
                Path(argv[argv.index('--iidfile') + 1]).write_text(self.builds[:self.reports_id])
            return done()
        if argv[:2] == ['docker', 'tag']:
            self.steps.append('tag')
            assert self.receipt(argv[2]).is_file()
            if self.tag_fails or argv[2] not in self.images:
                return done(1, err='interrupted' if self.tag_fails else 'No such image')
            self.tags[argv[3]] = argv[2]
            return done()
        raise AssertionError('Unexpected command: ' + ' '.join(argv))

    def install(self, archive=None):
        self.steps = []
        out = io.StringIO()

        def recorded(step, real):
            def call(*args, **kwargs):
                self.steps.append(step)
                return real(*args, **kwargs)
            return call

        args = SimpleNamespace(accept_terms='test-v1', base='base:clean', tag=None, archive=archive)
        with patch.object(play.subprocess, 'run', side_effect=self.run), \
                patch.object(play, 'base_preflight', recorded('base check', self.base_check)), \
                patch.object(play.urllib.request, 'build_opener') as opener, \
                patch.object(play, 'verify_archive', recorded('verify', play.verify_archive)), \
                patch.object(play, 'extract_payload', recorded('extract', play.extract_payload)), \
                patch.object(play, 'atomic_json', recorded('receipt', play.atomic_json)), \
                contextlib.redirect_stdout(out):
            opener.return_value.open = recorded('download', lambda *_, **__: io.BytesIO(self.archive.read_bytes()))
            try:
                return play.install(args, self.m, self.cache)
            finally:
                self.printed = out.getvalue()

    def receipt(self, image):
        return self.cache / (image[7:] + '.json')

    def receipts(self):
        return sorted(p.name for p in self.cache.iterdir() if p.name != self.m['archive_sha256'] + '.zip')


class InstallFlowTests(unittest.TestCase):
    REBUILD = ['base check', 'verify', 'verify', 'extract', 'build', 'receipt', 'tag']

    @contextlib.contextmanager
    def host(self, installed=True):
        """A host, by default with the overlay installed by install() itself."""
        with tempfile.TemporaryDirectory() as d:
            host = FakeHost(Path(d))
            if installed:
                host.tag = host.install()['tag']
                host.builds = host.NEW
            yield host

    def assert_rebuilt(self, host, result, image):
        self.assertEqual(host.tags[host.tag], image)
        self.assertEqual(result['image'], image)
        self.assertNotIn('reused', result)
        self.assertEqual(json.loads(host.receipt(image).read_text()), result)
        self.assertIn('missing or unreadable', host.printed)
        self.assertIn(host.OLD, host.images)
        again = host.install()
        self.assertEqual(host.steps, [])
        self.assertEqual(again, result | {'reused': True})

    def test_first_install_builds_then_writes_the_receipt_then_tags(self):
        with self.host(installed=False) as host:
            result = host.install()
            self.assertEqual(host.steps, ['base check', 'download', *self.REBUILD[1:]])
            self.assertEqual(host.tags[result['tag']], host.OLD)
            self.assertEqual(json.loads(host.receipt(host.OLD).read_text()), result)
            self.assertNotIn('reused', result)
            self.assertNotIn('missing or unreadable', host.printed)

    def test_valid_receipt_is_reused_without_a_build(self):
        with self.host() as host:
            written = host.receipt(host.OLD).read_bytes()
            result = host.install()
            self.assertEqual(host.steps, [])
            self.assertEqual(result, json.loads(written) | {'reused': True})
            self.assertEqual(host.tags[host.tag], host.OLD)
            self.assertEqual(host.receipt(host.OLD).read_bytes(), written)
            self.assertEqual(host.printed, '')

    def test_missing_receipt_rebuilds_the_overlay_and_moves_the_tag(self):
        with self.host() as host:
            host.receipt(host.OLD).unlink()
            result = host.install()
            self.assertEqual(host.steps, self.REBUILD)
            self.assert_rebuilt(host, result, host.NEW)

    def test_emptied_cache_downloads_the_package_again_or_uses_the_given_archive(self):
        for given in [False, True]:
            with self.subTest(archive=given), self.host() as host:
                for p in host.cache.iterdir():
                    p.unlink()
                result = host.install(str(host.archive) if given else None)
                self.assertEqual(host.steps, ['base check', *([] if given else ['download', 'verify']), *self.REBUILD[2:]])
                self.assert_rebuilt(host, result, host.NEW)

    def test_unreadable_receipt_rebuilds_like_a_missing_one(self):
        # OLD again is a build answered from Docker's cache: the new receipt replaces the damaged one.
        for image in [FakeHost.NEW, FakeHost.OLD]:
            for label, damage in {'empty': lambda b: b'', 'cut short': lambda b: b[:len(b) // 2],
                                  'zeroed': lambda b: b'\0' * len(b), 'not text': lambda b: b'\xff\xfe\x80' + b,
                                  'not text inside a value': lambda b: b.replace(b'"test-v1"', b'"test-\xff"'),
                                  'not JSON': lambda b: b'receipt\n', 'nested too deep': lambda b: b'[' * 200000,
                                  'null': lambda b: b'null', 'list': lambda b: b'[' + b + b']',
                                  'string': lambda b: b'"receipt"', 'number': lambda b: b'0',
                                  'boolean': lambda b: b'true'}.items():
                with self.subTest(receipt=label, image=image[7:9]), self.host() as host:
                    host.builds = image
                    receipt = host.receipt(host.OLD)
                    receipt.write_bytes(damage(receipt.read_bytes()))
                    result = host.install()
                    self.assertEqual(host.steps, self.REBUILD)
                    self.assert_rebuilt(host, result, image)

    def test_receipt_path_that_is_no_file_rebuilds_without_following_links(self):
        for label in ['dangling link', 'link to a damaged file', 'link loop', 'pipe']:
            with self.subTest(receipt=label), self.host() as host:
                host.builds = host.OLD
                receipt = host.receipt(host.OLD)
                receipt.unlink()
                outside = host.cache.parent / 'outside'
                if label == 'pipe':
                    os.mkfifo(receipt)
                else:
                    receipt.symlink_to(receipt if label == 'link loop' else outside)
                if label == 'link to a damaged file':
                    outside.write_bytes(b'original')
                result = host.install()
                self.assertEqual(host.steps, self.REBUILD)
                self.assertTrue(receipt.is_file() and not receipt.is_symlink())
                self.assertEqual(outside.read_bytes() if outside.exists() else None,
                                 b'original' if label == 'link to a damaged file' else None)
                self.assert_rebuilt(host, result, host.OLD)

    def test_receipt_that_cannot_be_opened_counts_as_unreadable(self):
        with tempfile.NamedTemporaryFile() as f, patch.object(Path, 'read_text', side_effect=PermissionError):
            self.assertIsNone(play.read_receipt(Path(f.name)))

    def test_build_answered_from_the_cache_keeps_the_image_id(self):
        with self.host() as host:
            host.builds = host.OLD
            host.receipt(host.OLD).unlink()
            result = host.install()
            self.assertEqual(host.steps, self.REBUILD)
            self.assert_rebuilt(host, result, host.OLD)

    def test_other_labels_are_refused_with_or_without_a_receipt(self):
        with self.host() as host:
            right = host.images[host.OLD]['Config']['Labels']
        wrong = [None, {}]
        for key, value in right.items():
            wrong += [{k: v for k, v in right.items() if k != key}, right | {key: ''},
                      right | {key: value + '0'}, right | {key: value + '\n'}]
        for labels in wrong:
            for receipt in [True, False]:
                with self.subTest(labels=labels, receipt=receipt), self.host() as host:
                    host.images[host.OLD]['Config']['Labels'] = labels
                    if not receipt:
                        host.receipt(host.OLD).unlink()
                    before = host.receipts()
                    with self.assertRaisesRegex(play.InstallError, 'Refusing to overwrite'):
                        host.install()
                    self.assertEqual(host.steps, [])
                    self.assertEqual(host.tags[host.tag], host.OLD)
                    self.assertEqual(host.receipts(), before)

    def test_failing_build_moves_no_tag_and_writes_no_receipt(self):
        with self.host() as host:
            host.receipt(host.OLD).unlink()
            host.build_fails = True
            with self.assertRaises(subprocess.CalledProcessError):
                host.install()
            self.assertEqual(host.steps, self.REBUILD[:5])
            self.assertEqual(host.tags[host.tag], host.OLD)
            self.assertEqual(host.receipts(), [])
            host.build_fails = False
            self.assert_rebuilt(host, host.install(), host.NEW)

    def test_build_that_names_no_usable_image_moves_no_tag(self):
        for length in [None, 0, 20]:
            with self.subTest(length=length), self.host() as host:
                host.receipt(host.OLD).unlink()
                host.reports_id = length
                with self.assertRaises((play.InstallError, OSError)):
                    host.install()
                self.assertEqual(host.tags[host.tag], host.OLD)
                self.assertFalse(host.receipt(host.OLD).exists() or host.receipt(host.NEW).exists())

    def test_directory_at_the_receipt_path_is_never_taken_for_a_receipt(self):
        with self.host() as host:
            host.receipt(host.OLD).unlink()
            host.receipt(host.OLD).mkdir()
            self.assert_rebuilt(host, host.install(), host.NEW)
        with self.host() as host:  # the same id again: the directory is in the new receipt's place
            host.builds = host.OLD
            host.receipt(host.OLD).unlink()
            host.receipt(host.OLD).mkdir()
            with self.assertRaises(IsADirectoryError):
                host.install()
            self.assertNotIn('tag', host.steps)
            self.assertEqual(host.tags[host.tag], host.OLD)

    def test_rebuild_checks_the_archive_and_the_base_like_a_first_install(self):
        with self.host() as host:
            host.receipt(host.OLD).unlink()
            cached = host.cache / (host.m['archive_sha256'] + '.zip')
            cached.write_bytes(cached.read_bytes()[:-1])
            with self.assertRaisesRegex(play.InstallError, 'mismatch'):
                host.install()
            self.assertEqual(host.steps, ['base check', 'verify'])
            self.assertEqual((host.tags[host.tag], host.receipts()), (host.OLD, []))
            # The real base check, which refuses this image before it asks Docker for anything.
            host.base_check = play.base_preflight
            host.images[host.BASE]['Config']['OnBuild'] = ['RUN touch /bad']
            with self.assertRaisesRegex(play.InstallError, 'ONBUILD'):
                host.install()
            self.assertEqual(host.steps, ['base check'])
            self.assertEqual((host.tags[host.tag], host.receipts()), (host.OLD, []))

    def test_tag_that_moves_during_the_build_is_refused(self):
        for label, installed, now in [('changed', True, FakeHost.OTHER), ('disappeared', True, None),
                                      ('appeared', False, FakeHost.OTHER),
                                      ('changed to the built image', True, FakeHost.NEW)]:
            with self.subTest(tag=label), self.host() as host:
                host.receipt(host.OLD).unlink()
                if not installed:
                    del host.tags[host.tag]

                def move():
                    host.tags.pop(host.tag, None)
                    if now:
                        host.images.setdefault(now, {'Id': now, 'Config': {}})
                        host.tags[host.tag] = now
                host.during_build = move
                with self.assertRaisesRegex(play.InstallError, 'during build'):
                    host.install()
                self.assertEqual(host.steps, self.REBUILD[:5])
                self.assertEqual(host.tags.get(host.tag), now)
                self.assertEqual(host.receipts(), [])

    def test_tag_that_cannot_be_checked_after_the_build_is_refused(self):
        with self.host() as host:
            host.receipt(host.OLD).unlink()
            host.during_build = lambda: setattr(host, 'daemon_gone', True)
            with self.assertRaisesRegex(play.InstallError, 'Cannot connect'):
                host.install()
            self.assertEqual(host.steps, self.REBUILD[:5])
            self.assertEqual((host.tags[host.tag], host.receipts()), (host.OLD, []))

    def test_stop_between_receipt_and_tag_recovers_on_the_next_run(self):
        for image in [FakeHost.NEW, FakeHost.OLD]:
            with self.subTest(image=image[7:9]), self.host() as host:
                host.receipt(host.OLD).unlink()
                host.builds, host.tag_fails = image, True
                with self.assertRaisesRegex(play.InstallError, 'interrupted'):
                    host.install()
                self.assertEqual(host.tags[host.tag], host.OLD)
                self.assertEqual(host.receipts(), [host.receipt(image).name])
                host.tag_fails = False
                result = host.install()
                if image == host.OLD:  # the tag already names the image that was just built
                    self.assertEqual((host.steps, result['reused']), ([], True))
                else:
                    self.assertEqual(host.steps, self.REBUILD)
                    self.assert_rebuilt(host, result, image)


if __name__ == '__main__':
    unittest.main()
