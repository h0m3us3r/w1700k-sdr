#!/usr/bin/env -S uv run --script
# SPDX-License-Identifier: MIT
# /// script
# requires-python = ">=3.10"
# dependencies = [
#     "numpy>=1.26",      # DSP tools and tests (tests skip without it)
#     "pyserial>=3.5",    # init/'s serial console, and its tests
# ]
# ///
"""Build this repository: what `make` did, on any system with uv.

    uv run build.py                 build the receive-only image & tools (default, no TX)
    uv run build.py --with-tx       build everything including the opt-in 3-band TX SDR service
    uv run build.py check           run the test suite; its report is tests/build/report.html
    uv run build.py firmware host   only these (and what they need)
    uv run build.py --list          the targets

  toolchain   Buildroot cross toolchain, target packages and the host tools later steps use
  linux       the Linux Image and device tree
  sdr         the w1700k_sdr module and the unit's programs
  firmware    our MT7996 ROM patch, WM/WA firmware and stream programs
  rootfs      the read-only root filesystem, with the module and clients installed
  loader      our U-Boot, which stock U-Boot loads from NAND; also mkimage
  images      the system and recovery FITs, the root and the durable images
  dumper      the write-free NAND dumper used for the backup before installation
  restorer    the restorer, which writes a backup back
  host        the stream service, the spectrum server, the IQ recorder, the SoapySDR module
  tx          the opt-in 3-band TX SDR CLI/daemon (included in unit images with --with-tx)
  all         images, dumper, restorer, firmware, host, and RX services (+tx with --with-tx)
  check       every test (none needs a unit)
  sweep       each stream mode on a unit that is reachable, briefly, added to the report
  bench       watch the stream this host is taking in, until Ctrl-C
  clean       remove build outputs but keep downloads and prepared sources
  distclean   remove everything the build created, downloads included

Unit images land in platform/build/images/, MT7996 firmware in firmware/build/, host programs
under host/. The first build downloads about 500 MB of sources and compiles a cross toolchain:
about ten minutes on a 20-core machine plus downloads; later builds are incremental.
--jobs N (or JOBS=N) limits parallel compile jobs (default: all CPUs).

Where it runs. Buildroot, the kernel, U-Boot and the host programs build on Linux. On Linux
(WSL included) every target runs here. Anywhere else, the targets that need Linux run in a
container (Docker or Podman, platform/docker/Dockerfile): the checkout is copied into a volume,
built there, and what was built is copied back to where a Linux build leaves it. `firmware` and
`check` need only compilers and run here on any system that has them.
--docker runs every target in the container, also on Linux; --native never uses one.
"""
import argparse
import filecmp
import hashlib
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parent

# target: (the targets it needs first, the commands it runs)
TARGETS = {
    'toolchain': ((), [['platform/rootfs/build.py', 'toolchain']]),
    'linux': (('toolchain',), [['platform/linux/build.py']]),
    'sdr': (('linux',), [['platform/linux/sdr.py']]),
    'firmware': ((), [['firmware/build.py', '--out', 'firmware/build']]),
    'rootfs': (('sdr', 'firmware'), [['platform/rootfs/build.py', 'image']]),
    'loader': (('toolchain',), [['platform/loader/build.py']]),
    'images': (('rootfs', 'loader'), [['platform/images.py']]),
    'dumper': (('toolchain',), [['platform/dumper/build.py']]),
    'restorer': (('toolchain',), [['platform/restorer/build.py']]),
    'host': ((), [['host/build.py']]),
    'sniffer': ((), [['services/sniffer/build.py', 'host']]),
    'sigwatch': ((), [['services/sigwatch/build.py', 'host']]),
    'gps': ((), [['services/gps/build.py', 'host']]),
    'elrs': ((), [['services/elrs/build.py', 'host']]),
    'esb': ((), [['services/esb/build.py', 'host']]),
    'esb-video': ((), [['services/esb-video/build.py', 'host']]),
    'droneid': ((), [['services/droneid/build.py', 'host']]),
    'spectrum': ((), [['services/spectrum/build.py', 'host']]),
    'hub': ((), [['services/hub/build.py', 'host']]),
    'tx': ((), [['services/tx/build.py', 'host']]),
    'all': (('images', 'dumper', 'restorer', 'firmware', 'host', 'sniffer', 'sigwatch', 'gps', 'elrs', 'esb', 'esb-video', 'droneid', 'spectrum', 'hub'), []),
    'check': ((), [['tools/check_hw_names.py'], ['tools/test_report.py']]),
    'sweep': ((), [['tools/unit_sweep.py']]),
    'bench': ((), [['tools/host_bench.py']]),
    'clean': ((), []),
    'distclean': ((), []),
}
TX_AWARE_TARGETS = {'firmware', 'sdr', 'rootfs'}
# Targets that build only on Linux: elsewhere they are a container's work.
LINUX_ONLY = {'toolchain', 'linux', 'sdr', 'rootfs', 'loader', 'images', 'dumper', 'restorer', 'host',
              'sniffer', 'sigwatch', 'gps', 'elrs', 'esb', 'droneid', 'spectrum', 'hub', 'tx'}
CLEAN = ('platform/build/buildroot', 'platform/build/linux', 'platform/build/loader', 'platform/build/dumper',
         'platform/build/restorer', 'platform/build/mkimage', 'platform/build/bootstrap', 'platform/build/images',
         'platform/build/rootfs-overlay', 'platform/build/logs', 'firmware/build', 'kernel/w1700k_sdr/build',
         'host/stream/build', 'host/spectrum/build', 'host/recv/build', 'host/soapy/build',
         'services/sniffer/build', 'services/sigwatch/build', 'services/gps/build', 'services/elrs/build', 'services/esb/build', 'services/esb-video/build', 'services/droneid/build', 'services/spectrum/build', 'services/hub/build', 'services/tx/build',
         'tools/dsp/build', 'tests/build')
DISTCLEAN = ('platform/build', 'firmware/build', 'kernel/w1700k_sdr/build',
             'host/stream/build', 'host/spectrum/build', 'host/recv/build', 'host/soapy/build',
             'services/sniffer/build', 'services/sigwatch/build', 'services/gps/build', 'services/elrs/build', 'services/esb/build', 'services/esb-video/build', 'services/droneid/build', 'services/spectrum/build', 'services/hub/build', 'services/tx/build',
             'tools/dsp/build', 'tests/build')

# ---- the container ---------------------------------------------------------------------------
DOCKERFILE = ROOT / 'platform/docker/Dockerfile'
IMAGE = 'w1700k-sdr-build'
VOLUME = 'w1700k-sdr-build'
INSIDE_SOURCE, INSIDE_WORK = '/src', '/work'
# What is not source: never copied into the container's tree, never deleted from it.
OUTPUT_DIRS = {'build', '__pycache__', '.git', '.gemini', 'out', 'node_modules', '.angular'}
# What a build leaves that is wanted back in the checkout: (directory, the names in it, or all).
ARTIFACTS = (('platform/build/images', None), ('firmware/build', None), ('tests/build', ('report.html', 'report.json')),
             ('host/stream/build', ('w1700k-stream',)), ('host/spectrum/build', ('w1700k-spectrum',)),
             ('host/recv/build', ('sdr-recv',)), ('host/soapy/build', ('libw1700kSupport.so',)),
             ('services/sniffer/build/host', ('w1700k-sniffd',)), ('services/sniffer/build/unit', ('w1700k-sniffd',)),
             ('services/sigwatch/build/host', ('w1700k-sigwatchd',)), ('services/sigwatch/build/unit', ('w1700k-sigwatchd',)),
             ('services/gps/build/host', ('w1700k-gpsd',)), ('services/gps/build/unit', ('w1700k-gpsd',)),
             ('services/elrs/build/host', ('w1700k-elrsd',)), ('services/elrs/build/unit', ('w1700k-elrsd',)),
             ('services/esb/build/host', ('w1700k-esbd',)), ('services/esb/build/unit', ('w1700k-esbd',)),
             ('services/esb-video/build/host', ('w1700k-esb-videod',)), ('services/esb-video/build/unit', ('w1700k-esb-videod',)),
             ('services/droneid/build/host', ('w1700k-droneidd',)), ('services/droneid/build/unit', ('w1700k-droneidd',)),
             ('services/spectrum/build/host', ('w1700k-specd',)), ('services/spectrum/build/unit', ('w1700k-specd',)),
             ('services/hub/build/host', ('w1700k-hubd', 'w1700k-sdrd')), ('services/hub/build/unit', ('w1700k-hubd', 'w1700k-sdrd')),
             ('services/tx/build/host', ('w1700k-txd',)), ('services/tx/build/unit', ('w1700k-txd',)),
             ('kernel/w1700k_sdr/build', ('w1700k_sdr.ko',)), ('platform/build/logs', None))


class Failed(RuntimeError):
    pass


def order(targets, with_tx=False):
    """`targets` and everything they need, each once, what is needed first."""
    out = []

    def visit(name):
        needs = TARGETS[name][0]
        if name == 'all' and with_tx:
            needs = (*needs, 'tx')
        for needed in needs:
            visit(needed)
        if name not in out:
            out.append(name)
    for target in targets:
        visit(target)
    return out


def run(command, env=None):
    """A build script of this repository, by this interpreter (uv made it; its packages are the
    ones the script block above names)."""
    script, *args = command
    result = subprocess.run([sys.executable, str(ROOT / script), *args], cwd=ROOT, env=env)
    if result.returncode:
        raise Failed(f'{script} {" ".join(args)}'.strip() + f' failed ({result.returncode})')


def remove(paths):
    for path in paths:
        shutil.rmtree(ROOT / path, ignore_errors=True)


def build(targets, env, with_tx=False):
    tx_flag = '--with-tx' if with_tx else '--without-tx'
    for target in order(targets, with_tx=with_tx):
        if target == 'clean':
            remove(CLEAN)
        elif target == 'distclean':
            remove(DISTCLEAN)
        for command in TARGETS[target][1]:
            cmd = [*command, tx_flag] if target in TX_AWARE_TARGETS else command
            run(cmd, env)


# ---- copying between the checkout and the container's tree -----------------------------------

def mirror(source, target, skip=OUTPUT_DIRS):
    """Make `target` hold the files of `source`: copies what differs in size, time, or content,
    removes what is gone; directories named in `skip` are left alone on both sides. Returns how
    many files were copied and removed."""
    source, target = Path(source), Path(target)
    copied = removed = 0
    wanted = set()
    for folder, folders, files in os.walk(source):
        folders[:] = sorted(name for name in folders if name not in skip)
        relative = Path(folder).relative_to(source)
        (target / relative).mkdir(parents=True, exist_ok=True)
        for name in files:
            here, there = Path(folder) / name, target / relative / name
            wanted.add(relative / name)
            if here.is_symlink():
                link = os.readlink(here)
                if not there.is_symlink() or os.readlink(there) != link:
                    there.unlink(missing_ok=True)
                    os.symlink(link, there)
                    copied += 1
                continue
            before, after = here.stat(), there.stat() if there.is_file() and not there.is_symlink() else None
            # times to two seconds: what a FAT or a network share keeps; when size and
            # mtime both match, fall back to content comparison so same-size edits (e.g.
            # changing "16" to "32") cannot be missed in a persistent container volume.
            if (after is None or before.st_size != after.st_size or
                    abs(before.st_mtime - after.st_mtime) > 2 or
                    not filecmp.cmp(here, there, shallow=False)):
                if there.is_symlink():
                    there.unlink()
                shutil.copyfile(here, there)
                os.utime(there, (before.st_atime, before.st_mtime))
                copied += 1
            # which files are programs: as the checkout has it (a Windows checkout, seen
            # through a container's mount, has every file one, which is enough to run them)
            if after is None or (before.st_mode ^ there.stat().st_mode) & 0o777:
                os.chmod(there, before.st_mode & 0o777)
    for folder, folders, files in os.walk(target, topdown=False):
        relative = Path(folder).relative_to(target)
        if any(part in skip for part in relative.parts):
            continue
        for name in files:
            if relative / name not in wanted:
                (Path(folder) / name).unlink()
                removed += 1
        if relative.parts and not (source / relative).is_dir() and not any(Path(folder).iterdir()):
            Path(folder).rmdir()
    return copied, removed


def export(built, checkout, artifacts=ARTIFACTS):
    """Copy what a build left in `built` back into `checkout`, to where a build there leaves
    it. Returns the files copied."""
    built, checkout = Path(built), Path(checkout)
    out = []
    for directory, names in artifacts:
        folder = built / directory
        if not folder.is_dir():
            continue
        for path in sorted(folder.rglob('*') if names is None else (folder / name for name in names)):
            if path.is_file():
                there = checkout / path.relative_to(built)
                there.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(path, there)
                shutil.copymode(path, there)
                out.append(path.relative_to(built))
    return out


# ---- outside: start the container ------------------------------------------------------------

def engine():
    """The container program: W1700K_CONTAINER_ENGINE, else docker, else podman."""
    for name in filter(None, (os.environ.get('W1700K_CONTAINER_ENGINE'), 'docker', 'podman')):
        if shutil.which(name):
            return name
    raise Failed('these targets build on Linux only, and neither docker nor podman is here to give them one: '
                 'install Docker Desktop (or Podman), or run this under WSL')


def image_tag():
    """The image's name: its recipe's hash, so a changed Dockerfile is a new image."""
    return f'{IMAGE}:{hashlib.sha256(DOCKERFILE.read_bytes()).hexdigest()[:12]}'


def container_command(tool, targets, jobs, interactive, posix_user=None, with_tx=False):
    """The command that runs `targets` in the container."""
    command = [tool, 'run', '--rm', '--init', '-v', f'{ROOT}:{INSIDE_SOURCE}', '-v', f'{VOLUME}:{INSIDE_WORK}',
               '-e', f'HOME={INSIDE_WORK}/home']
    if interactive:
        command.append('-t')
    if posix_user is not None:                  # what it writes back is then the user's, not root's
        command += ['--user', posix_user]
    for name in ('JOBS', 'CC', 'CXX', 'CFLAGS', 'CXXFLAGS', 'WARNINGS', 'W1700K_UNIT', 'SOURCE_DATE_EPOCH'):
        if name in os.environ:
            command += ['-e', name]
    command += [image_tag(), 'python3', f'{INSIDE_SOURCE}/build.py', '--inside']
    if jobs:
        command += ['--jobs', str(jobs)]
    if with_tx:
        command.append('--with-tx')
    return command + list(targets)


def volume_exists(tool):
    return subprocess.run([tool, 'volume', 'inspect', VOLUME], capture_output=True).returncode == 0


def in_container(targets, jobs, with_tx=False):
    tool = engine()
    tag = image_tag()
    if subprocess.run([tool, 'image', 'inspect', tag], capture_output=True).returncode:
        print(f'build.py: making the build image {tag} (once per Dockerfile)', flush=True)
        if subprocess.run([tool, 'build', '-t', tag, '-f', str(DOCKERFILE), str(DOCKERFILE.parent)]).returncode:
            raise Failed('the build image could not be made')
    user = f'{os.getuid()}:{os.getgid()}' if hasattr(os, 'getuid') and platform.system() == 'Linux' else None
    command = container_command(tool, targets, jobs, sys.stdout.isatty(), user, with_tx=with_tx)
    if subprocess.run(command).returncode:
        raise Failed('the build in the container failed')


# ---- inside: copy in, build, copy out --------------------------------------------------------

def inside(targets, jobs, with_tx=False):
    """In the container: the checkout (mounted at /src) is copied into the volume, built there
    (a Linux filesystem, with the modes and the letter cases the build needs), and what was
    built is copied back."""
    tree = Path(INSIDE_WORK) / 'src'
    Path(INSIDE_WORK, 'home').mkdir(parents=True, exist_ok=True)
    copied, removed = mirror(INSIDE_SOURCE, tree)
    print(f'build.py: {copied} files into the build tree, {removed} removed', flush=True)
    tx_arg = ['--with-tx'] if with_tx else ['--without-tx']
    command = [sys.executable, str(tree / 'build.py'), '--native', *tx_arg,
               *(['--jobs', str(jobs)] if jobs else []), *targets]
    status = subprocess.run(command, cwd=tree).returncode
    files = export(tree, INSIDE_SOURCE)
    print(f'build.py: {len(files)} built files back into the checkout', flush=True)
    if status:
        raise Failed('the build failed')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('targets', nargs='*', metavar='TARGET', help='what to build (default: all)')
    parser.add_argument('--jobs', '-j', type=int, help='parallel compile jobs (default: JOBS, or all CPUs)')
    parser.add_argument('--list', action='store_true', help='print the targets and what each needs')
    tx_mode = parser.add_mutually_exclusive_group()
    tx_mode.add_argument('--with-tx', action='store_true',
                         help='include the 3-band TX SDR service (services/tx) in sdr, rootfs, images, and all')
    tx_mode.add_argument('--without-tx', action='store_true',
                         help='build the receive-only image without services/tx (default; overrides W1700K_TX=1)')
    where = parser.add_mutually_exclusive_group()
    where.add_argument('--docker', action='store_true', help='run every target in the container')
    where.add_argument('--native', action='store_true', help='run every target here, whatever the system')
    where.add_argument('--inside', action='store_true', help=argparse.SUPPRESS)
    args = parser.parse_args(argv)
    with_tx = True if args.with_tx else (False if args.without_tx else os.environ.get('W1700K_TX') == '1')
    if args.list:
        for name, (needs, _) in TARGETS.items():
            if name == 'all' and with_tx:
                needs = (*needs, 'tx')
            print(f'{name:<10} {" ".join(needs)}')
        return 0
    targets = args.targets or ['all']
    unknown = [target for target in targets if target not in TARGETS]
    if unknown:
        parser.error('unknown target: ' + ', '.join(unknown) + ' (see --list)')
    if args.jobs is not None and args.jobs < 1:
        parser.error('--jobs: at least 1')
    env = dict(os.environ, PYTHONDONTWRITEBYTECODE='1', W1700K_TX='1' if with_tx else '0')
    if args.jobs:
        env['JOBS'] = str(args.jobs)
    try:
        if args.inside:
            inside(targets, args.jobs, with_tx=with_tx)
            return 0
        # Where each target given runs: in the container when asked to, or when this is not
        # Linux and the target or something it needs builds on Linux only.
        elsewhere = not args.native and (args.docker or platform.system() != 'Linux')
        contained = [t for t in targets if elsewhere and (args.docker or set(order([t], with_tx=with_tx)) & LINUX_ONLY)]
        cleaning = [t for t in targets if t in ('clean', 'distclean')]
        if elsewhere and cleaning:
            # the container's tree is build output too
            tool = engine() if args.docker else next(filter(shutil.which, ('docker', 'podman')), None)
            if tool and volume_exists(tool):
                if 'distclean' in cleaning:
                    subprocess.run([tool, 'volume', 'rm', '-f', VOLUME], capture_output=True)
                else:
                    in_container(['clean'], args.jobs, with_tx=with_tx)
            contained = [t for t in contained if t not in cleaning]
        if contained:
            in_container(contained, args.jobs, with_tx=with_tx)
        here = [t for t in targets if t not in contained]
        if here:
            build(here, env, with_tx=with_tx)
    except Failed as failure:
        print(f'build.py: {failure}', file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130
    return 0


if __name__ == '__main__':
    sys.exit(main())
