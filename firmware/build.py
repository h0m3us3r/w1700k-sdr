#!/usr/bin/env -S uv run --script
# SPDX-License-Identifier: MIT
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Build our MT7996 firmware set into one directory, with firmware.json describing it.

    python3 build.py [--out build]

Containers, in download order: our ROM patch (only our hooks, rom_patch/patch.py), our WM (the
radio code, the stream producer), our DSP image (spectrum occupancy) and our WA (the stream
packer), own.py. No MediaTek byte.

The compiler is clang 17 or newer, with its RISC-V target: the firmware is built for
rv32ima_zicsr, a name older ones refuse.
"""
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import own                                     # noqa: E402
import toolchain                               # noqa: E402
from rom_patch import patch                    # noqa: E402

SCHEMA = 4
# What the firmware is compiled for (stream/blob.py CFLAGS, own.py DSP_CFLAGS). clang names the
# CSR and fence instructions as extensions of their own since 17; before that it takes these
# strings for an architecture it does not know.
ARCHITECTURES = (('rv32ima_zicsr', 'ilp32'), ('rv32imaf_zicsr_zifencei', 'ilp32f'))


def check_clang():
    """Say what is wrong with a clang that cannot build the firmware, before it fails on the
    first file with a message that does not."""
    import tempfile
    tools = toolchain.find_tools(('clang',))
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp, 'probe.c')
        obj = Path(tmp, 'probe.o')
        src.write_text('int _probe(void) { return 0; }\n')
        for march, mabi in ARCHITECTURES:
            flags = toolchain.adapt_cflags(['--target=riscv32', f'-march={march}', f'-mabi={mabi}'], tools['zig'])
            probe = subprocess.run([*tools['clang'], *flags, '-c', str(src), '-o', str(obj)],
                                   capture_output=True, text=True)
            if probe.returncode:
                version = subprocess.run([*tools['clang'], '--version'], capture_output=True, text=True).stdout.splitlines()[:1]
                raise SystemExit(f'firmware/build.py: the firmware needs clang 17 or newer, with its RISC-V target, and '
                                 f'{" ".join(tools["clang"])} ({"".join(version) or "which does not say its version"}) '
                                 f'does not compile for {march}:\n{probe.stderr.strip()}')


def _entry(role, name, data, flags=()):
    return {'role': role, 'file': name, 'size': len(data), 'sha256': hashlib.sha256(data).hexdigest(),
            'flags': list(flags)}


def build(out, with_tx=False):
    # The ROM the set is for: the host loads it onto no other (rom_patch/patch.py).
    manifest = {'schema': SCHEMA, 'rom': {'base': patch.ROM_BASE, 'size': patch.ROM_BYTES, 'sha256': list(patch.ROM_SHA256)},
                'containers': []}
    for role, name, data, flags in [('patch', 'w1700k_rom_patch.bin', patch.build_own(), ())] + own.build(with_tx=with_tx):
        (out / name).write_bytes(data)
        manifest['containers'].append(_entry(role, name, data, flags))
    (out / 'firmware.json').write_text(json.dumps(manifest, indent=2) + '\n')
    return manifest


def main(argv=None):
    import os
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--out', type=Path, default=HERE / 'build')
    tx_mode = ap.add_mutually_exclusive_group()
    tx_mode.add_argument('--with-tx', action='store_true',
                         help='include co-resident DSP TX engine, WM MEM_DMA/RX0 bridge, and guarded loopback ops')
    tx_mode.add_argument('--without-tx', action='store_true',
                         help='build strictly receive-only firmware (default)')
    args = ap.parse_args(argv)
    with_tx = True if args.with_tx else (False if args.without_tx else os.environ.get('W1700K_TX') == '1')
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    for stale in out.glob('*.bin'):
        stale.unlink()
    check_clang()
    manifest = build(out, with_tx=with_tx)
    for entry in manifest['containers']:
        print(f"{entry['file']:<24} {entry['size']:>8}  {entry['sha256']}")
    return 0


if __name__ == '__main__':
    sys.exit(main())
