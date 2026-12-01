#!/usr/bin/env -S uv run --script
# SPDX-License-Identifier: MIT
# /// script
# requires-python = ">=3.10"
# dependencies = [
#     "paramiko>=3.4",
#     "ziglang>=0.13",
# ]
# ///
"""Reproducible sandbox build, SquashFS repack, and SSH OTA deploy tool for 10.77.0.1.

Eliminates ad-hoc shell one-liners and enforces hard safety checks before any image
can be staged or flashed:
  1. Always passes `-all-root` to `mksquashfs`.
  2. Verifies via `unsquashfs -ll` that 100% of SquashFS entries are `root/root`
     (preventing Dropbear SSH pubkey rejection).
  3. Verifies `root/.ssh/authorized_keys` and `etc/w1700k/network.conf` match the
     unit's provisioned backups byte-for-byte.
  4. Verifies total image size <= 7,618,560 bytes (NAND rootfs UBI volume limit).
  5. Verifies remote SHA-256 after upload, stages cleanly, reboots, and confirms.

Usage:
    uv run tools/sandbox_deploy.py build [spectrum hub ...]
    uv run tools/sandbox_deploy.py pack
    uv run tools/sandbox_deploy.py push [--ip 10.77.0.1] [--key .ssh/id_ed25519]
    uv run tools/sandbox_deploy.py all [spectrum hub ...]   # build + pack + push
"""
import argparse
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time
import paramiko

ROOT = Path(__file__).resolve().parents[1]
ROOTFS_LIMIT = 7_618_560

DEFAULT_SCRATCH = Path(os.environ.get('W1700K_SANDBOX_SCRATCH', '/tmp/w1700k-sandbox-scratch'))

SERVICES = {
    'sniffer':  ('services/sniffer/build.py',  ['services/sniffer/build/unit/w1700k-sniffd']),
    'sigwatch': ('services/sigwatch/build.py', ['services/sigwatch/build/unit/w1700k-sigwatchd']),
    'gps':      ('services/gps/build.py',      ['services/gps/build/unit/w1700k-gpsd']),
    'spectrum': ('services/spectrum/build.py', ['services/spectrum/build/unit/w1700k-specd']),
    'elrs':     ('services/elrs/build.py',     ['services/elrs/build/unit/w1700k-elrsd']),
    'esb':      ('services/esb/build.py',      ['services/esb/build/unit/w1700k-esbd']),
    'droneid':  ('services/droneid/build.py',  ['services/droneid/build/unit/w1700k-droneidd']),
    'hub':      ('services/hub/build.py',      ['services/hub/build/unit/w1700k-hubd',
                                                'services/hub/build/unit/w1700k-sdrd']),
    'tx':       ('services/tx/build.py',       ['services/tx/build/unit/w1700k-txd']),
}

OVERLAY_SCRIPTS = (
    'w1700k-dhcp', 'w1700k-droneid', 'w1700k-efr32', 'w1700k-elrs', 'w1700k-esb',
    'w1700k-esb-video', 'w1700k-gps', 'w1700k-gpsview', 'w1700k-hub', 'w1700k-keyslot',
    'w1700k-network', 'w1700k-sdr', 'w1700k-sigwatch', 'w1700k-sniffer',
    'w1700k-spectrum', 'w1700k-tx',
)

OVERLAY_CONFS = (
    'droneid.conf', 'elrs.conf', 'esb.conf', 'esb-video.conf', 'gpsview.conf',
    'hub.conf', 'sdr.conf', 'sigwatch.conf', 'spectrum.conf', 'tx.conf',
)


def cmd_build(names):
    targets = names or list(SERVICES.keys())
    for name in targets:
        if name not in SERVICES:
            raise SystemExit(f'Unknown service "{name}". Choices: {", ".join(SERVICES)}')
        script, bins = SERVICES[name]
        print(f'==> Building {name} (unit)...')
        env = os.environ.copy()
        env['LDFLAGS'] = (env.get('LDFLAGS', '') + ' -Wl,--gc-sections -s').strip()
        subprocess.check_call([sys.executable, str(ROOT / script), 'unit'], cwd=str(ROOT), env=env)
        for b in bins:
            p = ROOT / b
            print(f'    {p.name}: {p.stat().st_size:,} B')


def cmd_pack(scratch):
    sq = scratch / 'sqtools/mksquashfs'
    unsq = scratch / 'sqtools/unsquashfs'
    unit_dir = scratch / 'rootfs_new_unit'
    prov = scratch / 'provision'
    out = prov / 'rootfs-10.77.0.1.squashfs'

    for req in (sq, unsq, unit_dir, prov / 'authorized_keys', prov / 'network.conf'):
        if not req.exists():
            raise SystemExit(f'Missing required sandbox asset: {req}')

    # Copy all built unit binaries that exist
    for _, (_, bins) in SERVICES.items():
        for b in bins:
            src = ROOT / b
            if src.is_file():
                dst = unit_dir / 'usr/sbin' / src.name
                shutil.copy2(src, dst)
                dst.chmod(0o755)

    # Copy overlay scripts, configs, and inittab (never overwriting unit's network.conf / sniffer.conf / SSH keys)
    ov = ROOT / 'platform/rootfs/overlay'
    for s in OVERLAY_SCRIPTS:
        src = ov / 'usr/sbin' / s
        if src.is_file():
            dst = unit_dir / 'usr/sbin' / s
            shutil.copy2(src, dst)
            dst.chmod(0o755)
    for c in OVERLAY_CONFS:
        src = ov / 'etc/w1700k' / c
        if src.is_file():
            dst = unit_dir / 'etc/w1700k' / c
            shutil.copy2(src, dst)
            dst.chmod(0o644)
    shutil.copy2(ov / 'etc/inittab', unit_dir / 'etc/inittab')

    # Ensure provisioned unit credentials are intact
    for rel, prov_name, mode in (
        ('root/.ssh/authorized_keys', 'authorized_keys', 0o600),
        ('etc/w1700k/network.conf', 'network.conf', 0o644),
    ):
        if (unit_dir / rel).read_bytes() != (prov / prov_name).read_bytes():
            raise SystemExit(f'SAFETY ABORT: {rel} differs from provisioned backup {prov / prov_name}')
        (unit_dir / rel).chmod(mode)
    (unit_dir / 'root/.ssh').chmod(0o700)
    (unit_dir / 'root').chmod(0o700)

    # Pack with mandatory -all-root
    if out.exists():
        out.unlink()
    subprocess.check_call([
        str(sq), str(unit_dir), str(out),
        '-comp', 'zstd', '-b', '131072', '-all-root', '-no-xattrs', '-noappend', '-quiet',
    ])

    data = out.read_bytes()
    sha = hashlib.sha256(data).hexdigest()

    # Hard verification #1: size limit
    if len(data) > ROOTFS_LIMIT:
        raise SystemExit(f'SAFETY ABORT: rootfs {len(data):,} B exceeds {ROOTFS_LIMIT:,} B limit!')

    # Hard verification #2: 100% root/root ownership in SquashFS
    listing = subprocess.check_output([str(unsq), '-ll', str(out)], text=True)
    bad_own = [
        line for line in listing.splitlines()
        if line.startswith(('d', '-', 'l', 'c', 'b')) and ' root/root ' not in line
    ]
    if bad_own:
        raise SystemExit(f'SAFETY ABORT: non-root files in SquashFS: {bad_own[:5]}')

    print(f'PACK OK: {out}')
    print(f'  size:   {len(data):,} / {ROOTFS_LIMIT:,} B ({100.0 * len(data) / ROOTFS_LIMIT:.1f}%, free {ROOTFS_LIMIT - len(data):,} B)')
    print(f'  sha256: {sha}')
    print('  owner:  100% root/root verified')
    return out, sha


def ssh_connect(ip, key_path, timeout=5):
    tmp_key = Path('/tmp/w1700k_key')
    shutil.copy2(key_path, tmp_key)
    tmp_key.chmod(0o600)
    c = paramiko.SSHClient()
    c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
    c.connect(ip, username='root', key_filename=str(tmp_key), timeout=timeout)
    return c


def ssh_run(c, cmd):
    _, o, e = c.exec_command(cmd)
    out = o.read().decode(errors='replace')
    err = e.read().decode(errors='replace')
    rc = o.channel.recv_exit_status()
    return rc, out, err


def cmd_push(scratch, ip, key_path, no_reboot=False):
    img = scratch / 'provision/rootfs-10.77.0.1.squashfs'
    unsq = scratch / 'sqtools/unsquashfs'
    if not img.is_file():
        raise SystemExit(f'Missing {img}; run `pack` first')

    # Re-verify ownership & size even if `push` is invoked standalone
    listing = subprocess.check_output([str(unsq), '-ll', str(img)], text=True)
    bad_own = [
        line for line in listing.splitlines()
        if line.startswith(('d', '-', 'l', 'c', 'b')) and ' root/root ' not in line
    ]
    if bad_own:
        raise SystemExit(f'SAFETY ABORT: refusing to push non-root SquashFS: {bad_own[:5]}')

    data = img.read_bytes()
    if len(data) > ROOTFS_LIMIT:
        raise SystemExit(f'SAFETY ABORT: {len(data):,} B > {ROOTFS_LIMIT:,} B')
    sha = hashlib.sha256(data).hexdigest()

    c = ssh_connect(ip, key_path)
    try:
        rc, st, _ = ssh_run(c, 'system-update status')
        if f'running={sha}' in st and 'staged=\n' in st:
            print(f'Unit {ip} is already running and confirmed on {sha}.')
            return

        # If a previous unconfirmed update is running, confirm it before staging over it
        if 'staged=' in st:
            for line in st.splitlines():
                if line.startswith('staged=') and line != 'staged=':
                    print('Confirming currently running update before staging next...')
                    rc_c, out_c, err_c = ssh_run(c, 'system-update confirm')
                    if rc_c != 0:
                        raise SystemExit(f'confirm failed: {out_c}{err_c}')

        print(f'Uploading {len(data):,} B to {ip}:/work/system-update.squashfs ...')
        ch = c.get_transport().open_session()
        ch.exec_command('mkdir -p /work && cat > /work/system-update.squashfs && sha256sum /work/system-update.squashfs')
        mv = memoryview(data)
        for off in range(0, len(data), 65536):
            ch.sendall(mv[off:off + 65536])
        ch.shutdown_write()
        out = ch.recv(4096).decode(errors='replace')
        rc = ch.recv_exit_status()
        ch.close()
        if rc != 0 or sha not in out:
            raise SystemExit(f'Upload checksum mismatch (rc={rc}): {out}')

        print('Staging with --no-rollback ...')
        rc, out, err = ssh_run(
            c,
            f'system-update stage --no-rollback /work/system-update.squashfs {sha} '
            '&& rm -f /work/system-update.squashfs',
        )
        if rc != 0:
            raise SystemExit(f'Stage failed (rc={rc}):\n{out}{err}')
        print(out.strip())

        if no_reboot:
            print('Staged (skipping reboot due to --no-reboot).')
            return

        print('Rebooting unit and waiting for SSH reconnect...')
        c.exec_command('sync && (sleep 1; reboot) >/dev/null 2>&1 </dev/null &')
    finally:
        c.close()

    time.sleep(20)
    for attempt in range(25):
        try:
            c2 = ssh_connect(ip, key_path, timeout=4)
            try:
                rc, st, _ = ssh_run(c2, 'system-update status')
                if f'running={sha}' in st:
                    rc_c, out_c, err_c = ssh_run(c2, 'system-update confirm && system-update status')
                    if rc_c != 0:
                        raise SystemExit(f'Post-reboot confirm failed: {out_c}{err_c}')
                    print(f'DEPLOYED & CONFIRMED: {ip} running {sha}')
                    return
                print(f'  waiting (attempt {attempt + 1}): running hash not yet updated')
            finally:
                c2.close()
        except Exception as e:
            print(f'  waiting for reboot (attempt {attempt + 1}): {e}')
        time.sleep(3)
    raise SystemExit('Timed out waiting for unit to come back after reboot')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--scratch', type=Path, default=DEFAULT_SCRATCH)
    p.add_argument('--ip', default='10.77.0.1')
    p.add_argument('--key', type=Path, default=ROOT / '.ssh/id_ed25519')
    sub = p.add_subparsers(dest='cmd', required=True)

    pb = sub.add_parser('build', help='Cross-compile unit services')
    pb.add_argument('services', nargs='*')

    sub.add_parser('pack', help='Repack and verify -all-root SquashFS')

    pp = sub.add_parser('push', help='Upload, stage, reboot, and confirm over SSH')
    pp.add_argument('--no-reboot', action='store_true')

    pa = sub.add_parser('all', help='Build, pack, and push in one guarded flow')
    pa.add_argument('services', nargs='*')
    pa.add_argument('--no-reboot', action='store_true')

    args = p.parse_args()
    if args.cmd == 'build':
        cmd_build(args.services)
    elif args.cmd == 'pack':
        cmd_pack(args.scratch)
    elif args.cmd == 'push':
        cmd_push(args.scratch, args.ip, args.key, no_reboot=args.no_reboot)
    elif args.cmd == 'all':
        cmd_build(args.services)
        cmd_pack(args.scratch)
        cmd_push(args.scratch, args.ip, args.key, no_reboot=args.no_reboot)


if __name__ == '__main__':
    main()
