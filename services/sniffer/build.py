#!/usr/bin/env -S uv run --script
# SPDX-License-Identifier: MIT
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Build the 802.11 sniffer (w1700k-sniffd, docs/services.md).

    uv run services/sniffer/build.py host     # for this machine: replays recordings (build/host/)
    uv run services/sniffer/build.py unit     # for the unit: static, aarch64 musl (build/unit/)
    uv run services/sniffer/build.py clean

`unit` uses the cross compiler the platform build makes (platform/build/buildroot/host/bin,
`uv run build.py toolchain`), or CROSS_COMPILE=prefix- from the environment. `host` uses CC
(default cc). Both are built with the same options, so what the tests see on a development
machine is what the unit runs. JOBS=N limits parallel compiles.
"""
import argparse
import os
from pathlib import Path
import shutil
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import cbuild                                  # noqa: E402

NAME = 'w1700k-sniffd'
SOURCES = ('main.c', 'sniff.c', 'detect.c', 'ddc.c', 'phy.c', 'ofdm.c', 'dsss.c', 'crc.c', 'capture.c', 'mac_mon.c')
COMMON_SOURCES = ('services/common/src/viterbi.c', 'services/common/src/server.c',
                  'services/common/src/radio.c', 'services/common/src/gps.c')
VENDORED = ('services/common/third_party/kissfft/kiss_fft.c', 'services/common/third_party/minmea/minmea.c')
INCLUDES = ('services/sniffer/src', 'services/common/src', 'services/common/third_party/kissfft',
            'services/common/third_party/minmea', 'include', 'include/uapi', 'firmware')
# -fno-strict-aliasing: sample words are read through other types than they are mapped as.
# -fno-math-errno -fno-trapping-math: allow single-instruction sqrtf/lrintf/floor/fmaxf on ARM64 & x86_64.
CFLAGS = ('-std=gnu11', '-O3', '-Wall', '-Wextra', '-Werror', '-fno-strict-aliasing',
          '-fno-math-errno', '-fno-trapping-math', '-pthread')
# Complex products as written, without the checks for infinities that C asks for (a library call
# per product otherwise): GCC's option, which Clang 18 has too but warns about, and older Clangs
# do not have at all (they are then correct and slower).
CX_LIMITED = (['-fcx-limited-range'], ['-fcx-limited-range', '-Wno-overriding-option'], [])
VENDORED_CFLAGS = ('-O3', '-w')                # KISS FFT and minmea, as released: not held to our warnings
UNIT_CFLAGS = ('-mcpu=cortex-a53',)
CROSS_DEFAULT = ROOT / 'platform/build/buildroot/host/bin/aarch64-buildroot-linux-musl-'


def build(kind):
    """The program for 'host' or 'unit'; returns its path."""
    out = HERE / 'build' / kind
    if kind == 'unit':
        prefix = os.environ.get('CROSS_COMPILE') or str(CROSS_DEFAULT)
        compiler, extra, ldflags = [prefix + 'gcc'], list(UNIT_CFLAGS), ['-static']
        if not cbuild.have(compiler):
            import importlib.util
            zig = shutil.which('zig')
            if zig:
                compiler = [zig, 'cc', '-target', 'aarch64-linux-musl', '-mcpu=cortex_a53']
                extra = []
            elif importlib.util.find_spec('ziglang') is not None:
                compiler = [sys.executable, '-m', 'ziglang', 'cc', '-target', 'aarch64-linux-musl', '-mcpu=cortex_a53']
                extra = []
            else:
                raise cbuild.BuildFailed(f'{compiler[0]} is not there: build the toolchain first (uv run build.py toolchain) '
                                         'or set CROSS_COMPILE')
    else:
        compiler, extra, ldflags = cbuild.tool('CC', 'cc'), [], []
    includes = [f'-I{ROOT / path}' for path in INCLUDES]
    flags = [*CFLAGS, *cbuild.first_accepted(compiler, CX_LIMITED), *extra, *cbuild.words('CFLAGS'), *includes]
    own_sources = [HERE / 'src' / name for name in SOURCES] + [ROOT / path for path in COMMON_SOURCES]
    objects = cbuild.compile_all(compiler, flags, own_sources, out / 'obj')
    objects += cbuild.compile_all(compiler, [*VENDORED_CFLAGS, *extra, *includes], [ROOT / path for path in VENDORED],
                                  out / 'obj')
    cbuild.link(compiler, ['-pthread', *ldflags, *cbuild.words('LDFLAGS')], objects, ['-lm'], out / NAME)
    return out / NAME


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    # (not argparse's `choices`: Python 3.10 holds the empty list of no arguments to them too)
    parser.add_argument('what', nargs='*', metavar='WHAT', help='host (the default), unit, clean')
    args = parser.parse_args(argv)
    for what in args.what:
        if what not in ('host', 'unit', 'clean'):
            parser.error(f'{what}: host, unit or clean')
    try:
        for what in args.what or ['host']:
            if what == 'clean':
                shutil.rmtree(HERE / 'build', ignore_errors=True)
            else:
                print(f'sniffer: {build(what).relative_to(ROOT)}')
    except cbuild.BuildFailed as error:
        print(f'sniffer: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
