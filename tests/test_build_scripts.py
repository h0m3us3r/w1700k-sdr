# SPDX-License-Identifier: MIT
"""The build, now that it is Python: the top-level build.py (its targets and their order, which
of them a host that is not Linux hands to a container and how, the copy into the container's
tree and the copy of what was built back out), the C and C++ compile helper (tools/cbuild.py:
what is compiled again and what is not), the host programs' build (host/build.py), and that
every Python entry point of the repository says what it runs on (PEP 723), so that `uv run`
runs it on any system. No container is started here; a stand-in for docker records how it
would have been."""
import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import cbuild                                   # noqa: E402


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


build = load('top_build', ROOT / 'build.py')
host_build_script = load('host_build_script', ROOT / 'host/build.py')
sdr = load('sdr_build_script', ROOT / 'platform/linux/sdr.py')

# Every file a person or another script starts with Python.
ENTRY_POINTS = sorted(
    [p for p in ROOT.rglob('*.py') if not ({'build', 'tests', 'third_party', '.git', '.gemini'} & set(p.relative_to(ROOT).parts[:-1]))
     and re.search(r"^if __name__ == '__main__':", p.read_text(), re.M)]
    + [p for p in [ROOT / 'host/bin/w1700k', *(ROOT / 'init').iterdir()] if p.is_file() and p.read_bytes().startswith(b'#!/usr/bin/env python3')])
# The build's own: these are started through uv.
BUILD_SCRIPTS = {'build.py', 'host/build.py', 'services/sniffer/build.py', 'services/sigwatch/build.py', 'services/gps/build.py', 'services/elrs/build.py', 'services/esb/build.py', 'services/esb-video/build.py', 'services/droneid/build.py', 'services/spectrum/build.py', 'services/hub/build.py', 'services/tx/build.py', 'firmware/build.py', 'platform/linux/sdr.py',
                 'platform/linux/build.py', 'platform/rootfs/build.py', 'platform/loader/build.py', 'platform/dumper/build.py',
                 'platform/restorer/build.py', 'platform/images.py', 'tools/test_report.py', 'tools/check_hw_names.py',
                 'tools/r8152-rtl8159/build.py', 'services/sniffer/tools/design_filters.py'}


def script_block(text):
    """The PEP 723 `script` block of a file as {key: value}, or None; raises on a malformed one."""
    found = re.findall(r'(?m)^# /// script$\n((?:^#(?: .*)?$\n)+?)^# ///$', text)
    if not found:
        return None
    if len(found) > 1:
        raise ValueError('more than one script block')
    body = '\n'.join(line[2:] if line.startswith('# ') else line[1:] for line in found[0].splitlines())
    try:
        import tomllib
        return tomllib.loads(body)
    except ImportError:                         # Python 3.10: the two keys, read by hand
        out = {'requires-python': re.search(r'^requires-python = "([^"]+)"$', body, re.M).group(1)}
        out['dependencies'] = re.findall(r'"([^"]+)"', re.search(r'^dependencies = \[(.*?)\]', body, re.M | re.S).group(1))
        return out


class MetadataTest(unittest.TestCase):
    def test_every_entry_point_says_what_it_runs_on(self):
        self.assertGreater(len(ENTRY_POINTS), 20)
        for path in ENTRY_POINTS:
            name = path.relative_to(ROOT).as_posix()
            if name in ('host/soapy/examples/gnuradio_capture.py', 'host/w1700k/cli.py'):
                # GNU Radio is a system's package, not PyPI's: nothing to declare. And cli.py is
                # the package's module that host/bin/w1700k starts, not a script of its own.
                continue
            with self.subTest(script=name):
                block = script_block(path.read_text())
                self.assertIsNotNone(block, 'no PEP 723 block')
                self.assertEqual(block['requires-python'], '>=3.10')
                self.assertIsInstance(block['dependencies'], list)
                first = path.read_text().split('\n', 1)[0]
                self.assertIn(first, ('#!/usr/bin/env -S uv run --script', '#!/usr/bin/env python3'))
                if name in BUILD_SCRIPTS:
                    self.assertEqual(first, '#!/usr/bin/env -S uv run --script')

    def test_what_is_declared_is_what_is_imported(self):
        # third-party modules by the names their packages have on PyPI
        packages = {'numpy': 'numpy', 'scipy': 'scipy', 'serial': 'pyserial', 'paramiko': 'paramiko', 'ziglang': 'ziglang'}
        for path in ENTRY_POINTS:
            text = path.read_text()
            block = script_block(text)
            if block is None:
                continue
            declared = {re.split(r'[<>=! ]', d, maxsplit=1)[0] for d in block['dependencies']}
            imported = {packages[m] for m in re.findall(r'(?m)^(?:import|from) (\w+)', text) if m in packages}
            self.assertLessEqual(imported, declared, path.relative_to(ROOT).as_posix())
            self.assertLessEqual(declared, set(packages.values()), 'a dependency nothing here is known to need')

    def test_the_build_scripts_are_there_and_the_makefiles_are_not(self):
        for name in BUILD_SCRIPTS:
            self.assertTrue((ROOT / name).is_file(), name)
        left = [p.relative_to(ROOT).as_posix() for p in ROOT.rglob('Makefile')
                if not ({'build', '.git', '.gemini', 'third_party'} & set(p.relative_to(ROOT).parts))]
        # what stays is the kernel build system's own input for our module (Kbuild reads it)
        self.assertEqual(left, ['kernel/w1700k_sdr/Makefile'])
        self.assertTrue((ROOT / 'tools/r8152-rtl8159/Kbuild').is_file())
        self.assertFalse((ROOT / 'host/spectrum/embed.sh').exists())

    def test_text_files_are_checked_out_with_unix_line_ends(self):
        attributes = (ROOT / '.gitattributes').read_text()
        self.assertRegex(attributes, r'(?m)^\* +text=auto +eol=lf$')
        for path in [ROOT / 'build.py', ROOT / 'platform/rootfs/overlay/usr/sbin/w1700k-sniffer', ROOT / 'platform/docker/Dockerfile']:
            self.assertNotIn(b'\r', path.read_bytes(), path.name)


class TargetsTest(unittest.TestCase):
    def test_each_target_comes_after_what_it_needs(self):
        for target in build.TARGETS:
            seen = []
            for name in build.order([target]):
                for needed in build.TARGETS[name][0]:
                    self.assertIn(needed, seen, f'{name} before {needed}')
                seen.append(name)
            self.assertEqual(len(seen), len(set(seen)))
        self.assertEqual(build.order(['all']), ['toolchain', 'linux', 'sdr', 'firmware', 'rootfs', 'loader', 'images',
                                                'dumper', 'restorer', 'host', 'sniffer', 'sigwatch', 'gps', 'elrs', 'esb', 'esb-video', 'droneid', 'spectrum', 'hub', 'all'])
        self.assertEqual(build.order(['all'], with_tx=True), ['toolchain', 'linux', 'sdr', 'firmware', 'rootfs',
                                                              'loader', 'images', 'dumper', 'restorer', 'host',
                                                              'sniffer', 'sigwatch', 'gps', 'elrs', 'esb',
                                                              'esb-video', 'droneid', 'spectrum', 'hub', 'tx', 'all'])
        self.assertEqual(build.order(['rootfs', 'firmware']), ['toolchain', 'linux', 'sdr', 'firmware', 'rootfs'])

    def test_every_command_is_a_script_that_exists(self):
        for target, (needs, commands) in build.TARGETS.items():
            for needed in needs:
                self.assertIn(needed, build.TARGETS)
            for command in commands:
                self.assertTrue((ROOT / command[0]).is_file(), f'{target}: {command[0]}')
        self.assertLessEqual(build.LINUX_ONLY, set(build.TARGETS))

    def test_what_the_old_makefile_built_is_still_a_target(self):
        for name in ('all', 'toolchain', 'linux', 'sdr', 'rootfs', 'loader', 'images', 'dumper', 'restorer', 'firmware',
                     'host', 'check', 'sweep', 'bench', 'clean', 'distclean'):
            self.assertIn(name, build.TARGETS)

    def cli(self, *args, env=None):
        return subprocess.run([sys.executable, str(ROOT / 'build.py'), *args], capture_output=True, text=True,
                              env=env or os.environ, timeout=600)

    def test_the_command_line(self):
        listed = self.cli('--list')
        self.assertEqual(listed.returncode, 0)
        self.assertEqual([line.split()[0] for line in listed.stdout.splitlines()], list(build.TARGETS))
        self.assertNotIn(' tx', [l for l in listed.stdout.splitlines() if l.startswith('all ')][0])
        listed_tx = self.cli('--list', '--with-tx')
        self.assertEqual(listed_tx.returncode, 0)
        self.assertIn(' tx', [l for l in listed_tx.stdout.splitlines() if l.startswith('all ')][0])
        self.assertEqual(self.cli('nonsense').returncode, 2)
        self.assertEqual(self.cli('--jobs', '0', 'firmware').returncode, 2)
        self.assertEqual(self.cli('--docker', '--native', 'firmware').returncode, 2)
        self.assertEqual(self.cli('--with-tx', '--without-tx', 'firmware').returncode, 2)
        self.assertIn('uv run build.py check', self.cli('--help').stdout)

    def test_dual_tx_build_paths_in_sdr_and_rootfs(self):
        self.assertNotIn('tx', sdr.RX_STEPS)
        self.assertIn('tx', sdr.STEPS)
        rootfs_mod = load('rootfs_build_script', ROOT / 'platform/rootfs/build.py')
        rx_files = rootfs_mod.overlay_files(with_sdr=False, with_tx=False)
        tx_files = rootfs_mod.overlay_files(with_sdr=False, with_tx=True)
        for rel in ('usr/sbin/w1700k-tx', 'etc/w1700k/tx.conf'):
            self.assertNotIn(rel, rx_files)
            self.assertIn(rel, tx_files)
        self.assertNotIn('w1700k-tx', rx_files['etc/inittab'][0].decode())
        self.assertIn('::respawn:/usr/sbin/w1700k-tx run', tx_files['etc/inittab'][0].decode())
        self.assertIn('firmware', build.TX_AWARE_TARGETS)
        tx_cmd = build.container_command('docker', ['images'], 2, False, with_tx=True)
        self.assertIn('--with-tx', tx_cmd)
        rx_cmd = build.container_command('docker', ['images'], 2, False, with_tx=False)
        self.assertNotIn('--with-tx', rx_cmd)

    def test_a_failing_step_stops_the_build_and_says_which(self):
        with tempfile.TemporaryDirectory() as tmp:
            # a copy of the script beside a firmware build that fails: the next target is not run
            shutil.copy(ROOT / 'build.py', tmp)
            (Path(tmp) / 'firmware').mkdir()
            (Path(tmp) / 'firmware/build.py').write_text('import sys\nsys.exit(3)\n')
            (Path(tmp) / 'services/sniffer').mkdir(parents=True)
            (Path(tmp) / 'services/sniffer/build.py').write_text('open("ran", "w")\n')
            result = subprocess.run([sys.executable, str(Path(tmp) / 'build.py'), '--native', 'firmware', 'sniffer'],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 1)
            self.assertIn('firmware/build.py --out firmware/build --without-tx failed (3)', result.stderr)
            self.assertFalse((Path(tmp) / 'ran').exists())


class ContainerTest(unittest.TestCase):
    """What a host that is not Linux does, with a stand-in for docker."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-build-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def test_the_command_that_runs_the_container(self):
        command = build.container_command('docker', ['images', 'host'], 4, True, '1000:1000')
        self.assertEqual(command[:3], ['docker', 'run', '--rm'])
        at = command.index(build.image_tag())
        self.assertEqual(command[at:], [build.image_tag(), 'python3', '/src/build.py', '--inside', '--jobs', '4', 'images', 'host'])
        options = command[3:at]
        self.assertIn(f'{ROOT}:/src', options)
        self.assertIn(f'{build.VOLUME}:/work', options)
        self.assertEqual(options[options.index('--user') + 1], '1000:1000')
        self.assertIn('-t', options)
        plain = build.container_command('podman', ['host'], None, False)
        self.assertNotIn('--user', plain)
        self.assertNotIn('-t', plain)
        self.assertNotIn('--jobs', plain)

    def test_the_image_is_named_by_its_recipe(self):
        tag = build.image_tag()
        self.assertRegex(tag, r'^w1700k-sdr-build:[0-9a-f]{12}$')
        text = build.DOCKERFILE.read_text()
        self.assertRegex(text, r'(?m)^FROM debian:\S+$')
        for package in ('build-essential', 'clang', 'lld', 'libfftw3-dev', 'libssl-dev', 'python3', 'rsync', 'cpio', 'unzip',
                        'bc', 'file', 'wget', 'git'):
            self.assertRegex(text, rf'(?m)^\s+.*\b{re.escape(package)}\b', package)
        self.assertRegex(text, r'(?m)^USER build$', 'Buildroot is not built as root')
        # The firmware needs clang 17 or newer (firmware/build.py), which the `clang` of Debian 12
        # is not: one of its later ones by number, with the linker and the tools of the same,
        # and their directory first on PATH, which is what makes them `clang` and `ld.lld`.
        numbered = re.search(r'\bclang-(\d+)\b', text)
        self.assertIsNotNone(numbered, 'a clang by its version')
        version = numbered.group(1)
        self.assertGreaterEqual(int(version), 17)
        for package in (f'lld-{version}', f'llvm-{version}'):
            self.assertRegex(text, rf'(?m)^\s+.*\b{package}\b', package)
        self.assertNotRegex(text, r'(?m)^\s+.*\bclang (lld|llvm)\b', 'not the release\'s default clang as well')
        self.assertRegex(text, rf'(?m)^ENV PATH=/usr/lib/llvm-{version}/bin:\$PATH$')

    def stand_in(self, name='docker', image_there=True, volume_there=True):
        """A program on PATH that records its arguments, a call a line."""
        bin_dir = self.tmp / 'bin'
        bin_dir.mkdir(exist_ok=True)
        log = self.tmp / 'calls'
        script = bin_dir / name
        script.write_text('#!/bin/sh\n'
                          f'echo "$*" >> "{log}"\n'
                          f'case "$1 $2" in "image inspect") exit {0 if image_there else 1} ;; '
                          f'"volume inspect") exit {0 if volume_there else 1} ;; esac\nexit 0\n')
        script.chmod(0o755)
        return log, dict(os.environ, PATH=f'{bin_dir}{os.pathsep}{os.environ["PATH"]}', W1700K_CONTAINER_ENGINE=name)

    @unittest.skipUnless(os.name == 'posix', 'the stand-in is a shell script')
    def test_asked_for_a_container_everything_runs_in_it(self):
        log, env = self.stand_in(image_there=False)
        result = subprocess.run([sys.executable, str(ROOT / 'build.py'), '--docker', '--jobs', '3', 'firmware', 'host'],
                                capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 0, result.stderr)
        calls = log.read_text().splitlines()
        self.assertEqual(calls[0], f'image inspect {build.image_tag()}')
        self.assertEqual(calls[1], f'build -t {build.image_tag()} -f {build.DOCKERFILE} {build.DOCKERFILE.parent}')
        self.assertTrue(calls[2].startswith('run --rm --init '))
        self.assertTrue(calls[2].endswith(f'{build.image_tag()} python3 /src/build.py --inside --jobs 3 firmware host'))
        self.assertEqual(len(calls), 3, 'nothing was built here as well')

    @unittest.skipUnless(os.name == 'posix', 'the stand-in is a shell script')
    def test_an_image_that_is_there_is_not_made_again(self):
        log, env = self.stand_in()
        subprocess.run([sys.executable, str(ROOT / 'build.py'), '--docker', 'firmware'], capture_output=True, env=env, check=True)
        self.assertEqual([call.split()[0] for call in log.read_text().splitlines()], ['image', 'run'])

    @unittest.skipUnless(os.name == 'posix', 'the stand-in is a shell script')
    def test_a_container_that_fails_fails_the_build(self):
        log, env = self.stand_in()
        (self.tmp / 'bin/docker').write_text('#!/bin/sh\n[ "$1" = run ] && exit 7\nexit 0\n')
        result = subprocess.run([sys.executable, str(ROOT / 'build.py'), '--docker', 'host'], capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 1)
        self.assertIn('the build in the container failed', result.stderr)

    def test_which_targets_a_host_that_is_not_linux_hands_over(self):
        # as main() decides it: a target goes to the container when it, or anything it needs,
        # builds on Linux only
        handed = {t for t in build.TARGETS if set(build.order([t])) & build.LINUX_ONLY}
        self.assertEqual(handed, {'toolchain', 'linux', 'sdr', 'rootfs', 'loader', 'images', 'dumper', 'restorer', 'host', 'sniffer', 'sigwatch', 'gps', 'elrs', 'esb', 'droneid', 'spectrum', 'hub', 'tx', 'all'})
        self.assertEqual(set(build.TARGETS) - handed, {'firmware', 'esb-video', 'check', 'sweep', 'bench', 'clean', 'distclean'})

    def test_no_container_program_is_said_plainly(self):
        env = dict(os.environ, PATH=str(self.tmp), W1700K_CONTAINER_ENGINE='')
        result = subprocess.run([sys.executable, str(ROOT / 'build.py'), '--docker', 'host'], capture_output=True, text=True, env=env)
        self.assertEqual(result.returncode, 1)
        self.assertIn('neither docker nor podman is here', result.stderr)

    def tree(self, files):
        base = Path(tempfile.mkdtemp(dir=self.tmp))
        for name, data in files.items():
            (base / name).parent.mkdir(parents=True, exist_ok=True)
            (base / name).write_bytes(data)
        return base

    def listing(self, base):
        return {p.relative_to(base).as_posix(): p.read_bytes() for p in base.rglob('*') if p.is_file()}

    def test_the_checkout_is_copied_in_without_what_is_built(self):
        source = self.tree({'build.py': b'top', 'host/stream/src/main.cpp': b'int main(){}', 'platform/build/downloads/big': b'x' * 10,
                            'host/stream/build/main.o': b'object', '.git/config': b'git', 'tests/__pycache__/a.pyc': b'c',
                            'out/old': b'o', 'docs/a b.md': b'spaces'})
        target = Path(tempfile.mkdtemp(dir=self.tmp))
        self.assertEqual(build.mirror(source, target), (3, 0))
        self.assertEqual(self.listing(target), {'build.py': b'top', 'host/stream/src/main.cpp': b'int main(){}', 'docs/a b.md': b'spaces'})
        # a second time nothing is copied; what the build made in the tree stays; what left the checkout goes
        (target / 'host/stream/build').mkdir()
        (target / 'host/stream/build/main.o').write_bytes(b'built in the container')
        (target / 'platform/build/buildroot').mkdir(parents=True)
        (target / 'platform/build/buildroot/stamp').write_bytes(b's')
        self.assertEqual(build.mirror(source, target), (0, 0))
        (source / 'docs/a b.md').unlink()
        (source / 'docs').rmdir()
        time.sleep(0.01)
        (source / 'build.py').write_bytes(b'changed')
        os.utime(source / 'build.py', (time.time() + 10, time.time() + 10))
        self.assertEqual(build.mirror(source, target), (1, 1))
        self.assertEqual(self.listing(target), {'build.py': b'changed', 'host/stream/src/main.cpp': b'int main(){}',
                                                'host/stream/build/main.o': b'built in the container',
                                                'platform/build/buildroot/stamp': b's'})
        self.assertFalse((target / 'docs').exists())

    def test_times_are_kept_so_that_nothing_is_built_twice(self):
        source = self.tree({'a.c': b'int a;'})
        os.utime(source / 'a.c', (1_600_000_000, 1_600_000_000))
        target = Path(tempfile.mkdtemp(dir=self.tmp))
        build.mirror(source, target)
        self.assertEqual(int((target / 'a.c').stat().st_mtime), 1_600_000_000)
        # same-size edit with the same mtime must still be mirrored
        (source / 'a.c').write_bytes(b'int b;')
        os.utime(source / 'a.c', (1_600_000_000, 1_600_000_000))
        self.assertEqual(build.mirror(source, target), (1, 0))
        self.assertEqual((target / 'a.c').read_bytes(), b'int b;')

    @unittest.skipUnless(os.name == 'posix', 'file modes are a POSIX matter')
    def test_programs_stay_programs(self):
        source = self.tree({'init/install': b'#!/usr/bin/env python3\n', 'README.md': b'text'})
        (source / 'init/install').chmod(0o755)
        (source / 'README.md').chmod(0o644)
        target = Path(tempfile.mkdtemp(dir=self.tmp))
        build.mirror(source, target)
        self.assertEqual([(target / name).stat().st_mode & 0o777 for name in ('init/install', 'README.md')], [0o755, 0o644])
        (source / 'README.md').chmod(0o755)             # a mode alone that changed is carried over too
        self.assertEqual(build.mirror(source, target), (0, 0))
        self.assertEqual((target / 'README.md').stat().st_mode & 0o777, 0o755)

    def test_what_was_built_comes_back_to_where_a_build_here_leaves_it(self):
        built = self.tree({'platform/build/images/system.fit': b'fit', 'platform/build/images/sub/root.img': b'root',
                           'platform/build/downloads/linux.tar': b'not wanted', 'firmware/build/w1700k_wm.bin': b'wm',
                           'host/stream/build/w1700k-stream': b'elf', 'host/stream/build/main.o': b'object',
                           'kernel/w1700k_sdr/build/w1700k_sdr.ko': b'ko', 'tests/build/report.html': b'<html>',
                           'tests/build/harness': b'not wanted'})
        (built / 'host/stream/build/w1700k-stream').chmod(0o755)
        checkout = Path(tempfile.mkdtemp(dir=self.tmp))
        files = build.export(built, checkout)
        self.assertEqual(self.listing(checkout), {'platform/build/images/system.fit': b'fit', 'platform/build/images/sub/root.img': b'root',
                                                  'firmware/build/w1700k_wm.bin': b'wm', 'host/stream/build/w1700k-stream': b'elf',
                                                  'kernel/w1700k_sdr/build/w1700k_sdr.ko': b'ko', 'tests/build/report.html': b'<html>'})
        self.assertEqual(len(files), 6)
        if os.name == 'posix':
            self.assertTrue(os.access(checkout / 'host/stream/build/w1700k-stream', os.X_OK))


@unittest.skipUnless(cbuild.have(cbuild.tool('CC', 'cc')), 'needs a C compiler')
class FirmwareCompilerTest(unittest.TestCase):
    """firmware/build.py with a clang that is too old to build the firmware, as Debian 12's own
    is: it says so, and what is needed, before anything is compiled."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp)

    def clang(self, body):
        """A stand-in `clang`, first on PATH."""
        (self.tmp / 'bin').mkdir(exist_ok=True)
        path = self.tmp / 'bin/clang'
        path.write_text('#!/bin/sh\n' + body)
        path.chmod(0o755)
        return dict(os.environ, PATH=f'{self.tmp / "bin"}{os.pathsep}{os.environ["PATH"]}')

    def run_build(self, env):
        return subprocess.run([sys.executable, str(ROOT / 'firmware/build.py'), '--out', str(self.tmp / 'out')],
                              capture_output=True, text=True, env=env)

    @unittest.skipIf(sys.platform == 'win32', 'the stand-in compiler is a shell script')
    def test_a_clang_that_does_not_know_the_architecture_is_named_with_what_is_needed(self):
        # as clang 14 to 16 answer
        old = self.clang('case "$*" in *--version*) echo "Debian clang version 14.0.6"; exit 0;; esac\n'
                         'echo "clang: error: invalid arch name \'rv32ima_zicsr\', unsupported standard user-level '
                         'extension \'zicsr\'" >&2\nexit 1\n')
        result = self.run_build(old)
        self.assertEqual(result.returncode, 1)
        self.assertIn('the firmware needs clang 17 or newer, with its RISC-V target', result.stderr)
        self.assertIn('(Debian clang version 14.0.6) does not compile for rv32ima_zicsr', result.stderr)
        self.assertIn("unsupported standard user-level extension 'zicsr'", result.stderr)
        self.assertNotIn('Traceback', result.stderr)
        self.assertEqual(list((self.tmp / 'out').glob('*.bin')), [], 'nothing was built')

    @unittest.skipUnless(shutil.which('clang'), 'needs clang')
    def test_the_clang_that_is_here_is_asked_what_the_builds_will_ask_of_it(self):
        firmware_build = load('firmware_build_script', ROOT / 'firmware/build.py')
        self.assertEqual({march for march, _ in firmware_build.ARCHITECTURES},
                         {flag.split('=')[1] for flags in (firmware_build.own.blob.CFLAGS, firmware_build.own.DSP_CFLAGS)
                          for flag in flags if flag.startswith('-march=')})
        firmware_build.check_clang()        # the one the tests' own firmware is built with: nothing to say


class CompileTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-cbuild-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        (self.tmp / 'a.c').write_text('#include "a.h"\nint main(void) { return VALUE; }\n')
        (self.tmp / 'a.h').write_text('#define VALUE 3\n')
        self.cc = cbuild.tool('CC', 'cc')

    def make(self, flags=()):
        return cbuild.program(self.cc, [f'-I{self.tmp}', *flags], [self.tmp / 'a.c'], self.tmp / 'out/a')

    def test_only_what_changed_is_built_again(self):
        self.assertTrue(self.make())
        self.assertEqual(subprocess.run([str(self.tmp / 'out/a')]).returncode, 3)
        self.assertFalse(self.make(), 'nothing changed')
        # (what was built is made ten seconds older, whatever the filesystem's clock counts in)
        for path in (self.tmp / 'out').rglob('*'):
            if path.is_file():
                os.utime(path, (time.time() - 10, time.time() - 10))
        (self.tmp / 'a.h').write_text('#define VALUE 4\n')
        self.assertTrue(self.make(), 'a header it includes changed')
        self.assertEqual(subprocess.run([str(self.tmp / 'out/a')]).returncode, 4)
        self.assertFalse(self.make())
        self.assertTrue(self.make(['-DOTHER']), 'its options changed')
        self.assertFalse(self.make(['-DOTHER']))

    def test_what_the_compiler_says_is_passed_on(self):
        (self.tmp / 'a.c').write_text('int main(void) { return undeclared; }\n')
        with self.assertRaisesRegex(cbuild.BuildFailed, 'undeclared'):
            self.make()
        self.assertFalse((self.tmp / 'out/a').exists())

    def test_options_a_compiler_does_not_have_are_passed_over(self):
        picked = cbuild.first_accepted(self.cc, [['--no-such-option-anywhere'], ['-O1'], []])
        self.assertEqual(picked, ['-O1'])
        self.assertEqual(cbuild.first_accepted(self.cc, [['--no-such-option-anywhere'], []]), [])

    def test_dependency_files(self):
        dep = self.tmp / 'x.d'
        dep.write_text('out/a.o: src/a.c \\\n include/b.h with\\ space.h\n\ninclude/b.h:\n')
        self.assertEqual(cbuild._dependencies(dep), ['src/a.c', 'include/b.h', 'with space.h'])
        dep.write_text('C:\\out\\a.o: C:\\src\\a.c D:\\inc\\b.h\n')
        self.assertEqual(cbuild._dependencies(dep), ['C:\\src\\a.c', 'D:\\inc\\b.h'])
        self.assertIsNone(cbuild._dependencies(self.tmp / 'absent.d'))

    def test_jobs(self):
        saved = os.environ.get('JOBS')
        try:
            os.environ['JOBS'] = '3'
            self.assertEqual(cbuild.jobs(), 3)
            os.environ['JOBS'] = 'many'
            self.assertGreaterEqual(cbuild.jobs(), 1)
        finally:
            os.environ.pop('JOBS', None) if saved is None else os.environ.__setitem__('JOBS', saved)


class HostBuildTest(unittest.TestCase):
    def test_the_page_is_compiled_in_as_it_is(self):
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / 'index.html').write_bytes(b'<p>\x00\xff</p>' * 5)
            (Path(tmp) / 'app.js').write_bytes(b'')
            (Path(tmp) / 'sub').mkdir()
            text = host_build_script.web_assets(tmp)
        self.assertIn('#include "web.h"', text)
        self.assertIn('{"/app.js", file0, 0},', text)
        self.assertIn('{"/index.html", file1, 45},', text)
        self.assertIn('const size_t kWebFileCount = 2;', text)
        octets = re.search(r'file1\[\] = \{\n(.*?)\n0\};', text, re.S).group(1)
        self.assertEqual(bytes(int(v, 16) for v in re.findall(r'0x([0-9a-f]{2}),', octets)), b'<p>\x00\xff</p>' * 5)

    def test_the_real_page_is_what_the_server_was_built_with(self):
        generated = ROOT / 'host/spectrum/build/web_assets.cpp'
        if not generated.is_file():
            self.skipTest('the spectrum server is not built (uv run host/build.py spectrum)')
        self.assertEqual(generated.read_text(), host_build_script.web_assets(ROOT / 'host/spectrum/web'))

    def test_what_it_builds_and_what_it_leaves_out(self):
        self.assertEqual(host_build_script.PROGRAMS, ('stream', 'spectrum', 'recv', 'soapy'))
        result = subprocess.run([sys.executable, str(ROOT / 'host/build.py'), 'nothing'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 2)

    def test_the_units_programs_are_the_ones_its_root_installs(self):
        rootfs = (ROOT / 'platform/rootfs/build.py').read_text()
        for name in [*sdr.SDR_CLIENTS.values(), *sdr.UNIT_PROGRAMS.values()]:
            self.assertIn(f"'{name}'", rootfs, name)
        for source in [*sdr.SDR_CLIENTS, *sdr.UNIT_PROGRAMS]:
            self.assertTrue((ROOT / 'kernel/w1700k_sdr' / f'{source}.c').is_file(), source)
        self.assertIn("'services/sniffer/build/unit/w1700k-sniffd'", rootfs)
        self.assertIn("'services/elrs/build/unit/w1700k-elrsd'", rootfs)
        self.assertIn("'services/esb/build/unit/w1700k-esbd'", rootfs)
        self.assertIn("'services/esb-video/build/unit/w1700k-esb-videod'", rootfs)
        self.assertIn("'services/droneid/build/unit/w1700k-droneidd'", rootfs)
        self.assertIn("'services/hub/build/unit/w1700k-hubd'", rootfs)
        self.assertIn("'services/hub/build/unit/w1700k-sdrd'", rootfs)


if __name__ == '__main__':
    unittest.main()
