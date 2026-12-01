#!/usr/bin/env -S uv run --script
# SPDX-License-Identifier: MIT
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Build the ESB 2.4 GHz Video Transmitter Monitor daemon (w1700k-esb-videod).

    uv run services/esb-video/build.py host     # for this machine (build/host/)
    uv run services/esb-video/build.py unit     # for the unit: static linux/arm64 (build/unit/)
    uv run services/esb-video/build.py clean

Compiles the Go HTTP/MJPEG/SSE server with the pre-built Angular SPA embedded from
services/esb-video/cmd/esb-monitor/static/ (pure Go stdlib, CGO_ENABLED=0).
When `upx` is available, `unit` binaries are LZMA-compressed so the SquashFS rootfs
fits comfortably inside the unit's staged OTA update margin.
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
NAME = 'w1700k-esb-videod'


def _newest_input_mtime():
    newest = (HERE / 'go.mod').stat().st_mtime
    for pat in ('*.go', 'cmd/esb-monitor/static/**/*'):
        for p in HERE.rglob(pat) if '**' not in pat else HERE.glob(pat):
            if p.is_file() and 'build' not in p.relative_to(HERE).parts:
                mt = p.stat().st_mtime
                if mt > newest:
                    newest = mt
    return newest


def build(kind):
    """Build w1700k-esb-videod for 'host' or 'unit'; returns its path."""
    out_dir = HERE / 'build' / kind
    out_dir.mkdir(parents=True, exist_ok=True)
    out = out_dir / NAME
    if out.is_file() and out.stat().st_mtime >= _newest_input_mtime():
        return out
    go = shutil.which('go')
    if not go:
        raise RuntimeError('go toolchain not found in PATH')
    env = dict(os.environ)
    env['CGO_ENABLED'] = '0'
    if kind == 'unit':
        env['GOOS'] = 'linux'
        env['GOARCH'] = 'arm64'
    cmd = [go, 'build', '-trimpath', '-ldflags=-s -w', '-o', str(out), './cmd/esb-monitor']
    res = subprocess.run(cmd, cwd=HERE, env=env)
    if res.returncode != 0:
        raise RuntimeError(f'go build ({kind}) failed with status {res.returncode}')
    if kind == 'unit':
        upx = shutil.which('upx')
        if upx:
            subprocess.run([upx, '--best', '--lzma', '-q', str(out)], check=False)
    return out


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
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
                print(f'esb-video: {build(what).relative_to(ROOT)}')
    except RuntimeError as error:
        print(f'esb-video: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
