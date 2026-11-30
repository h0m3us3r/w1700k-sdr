#!/usr/bin/env -S uv run --script
# SPDX-License-Identifier: GPL-2.0-only
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Linux 7.3's r8152 (the first releases with the RTL8159, USB 0bda:815a) built for an older
running kernel, whose own r8152 leaves the adapter to cdc_ncm (MTU 1504, no jumbo frames).

    uv run build.py                 # r8152.ko for the running kernel (needs its linux-headers); not as root
    sudo uv run build.py install    # into /lib/modules/KVER/updates/, which takes precedence over the kernel's own
    sudo uv run build.py uninstall
    uv run build.py clean

KVER=... (or --kver) builds for another installed kernel (repeat after a kernel update).

r8152.c is drivers/net/usb/r8152.c of Linux v7.3, unmodified
(sha256 9d766f203c7fdabe6449e8dd2b9e5dd4fccfa20a62aa5dbf00d64c0c475c5a9f). It asks for
rtl_nic/rtl8159-1.fw (the PHY patch), which linux-firmware does not carry; without it the
driver still binds, and the link is reported to come up at 5 Gbit/s instead of 10.

The module is built by the kernel's own build system (Kbuild, through make) from the Kbuild
file beside this script; this script only says where.
"""
import argparse
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent


def kbuild(kdir, *targets):
    return subprocess.run(['make', '-C', str(kdir), f'M={HERE}', *targets]).returncode


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('step', nargs='?', default='build', choices=('build', 'install', 'uninstall', 'clean'))
    parser.add_argument('--kver', default=os.environ.get('KVER') or platform.release(),
                        help='the kernel to build for (default: the running one)')
    parser.add_argument('--kdir', default=os.environ.get('KDIR'), help="that kernel's build tree")
    args = parser.parse_args(argv)
    kdir = Path(args.kdir or f'/lib/modules/{args.kver}/build')
    dest = Path(f'/lib/modules/{args.kver}/updates/r8152.ko')
    if args.step in ('build', 'clean'):
        return kbuild(kdir, 'modules' if args.step == 'build' else 'clean')
    if args.step == 'install':
        if not (HERE / 'r8152.ko').is_file():
            print('build first: uv run build.py (not as root)', file=sys.stderr)
            return 1
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(HERE / 'r8152.ko', dest)
        dest.chmod(0o644)
    else:
        dest.unlink(missing_ok=True)
    return subprocess.run(['depmod', '-a', args.kver]).returncode


if __name__ == '__main__':
    sys.exit(main())
