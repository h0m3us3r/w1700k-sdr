#!/usr/bin/env -S uv run --script
# SPDX-License-Identifier: MIT
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Build what is compiled against the unit's kernel and for the unit: the w1700k_sdr module and
the static unit-side programs.

    uv run platform/linux/sdr.py              # module + clients
    uv run platform/linux/sdr.py module       # kernel/w1700k_sdr/build/w1700k_sdr.ko
    uv run platform/linux/sdr.py clients      # kernel/w1700k_sdr/build/<program>

The kernel itself is built by build.py beside this file. KDIR is a configured, built kernel
tree (default: platform/build/linux); CROSS_COMPILE the cross toolchain's prefix (default: the
one Buildroot built, falling back to `zig cc` / `ziglang` when absent). The module is the
kernel's own build system at work (Kbuild, through make); everything else is compiled from here.
"""
import argparse
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import cbuild                                  # noqa: E402

SDR = ROOT / 'kernel/w1700k_sdr'
HOST_BIN = ROOT / 'platform/build/buildroot/host/bin'
# source (kernel/w1700k_sdr/<name>.c): the program it becomes
SDR_CLIENTS = {'probe': 'mt7996-probe', 'download': 'mt7996-download', 'stream': 'mt7996-stream',
               'ctl': 'mt7996-ctl', 'ledd': 'w1700k-led'}
# Built the same way, but not clients of the driver: the reset button's service, the GPS
# receiver's power line, the low-power radio's reset line, and the link that hands either's
# serial port to a host.
UNIT_PROGRAMS = {'keyd': 'w1700k-key', 'gps': 'w1700k-gps-line', 'efr32': 'w1700k-efr32-line',
                 'port_link': 'w1700k-port-link'}
CFLAGS = ('-std=c11', '-O2', '-Wall', '-Wextra', '-Werror')


def cross():
    return os.environ.get('CROSS_COMPILE') or str(HOST_BIN / 'aarch64-buildroot-linux-musl-')


def environment():
    env = dict(os.environ)
    env['PATH'] = str(HOST_BIN) + os.pathsep + env.get('PATH', '')
    return env


def module():
    kdir = os.environ.get('KDIR') or str(ROOT / 'platform/build/linux')
    (SDR / 'build').mkdir(parents=True, exist_ok=True)
    command = ['make', '-C', kdir, 'ARCH=arm64', f'CROSS_COMPILE={cross()}', f'M={SDR}', f'MO={SDR / "build"}',
               f'-j{cbuild.jobs()}', 'modules']
    if subprocess.run(command, env=environment()).returncode:
        raise cbuild.BuildFailed('the module did not build')
    return SDR / 'build/w1700k_sdr.ko'


def clients():
    compiler = [cross() + 'gcc']
    if not cbuild.have(compiler):
        zig = shutil.which('zig')
        if zig:
            compiler = [zig, 'cc', '-target', 'aarch64-linux-musl', '-mcpu=cortex_a53']
        elif importlib.util.find_spec('ziglang') is not None:
            compiler = [sys.executable, '-m', 'ziglang', 'cc', '-target', 'aarch64-linux-musl', '-mcpu=cortex_a53']
        else:
            raise cbuild.BuildFailed(f'{compiler[0]} is not there: build the toolchain first (uv run build.py toolchain) '
                                     'or set CROSS_COMPILE')
    flags = [*CFLAGS, f'-I{ROOT / "include/uapi"}', f'-I{ROOT / "include"}']
    built = []
    for source, name in {**SDR_CLIENTS, **UNIT_PROGRAMS}.items():
        cbuild.program(compiler, flags, [SDR / f'{source}.c'], SDR / 'build' / name, libs=['-lpthread', '-lm'],
                       ldflags=['-static'], objdir=SDR / 'build/obj')
        built.append(SDR / 'build' / name)
    return built


def sniffer():
    env = environment()
    env['CROSS_COMPILE'] = cross()
    if subprocess.run([sys.executable, str(ROOT / 'services/sniffer/build.py'), 'unit'], env=env).returncode:
        raise cbuild.BuildFailed('the sniffer did not build')
    return ROOT / 'services/sniffer/build/unit/w1700k-sniffd'


def hub():
    env = environment()
    env['CROSS_COMPILE'] = cross()
    if subprocess.run([sys.executable, str(ROOT / 'services/hub/build.py'), 'unit'], env=env).returncode:
        raise cbuild.BuildFailed('the hub did not build')
    return [ROOT / 'services/hub/build/unit/w1700k-hubd', ROOT / 'services/hub/build/unit/w1700k-sdrd']


def sigwatch():
    env = environment()
    env['CROSS_COMPILE'] = cross()
    if subprocess.run([sys.executable, str(ROOT / 'services/sigwatch/build.py'), 'unit'], env=env).returncode:
        raise cbuild.BuildFailed('the sigwatch service did not build')
    return ROOT / 'services/sigwatch/build/unit/w1700k-sigwatchd'


def gps():
    env = environment()
    env['CROSS_COMPILE'] = cross()
    if subprocess.run([sys.executable, str(ROOT / 'services/gps/build.py'), 'unit'], env=env).returncode:
        raise cbuild.BuildFailed('the gps service did not build')
    return ROOT / 'services/gps/build/unit/w1700k-gpsd'


def elrs():
    env = environment()
    env['CROSS_COMPILE'] = cross()
    if subprocess.run([sys.executable, str(ROOT / 'services/elrs/build.py'), 'unit'], env=env).returncode:
        raise cbuild.BuildFailed('the elrs sniffer did not build')
    return ROOT / 'services/elrs/build/unit/w1700k-elrsd'


def esb():
    env = environment()
    env['CROSS_COMPILE'] = cross()
    if subprocess.run([sys.executable, str(ROOT / 'services/esb/build.py'), 'unit'], env=env).returncode:
        raise cbuild.BuildFailed('the esb sniffer did not build')
    return ROOT / 'services/esb/build/unit/w1700k-esbd'


def esb_video():
    if subprocess.run([sys.executable, str(ROOT / 'services/esb-video/build.py'), 'unit']).returncode:
        raise cbuild.BuildFailed('the esb-video monitor did not build')
    return ROOT / 'services/esb-video/build/unit/w1700k-esb-videod'


def droneid():
    env = environment()
    env['CROSS_COMPILE'] = cross()
    if subprocess.run([sys.executable, str(ROOT / 'services/droneid/build.py'), 'unit'], env=env).returncode:
        raise cbuild.BuildFailed('the droneid tracker did not build')
    return ROOT / 'services/droneid/build/unit/w1700k-droneidd'


def spectrum():
    env = environment()
    env['CROSS_COMPILE'] = cross()
    if subprocess.run([sys.executable, str(ROOT / 'services/spectrum/build.py'), 'unit'], env=env).returncode:
        raise cbuild.BuildFailed('the spectrum analyzer did not build')
    return ROOT / 'services/spectrum/build/unit/w1700k-specd'


def tx():
    env = environment()
    env['CROSS_COMPILE'] = cross()
    if subprocess.run([sys.executable, str(ROOT / 'services/tx/build.py'), 'unit'], env=env).returncode:
        raise cbuild.BuildFailed('the TX SDR service did not build')
    return ROOT / 'services/tx/build/unit/w1700k-txd'


RX_STEPS = {'module': module, 'clients': clients, 'sniffer': sniffer, 'sigwatch': sigwatch, 'gps': gps, 'elrs': elrs, 'esb': esb, 'esb-video': esb_video, 'droneid': droneid, 'spectrum': spectrum, 'hub': hub}
TX_STEPS = {'tx': tx}
STEPS = {**RX_STEPS, **TX_STEPS}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('steps', nargs='*', metavar='STEP', help=', '.join(STEPS) + ' (default: RX-only; add --with-tx for tx)')
    tx_mode = parser.add_mutually_exclusive_group()
    tx_mode.add_argument('--with-tx', action='store_true', help='include the TX SDR service (services/tx) in default steps')
    tx_mode.add_argument('--without-tx', action='store_true', help='exclude the TX SDR service from default steps (default)')
    args = parser.parse_args(argv)
    unknown = [step for step in args.steps if step not in STEPS]
    if unknown:
        parser.error('unknown step: ' + ', '.join(unknown))
    with_tx = True if args.with_tx else (False if args.without_tx else os.environ.get('W1700K_TX') == '1')
    default_steps = list(STEPS) if with_tx else list(RX_STEPS)
    try:
        for step in args.steps or default_steps:
            STEPS[step]()
    except cbuild.BuildFailed as error:
        print(f'platform/linux/sdr.py: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
