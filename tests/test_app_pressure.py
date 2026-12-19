"""Run the actual early-init PSI guard on fixtures, without Android, Docker or mounts."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

VENDOR = Path(__file__).resolve().parents[1] / 'vendor'


class AppPressureTests(unittest.TestCase):
    def setUp(self):
        rc = (VENDOR / 'container-scripts/remora.props.rc').read_text()
        self.assertEqual(rc, (VENDOR / 'source-build/vendor-remora/remora.props.rc').read_text())
        # An action after init is too late. lmkd already holds the host's file open.
        actions = re.findall(r'^on early-init\n    exec -- /system/bin/sh -c "([^"]+)"', rc, re.M)
        script, = (body for body in actions if '/proc/pressure/memory' in body)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.cg = root / 'cgroup'
        self.proc = root / 'proc'
        self.psi = self.cg / 'apps/memory.pressure'
        self.mounts = self.proc / 'self/mountinfo'
        self.psi.parent.mkdir(parents=True)
        self.mounts.parent.mkdir(parents=True)
        (self.proc / '1').mkdir()
        (self.proc / '1/cgroup').write_text('0::/\n')
        self.mounts.write_text(f'11 10 0:31 / {self.cg} rw - cgroup2 cgroup rw,nsdelegate\n')
        (self.cg / 'cgroup.type').write_text('domain\n')
        (self.cg / 'cgroup.procs').write_text('11\n1\n')
        (self.cg / 'apps/cgroup.pressure').write_text('1\n')
        self.psi.write_text('some avg10=0.00\nfull avg10=0.00\n')
        # No real mount binary on PATH, even if the script changes.
        (root / 'grep').symlink_to(shutil.which('grep'))
        self.script = script.replace('/sys/fs/cgroup', str(self.cg)).replace('/proc/', f'{self.proc}/')

    def run_guard(self, prelude=''):
        script = 'mount() { echo "$@"; }\n' + prelude + '\n' + self.script
        return subprocess.run(['/bin/sh', '-c', script], env={'PATH': str(self.cg.parent)},
                              capture_output=True, text=True, check=True).stdout.strip()

    def test_binds_app_pressure_before_lmkd(self):
        self.assertEqual(self.run_guard(), f'-o bind {self.psi} {self.proc}/pressure/memory')
        self.assertRegex(self.psi.read_text(), r'^full \d+ \d+$')

    def test_no_apps_subtree_does_not_fall_back_to_the_namespace_root(self):
        self.psi.parent.rename(self.cg / 'other')
        root_psi = self.cg / 'memory.pressure'
        original = 'some avg10=0.00\nfull avg10=0.00\n'
        root_psi.write_text(original)
        self.assertEqual(self.run_guard(), '')
        self.assertEqual(root_psi.read_text(), original)

    def test_wrong_hierarchy_or_unavailable_psi_leaves_android_alone(self):
        for path, value in [
            (self.mounts, '11 10 0:31 / /sys rw - tmpfs tmpfs rw\n'),
            (self.mounts, self.mounts.read_text() + f'12 11 0:2 / {self.proc}/pressure/memory rw - tmpfs tmpfs rw\n'),
            (self.proc / '1/cgroup', '0::/containers.slice/docker.scope\n'),
            (self.cg / 'cgroup.type', None),  # host hierarchy root
            (self.cg / 'cgroup.procs', '11\n'),
            (self.cg / 'apps/cgroup.pressure', '0\n'),
            (self.psi, 'unavailable\n'),
            (self.psi, None),
        ]:
            with self.subTest(path=path, value=value):
                original = path.read_text()
                if value is None:
                    path.unlink()
                else:
                    path.write_text(value)
                try:
                    self.assertEqual(self.run_guard(), '')
                finally:
                    path.write_text(original)

    def test_writable_file_can_still_reject_a_trigger(self):
        self.assertEqual(self.run_guard('printf() { return 1; }'), '')


if __name__ == '__main__':
    unittest.main()
