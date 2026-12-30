"""Offline tests for the weekly public image job and the catalog changes it relies on
(bd remora-47jx). No network, no Docker daemon, no Android tree.

What these pin: a refreshed pin is only built when it is a pin every later build can sync; a
patch the last good build applied may not go missing silently; the fallback never publishes an
older Android than the one released; the catalog can carry a second release at all; and every
release says which Android source and which security patch level it carries.
"""
import datetime as dt
import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]


def load(name, rel):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


weekly = load('weekly_release', 'vendor/release/weekly-release.py')
pkg = load('package_release', 'vendor/release/package-release.py')

SHA_A, SHA_B, SHA_C = 'a' * 40, 'b' * 40, 'c' * 40


class CpuAvcSourceTest(unittest.TestCase):
    def test_encoder_needs_its_exact_archive(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            audit = {'files': [{'path': '/system_ext/lib64/libremoracpu.so'}]}
            pin = root / 'vendor/source-build/features/remora_agent/x264.sha256'
            src = root / 'vendor/remora_agent/x264' / ('x264-%s.tar.bz2' % SHA_A)
            pin.parent.mkdir(parents=True)
            src.parent.mkdir(parents=True)
            self.assertEqual([], pkg.cpu_avc_source(root, root, {'files': []}, root, 'old'))
            digest = hashlib.sha256(b'source').hexdigest()
            pin.write_text('%s  %s\n' % (digest, src.name))
            with self.assertRaises(pkg.PackagingError):
                pkg.cpu_avc_source(root, root, audit, root, 'missing')
            src.write_bytes(b'other')
            with self.assertRaises(pkg.PackagingError):
                pkg.cpu_avc_source(root, root, audit, root, 'wrong')
            src.write_bytes(b'source')
            ref, = pkg.cpu_avc_source(root, root, audit, root, 'image')
            self.assertEqual(SHA_A, ref['revision'])
            self.assertEqual(digest, ref['sha256'])
            self.assertEqual(b'source', (root / ref['file']).read_bytes())


def manifest(projects):
    rows = ''.join('  <project name="%s" path="%s" revision="%s"/>\n' % (p, p, r)
                   for p, r in projects.items())
    return ('<?xml version="1.0" encoding="UTF-8"?>\n<manifest>\n%s</manifest>\n' % rows).encode()


class Pins(unittest.TestCase):
    def test_compare(self):
        old = {'a': SHA_A, 'b': SHA_B, 'gone': SHA_C}
        new = {'a': SHA_A, 'b': SHA_C, 'new': SHA_A}
        d = weekly.compare_pins(old, new)
        self.assertEqual(d['changed'], [('b', SHA_B, SHA_C)])
        self.assertEqual(d['added'], ['new'])
        self.assertEqual(d['removed'], ['gone'])

    def test_parse(self):
        self.assertEqual(weekly.pin_projects(manifest({'x/y': SHA_A})), {'x/y': SHA_A})

    def test_a_snapshot_that_drops_a_project_is_refused(self):
        d = weekly.compare_pins({'a': SHA_A, 'b': SHA_B}, {'a': SHA_A})
        self.assertIn('lacks 1 project', weekly.refresh_refusal(d, {'a': SHA_A}))

    def test_a_snapshot_naming_a_branch_is_refused(self):
        new = {'a': 'refs/heads/lineage-24.0'}
        d = weekly.compare_pins({'a': SHA_A}, new)
        self.assertIn('not commit ids', weekly.refresh_refusal(d, new))

    def test_moving_mesa_or_libdrm_is_refused(self):
        for proj in weekly.MESA_PROJECTS:
            old, new = {proj: SHA_A, 'x': SHA_A}, {proj: SHA_B, 'x': SHA_A}
            self.assertIn('Mesa payload', weekly.refresh_refusal(weekly.compare_pins(old, new), new))

    def test_an_ordinary_move_is_accepted(self):
        old, new = {'bionic': SHA_A}, {'bionic': SHA_B, 'added': SHA_C}
        self.assertIsNone(weekly.refresh_refusal(weekly.compare_pins(old, new), new))


LOG = """\
=== source patches ===
WARN patch SKIPPED (conflicts), tree left clean: statusbar_hide_list
  ***WARN could not apply 0003-init-container.patch — SKIPPED (tree left clean)
WARN backport patch SKIPPED (conflicts): Add-toggle-to-enable-ADB-root
some other WARN line that is not a skip
"""


class Skips(unittest.TestCase):
    def test_every_skip_form_is_seen(self):
        self.assertEqual(weekly.skipped_patches(LOG), {
            'patch:statusbar_hide_list', 'container:0003-init-container.patch',
            'backport:Add-toggle-to-enable-ADB-root'})

    def test_a_clean_log_skips_nothing(self):
        self.assertEqual(weekly.skipped_patches('=== BUILD EXIT 0 ===\n'), set())

    def test_new_skips_against_the_baseline(self):
        self.assertEqual(weekly.new_skips({'patch:a', 'patch:b'}, ['patch:a']), ['patch:b'])
        self.assertEqual(weekly.new_skips({'patch:a'}, ['patch:a', 'patch:z']), [])

    def test_without_a_baseline_every_skip_is_new(self):
        # A refreshed pin has to prove it applies everything before a baseline exists.
        self.assertEqual(weekly.new_skips({'patch:a'}, None), ['patch:a'])


class Plan(unittest.TestCase):
    def test_refreshed_first_then_base_when_remora_moved(self):
        self.assertEqual(weekly.plan_candidates(True, 'new', 'old'), ['refreshed', 'base'])

    def test_unchanged_base_is_not_rebuilt(self):
        # A failed refresh over an unchanged base has nothing new to publish.
        self.assertEqual(weekly.plan_candidates(True, 'same', 'same'), ['refreshed'])
        self.assertEqual(weekly.plan_candidates(False, 'same', 'same'), [])

    def test_unrecorded_published_inputs_mean_changed(self):
        self.assertEqual(weekly.plan_candidates(False, 'x', None), ['base'])

    def test_force(self):
        self.assertEqual(weekly.plan_candidates(False, 'same', 'same', force=True), ['base'])


class Base(unittest.TestCase):
    def test_a_repin_in_the_repository_wins(self):
        pin, why = weekly.choose_base({'committed_pin_sha256': 'old'}, 'new', b'committed',
                                      b'published', b'stored')
        self.assertEqual(pin, b'committed')
        self.assertIn('repinned', why)

    def test_the_published_build_wins_over_an_older_repository_pin(self):
        # Falling back to the repository's pin after a refresh shipped would publish an OLDER
        # Android than the one users already run. The release itself says which pin that was,
        # so a run that died after uploading (its local copy stale) cannot get this wrong.
        pin, _ = weekly.choose_base({'committed_pin_sha256': 'same'}, 'same', b'committed',
                                    b'published', b'stale local copy')
        self.assertEqual(pin, b'published')

    def test_a_release_without_a_manifest_uses_the_local_copy(self):
        pin, _ = weekly.choose_base({'committed_pin_sha256': 'same'}, 'same', b'committed',
                                    None, b'stored')
        self.assertEqual(pin, b'stored')

    def test_lost_state_recovers_from_the_release(self):
        pin, _ = weekly.choose_base({}, 'same', b'committed', b'published', None)
        self.assertEqual(pin, b'published')

    def test_first_run(self):
        pin, _ = weekly.choose_base({}, 'same', b'committed', None, None)
        self.assertEqual(pin, b'committed')


class Digest(unittest.TestCase):
    trees = {'agent': 't1', 'vendor/source-build': 't2'}
    profile = {'features': 'mesa_source public_release'}

    def test_stable(self):
        a = weekly.inputs_digest({'x': SHA_A}, self.trees, self.profile)
        self.assertEqual(a, weekly.inputs_digest({'x': SHA_A}, dict(self.trees), dict(self.profile)))

    def test_each_input_counts(self):
        a = weekly.inputs_digest({'x': SHA_A}, self.trees, self.profile)
        self.assertNotEqual(a, weekly.inputs_digest({'x': SHA_B}, self.trees, self.profile))
        self.assertNotEqual(a, weekly.inputs_digest({'x': SHA_A}, self.trees | {'agent': 't9'},
                                                    self.profile))
        self.assertNotEqual(a, weekly.inputs_digest({'x': SHA_A}, self.trees,
                                                    {'features': 'public_release'}))

    def test_mesa_key_follows_mesa_and_libdrm_only(self):
        k = weekly.mesa_key({'external/mesa3d': SHA_A, 'external/libdrm': SHA_B, 'x': SHA_A})
        self.assertEqual(k, weekly.mesa_key({'external/mesa3d': SHA_A, 'external/libdrm': SHA_B}))
        self.assertNotEqual(k, weekly.mesa_key({'external/mesa3d': SHA_C,
                                                'external/libdrm': SHA_B}))


class Resign(unittest.TestCase):
    def test_window(self):
        now = dt.datetime(2027, 1, 1, tzinfo=dt.timezone.utc)
        soon = {'expires_at': (now + dt.timedelta(days=10)).isoformat()}
        later = {'expires_at': (now + dt.timedelta(days=60)).isoformat()}
        self.assertTrue(weekly.needs_resign(soon, now, 21))
        self.assertFalse(weekly.needs_resign(later, now, 21))


def entry(stamp, tag='remora24:x86_64-public'):
    name = 'remora24-x86_64-public-%s' % stamp
    ref = lambda suffix: {'file': name + suffix, 'bytes': 1, 'sha256': '0' * 64}  # noqa: E731
    return {'tag': tag, 'version_tag': 'remora24:x86_64-public-%s' % stamp,
            'image_id': 'sha256:' + '1' * 64, 'archive': ref('.tar.xz'), 'sbom': ref('.spdx.json'),
            'notices': ref('-notices.tar'), 'audit': ref('-audit.json.gz'),
            'provenance': ref('-provenance.json'), 'sources': [ref('-src-remora.tar.xz')],
            'android_sdk': 37, 'abi': ['x86_64'], 'arch_variant': 'x86_64',
            'public_audit_passed': True, 'google_payloads': False}


class CatalogMerge(unittest.TestCase):
    def test_a_new_release_replaces_its_tag(self):
        old, new = entry('20261113.035540'), entry('20261122.063000')
        self.assertEqual(pkg.merged_images(new, {'images': [old]}), [new])

    def test_other_tags_are_kept(self):
        other = entry('20261101.000000', tag='remora24:x86_64-public-lts')
        new = entry('20261122.063000')
        self.assertEqual(pkg.merged_images(new, {'images': [other]}), [new, other])

    def test_the_second_release_signs_and_verifies(self):
        """The bug this fixes: listing the old entry beside the new one made sign_catalog's own
        verification refuse it (duplicate tag), so no release after the first could be made."""
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            priv, pub = d / 'k.pem', d / 'image-signing-key.pem'
            subprocess.run(['openssl', 'genpkey', '-algorithm', 'ED25519', '-out', str(priv)],
                           check=True, capture_output=True)
            subprocess.run(['openssl', 'pkey', '-in', str(priv), '-pubout', '-out', str(pub)],
                           check=True, capture_output=True)
            out = d / 'out'
            out.mkdir()
            previous = {'sequence': 1, 'images': [entry('20261113.035540')]}
            new = entry('20261122.063000')
            with patch.object(pkg, 'HERE', d):
                pkg.sign_catalog(out, priv, pkg.merged_images(new, previous), 2)
            index = json.loads((out / 'index.json').read_text())
            self.assertEqual([im['version_tag'] for im in index['images']], [new['version_tag']])
            self.assertEqual(index['sequence'], 2)


PATCH, BUILD_ID = 'ro.build.version.security_patch', 'ro.build.id'
BUILD_PROP = """\
# begin build properties
# ro.build.id=COMMENTED.OUT
ro.build.id=CP2A.261205.007
ro.system.build.id=OTHER.ID
ro.build.version.incremental=20261122.063000
ro.build.version.sdk=37
ro.build.version.security_patch=2026-12-05
ro.build.version.security_patch.vendor=2025-01-05
ro.build.fingerprint=remora/remora_x86_64/remora:17/CP2A.261205.007/20261122.063000:user/release-keys
"""


def build_prop(prop=None, value=None):
    """BUILD_PROP with one property's value replaced, or its line left out."""
    rows = []
    for row in BUILD_PROP.splitlines():
        if prop and row.startswith(prop + '='):
            if value is None:
                continue
            row = '%s=%s' % (prop, value)
        rows.append(row + '\n')
    return ''.join(rows)


class SourceRelease(unittest.TestCase):
    def read(self, text):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / 'build.prop'
            path.write_text(text)
            return pkg.source_release(pkg.props(path))

    def refused(self, text, prop, value):
        with self.assertRaises(pkg.PackagingError) as e:
            self.read(text)
        self.assertIn('%s is %r,' % (prop, value), str(e.exception))

    def test_both_are_read(self):
        self.assertEqual(('2026-12-05', 'CP2A.261205.007'), self.read(BUILD_PROP))
        self.assertEqual(('2028-02-29', 'CP2A.261205.007'),
                         self.read(build_prop(PATCH, ' 2028-02-29 \r')))

    def test_a_missing_property_is_refused(self):
        # What is left still holds a longer name, another partition's id and a commented-out line.
        self.refused(build_prop(PATCH), PATCH, None)
        self.refused(build_prop(BUILD_ID), BUILD_ID, None)
        self.refused('', PATCH, None)

    def test_an_empty_property_is_refused(self):
        for prop in (PATCH, BUILD_ID):
            for value in ('', '   '):
                with self.subTest(prop=prop, value=value):
                    self.refused(build_prop(prop, value), prop, '')

    def test_a_patch_level_that_is_no_date_is_refused(self):
        for value in ('2026-13-01', '2026-02-29', '2026-12-00', '0000-12-05', '2026-12-5',
                      '2026-12', '20261205', '2026-W49-6', '2026/12/05', '05-12-2026',
                      '2026-12-05T00:00:00', '2026-12-055', '2026-12-05 2026-11-05', 'unknown',
                      '\u0662\u0660\u0662\u0666-\u0661\u0662-\u0660\u0665'):
            with self.subTest(value=value):
                self.refused(build_prop(PATCH, value), PATCH, value)

    def test_a_value_with_a_newline_is_refused(self):
        with self.assertRaises(pkg.PackagingError):
            pkg.source_release({PATCH: '2026-12-05\n', BUILD_ID: 'X'})

    def test_build_refuses_before_it_tags_or_writes(self):
        image_id = 'sha256:' + '1' * 64
        labels = {'remora.public_release': 'true', 'remora.arch_variant': 'x86_64'}
        for prop in (PATCH, BUILD_ID):
            with self.subTest(prop=prop), tempfile.TemporaryDirectory() as d:
                d = Path(d)
                (d / (image_id.replace(':', '-') + '.audit.json')).write_text(
                    json.dumps({'passed': True, 'image_id': image_id, 'failures': []}))
                docker = []

                def sh(*argv):
                    docker.append(argv[1:3])
                    return json.dumps([{'Id': image_id, 'Config': {'Labels': labels}}])

                def image_file(image, inner, dest):
                    dest.write_text(build_prop(prop))
                    return True

                with patch.object(pkg, 'sh', sh), patch.object(pkg, 'image_file', image_file), \
                        patch.object(pkg.catalog, 'image_id',
                                     side_effect=AssertionError('went on to the version tag')), \
                        self.assertRaisesRegex(pkg.PackagingError, prop + ' is None'):
                    pkg.main(['build', '--image', 'x', '--tree', str(d), '--public-tree', str(d),
                              '--out', str(d / 'out'), '--key', 'k', '--audit-dir', str(d)])
                self.assertEqual([('image', 'inspect')], docker)
                self.assertEqual([], list((d / 'out').iterdir()))


class ReleaseRecord(unittest.TestCase):
    def test_what_is_written_names_the_source_and_the_patch_level(self):
        same, moved = {'head': SHA_A, 'pinned': SHA_A}, {'head': SHA_B, 'pinned': SHA_A}
        prov, facts = pkg.release_record(
            image_id='sha256:1', version_tag='v', sdk=37, fingerprint='f', build_number='n',
            security_patch='2026-12-05', build_id='CP2A.261205.007', labels={'l': '1'},
            audit={'component_inventory_sha256': 'c'}, public_commit=SHA_C, manifest_sha256='m',
            inputs_digest=None, revisions={'a': same, 'b': moved})
        self.assertIn('no ARM translation', prov.pop('limitations'))
        self.assertEqual(prov, {
            'schema': 1, 'image_id': 'sha256:1', 'version_tag': 'v', 'fingerprint': 'f',
            'build_number': 'n', 'android_sdk': 37, 'security_patch': '2026-12-05',
            'build_id': 'CP2A.261205.007', 'labels': {'l': '1'},
            'audit_component_inventory_sha256': 'c', 'remora_public_tree_commit': SHA_C,
            'pinned_manifest_sha256': 'm', 'inputs_sha256': None, 'patched_projects': {'b': moved},
            'source_projects': {'a': same, 'b': moved}, 'abi': ['x86_64']})
        self.assertEqual(facts, {
            'android_sdk': 37, 'abi': ['x86_64'], 'arch_variant': 'x86_64', 'fingerprint': 'f',
            'public_audit_passed': True, 'google_payloads': False, 'security_patch': '2026-12-05'})

    def test_an_older_entry_without_a_patch_level_is_still_signed_and_re_signed(self):
        older = entry('20261101.000000', tag='remora24:x86_64-public-lts')
        new = entry('20261122.063000') | {'security_patch': '2026-12-05'}
        self.assertNotIn('security_patch', older)
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            priv = d / 'k.pem'
            subprocess.run(['openssl', 'genpkey', '-algorithm', 'ED25519', '-out', str(priv)],
                           check=True, capture_output=True)
            subprocess.run(['openssl', 'pkey', '-in', str(priv), '-pubout', '-out',
                            str(d / 'image-signing-key.pem')], check=True, capture_output=True)
            with patch.object(pkg, 'HERE', d):
                pkg.sign_catalog(d, priv, pkg.merged_images(new, {'images': [older]}), 2)
                pkg.main(['resign', '--out', str(d), '--key', str(priv)])
            index = json.loads((d / 'index.json').read_text())
            self.assertEqual((3, [new, older]), (index['sequence'], index['images']))


class Prune(unittest.TestCase):
    def test_only_what_neither_the_catalog_nor_a_kept_release_names(self):
        live, prev, old = entry('20261122.063000'), '20261115.063000', '20261108.063000'
        assets = (sorted(pkg.release_files(live)) + ['index.json', 'index.json.sig']
                  + ['remora24-x86_64-public-%s%s' % (prev, s) for s in ('.tar.xz', '-src-x.tar.xz')]
                  + ['remora24-x86_64-public-%s%s' % (old, s) for s in ('.tar.xz', '-audit.json.gz')])
        doomed = pkg.prunable(assets, {'images': [live]}, keep=['remora24-x86_64-public-' + prev])
        self.assertEqual(doomed, ['remora24-x86_64-public-%s-audit.json.gz' % old,
                                  'remora24-x86_64-public-%s.tar.xz' % old])

    def test_a_kept_name_does_not_match_a_longer_stamp(self):
        doomed = pkg.prunable(['remora24-x86_64-public-2026111.tar.xz'], {'images': []},
                              keep=['remora24-x86_64-public-202611'])
        self.assertEqual(doomed, ['remora24-x86_64-public-2026111.tar.xz'])


class Units(unittest.TestCase):
    def test_the_service_runs_the_published_script(self):
        service, timer = weekly.systemd_units('/usr/bin/python3', '/w/src/vendor/release/'
                                              'weekly-release.py', '/c/image-release.conf',
                                              '/w/src', 'main', 'Sun *-*-* 01:30:00')
        self.assertIn('ExecStartPre=/usr/bin/git -C /w/src fetch -q origin main', service)
        self.assertIn('ExecStart=/usr/bin/python3 -I /w/src/vendor/release/weekly-release.py run '
                      '--config /c/image-release.conf', service)
        self.assertIn('OnCalendar=Sun *-*-* 01:30:00', timer)
        self.assertIn('Persistent=true', timer)

    def test_lock_wraps_heavy_steps_only_when_configured(self):
        self.assertEqual(weekly.locked({'lock_command': ''}, ['m']), ['m'])
        self.assertEqual(weekly.locked({'lock_command': '/usr/local/bin/lock --'}, ['m']),
                         ['/usr/local/bin/lock', '--', 'm'])


if __name__ == '__main__':
    unittest.main()
