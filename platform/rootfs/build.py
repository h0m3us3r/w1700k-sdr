#!/usr/bin/env -S uv run --script
# SPDX-License-Identifier: MIT
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Build the cross toolchain and the unit's root filesystem with Buildroot.

    uv run platform/rootfs/build.py toolchain   # configure Buildroot, build toolchain and packages
    uv run platform/rootfs/build.py image       # add the driver and clients, build rootfs.squashfs

Buildroot is only the cross-build tool: the unit runs musl, BusyBox init,
Dropbear and the SDR programs from a read-only SquashFS. `toolchain` also builds
the host tools the kernel and U-Boot builds use (bison, flex, mtd-utils).
`image` stages the overlay with the kernel module and the clients built by
`platform/linux/sdr.py`, then lets Buildroot repack the image.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

UNIT = Path(__file__).resolve().parent
sys.path.insert(0, str(UNIT.parent))
from buildlib import (BUILD, BUILDROOT_OUT, DOWNLOADS, HOST_BIN, LOGS, PLATFORM, ROOT,
                      ROOTFS_IMAGE, REPRODUCIBLE_ENV, BuildError, kconfig, main_guard,
                      require, run, write_if_changed)
import fetch
import partitions

OVERLAY = BUILD / 'rootfs-overlay'
DEFCONFIG = BUILDROOT_OUT / 'w1700k_defconfig'
MODULE = ROOT / 'kernel/w1700k_sdr/build/w1700k_sdr.ko'
CLIENT_DIR = ROOT / 'kernel/w1700k_sdr/build'
CLIENTS = ('mt7996-probe', 'mt7996-download', 'mt7996-stream', 'mt7996-ctl', 'w1700k-led',
           'w1700k-key', 'w1700k-gps-line', 'w1700k-efr32-line', 'w1700k-port-link')
LICENSE = ROOT / 'kernel/w1700k_sdr/LICENSE.mt76'
SNIFFER = ROOT / 'services/sniffer/build/unit/w1700k-sniffd'
SIGWATCH = ROOT / 'services/sigwatch/build/unit/w1700k-sigwatchd'
GPS = ROOT / 'services/gps/build/unit/w1700k-gpsd'
ELRS = ROOT / 'services/elrs/build/unit/w1700k-elrsd'
ESB = ROOT / 'services/esb/build/unit/w1700k-esbd'
ESB_VIDEO = ROOT / 'services/esb-video/build/unit/w1700k-esb-videod'
DRONEID = ROOT / 'services/droneid/build/unit/w1700k-droneidd'
SPECTRUM = ROOT / 'services/spectrum/build/unit/w1700k-specd'
HUB = ROOT / 'services/hub/build/unit/w1700k-hubd'
SDRD = ROOT / 'services/hub/build/unit/w1700k-sdrd'
TX = ROOT / 'services/tx/build/unit/w1700k-txd'
# Overlay files and inittab line included only when building the --with-tx path.
TX_OVERLAY_FILES = {'usr/sbin/w1700k-tx', 'etc/w1700k/tx.conf'}
TX_INITTAB_LINE = '::respawn:/usr/sbin/w1700k-tx run'
SNIFFER_LICENSES = {'kissfft/COPYING': ROOT / 'services/common/third_party/kissfft/COPYING',
                    'minmea/LICENSE.MIT': ROOT / 'services/common/third_party/minmea/LICENSE.MIT',
                    'minmea/LICENSE.grants': ROOT / 'services/common/third_party/minmea/LICENSE.grants'}
FIRMWARE = ROOT / 'firmware/build'
FIRMWARE_DIR = 'usr/share/w1700k/firmware'
FIRMWARE_SCHEMA = 4
FIRMWARE_ROLES = ('patch', 'wm', 'dsp', 'wa')
# Overlay files that are programs; everything else is data. The modes are said here and not
# read from the checkout: a checkout on a filesystem without them (Windows) builds the same root.
EXECUTABLE_DIRS = ('usr/sbin/', 'etc/init.d/')
# Host tools that the kernel and U-Boot builds take from Buildroot.
HOST_PACKAGES = ('host-bison', 'host-flex')
REQUIRED = ('BR2_aarch64=y', 'BR2_REPRODUCIBLE=y', 'BR2_TOOLCHAIN_BUILDROOT_MUSL=y',
            'BR2_INIT_BUSYBOX=y', 'BR2_TARGET_ROOTFS_SQUASHFS=y',
            'BR2_TARGET_ROOTFS_SQUASHFS4_ZSTD=y', 'BR2_PACKAGE_DROPBEAR=y',
            'BR2_PACKAGE_HOST_MTD=y')
LOG = LOGS / 'rootfs.log'


def install_shim():
    """A directory holding a GNU `install`, for hosts whose default is uutils.

    Buildroot rejects the uutils implementation; this selects GNU coreutils for
    the Buildroot build only, without touching system alternatives.
    """
    for name in ('gnuinstall', 'ginstall', 'install'):
        found = shutil.which(name)
        if found and 'GNU coreutils' in subprocess.run(
                [found, '--version'], capture_output=True, text=True).stdout:
            break
    else:
        raise BuildError('Buildroot needs GNU coreutils `install` '
                         '(install, ginstall or gnuinstall)')
    shim = BUILD / 'host-shim'
    shim.mkdir(parents=True, exist_ok=True)
    link = shim / 'install'
    if link.is_symlink() or link.exists():
        link.unlink()
    link.symlink_to(Path(found).resolve())
    return shim


def buildroot_make(*targets):
    env = os.environ.copy()
    env.update(REPRODUCIBLE_ENV)
    env['PATH'] = str(install_shim()) + os.pathsep + env['PATH']
    # Buildroot refuses to run with these set in the environment.
    for name in ('PERL_MM_OPT', 'CROSS_COMPILE', 'ARCH'):
        env.pop(name, None)
    run(['make', '-C', BUILDROOT_OUT, *targets], env=env, log=LOG)


def fw_env_config():
    """/etc/fw_env.config, derived from the loader's environment location.

    A file that disagrees with U-Boot would corrupt the redundant pair, so it is
    generated from the loader defconfig rather than maintained beside it.
    """
    config = kconfig(PLATFORM / 'loader/an7581_w1700k_sdr_defconfig')
    require(config.get('CONFIG_ENV_IS_IN_UBI') == 'y' and
            config.get('CONFIG_ENV_REDUNDANT') == 'y',
            'the loader environment is not a redundant UBI pair')
    size = int(config['CONFIG_ENV_SIZE'], 0)
    primary = config['CONFIG_ENV_UBI_VOLUME'].strip('"')
    secondary = config['CONFIG_ENV_UBI_VOLUME_REDUND'].strip('"')
    return ('# Generated from the loader defconfig; must match U-Boot.\n'
            '# <device> <offset> <size>\n'
            f'/dev/ubi0:{primary} 0x0 {size:#x}\n'
            f'/dev/ubi0:{secondary} 0x0 {size:#x}\n')


def overlay_mode(name):
    """The mode of the overlay file `name` (a path relative to the overlay, with slashes)."""
    return 0o755 if name.startswith(EXECUTABLE_DIRS) else 0o644


def firmware_files(directory=FIRMWARE):
    """The radio's firmware set as the unit keeps it, {path in the root: (bytes, mode)}: the
    containers, firmware.json, and `manifest`, the same in a form a shell reads. Every container
    is held to firmware.json here, and again on the unit before it is downloaded."""
    directory = Path(directory)
    try:
        described = json.loads((directory / 'firmware.json').read_text())
    except (OSError, ValueError) as error:
        raise BuildError(f'{directory}/firmware.json: {error}; run uv run build.py firmware')
    require(isinstance(described, dict) and described.get('schema') == FIRMWARE_SCHEMA,
            f'firmware.json is not schema {FIRMWARE_SCHEMA}; run uv run build.py firmware')
    rom, containers = described.get('rom'), described.get('containers')
    require(isinstance(rom, dict) and isinstance(rom.get('base'), int) and isinstance(rom.get('size'), int)
            and rom['size'] > 0 and rom['size'] % 4096 == 0 and isinstance(rom.get('sha256'), list) and rom['sha256']
            and all(isinstance(d, str) and re.fullmatch(r'[0-9a-f]{64}', d) for d in rom['sha256']),
            'firmware.json: malformed rom')
    require(isinstance(containers, list) and [c.get('role') for c in containers] == list(FIRMWARE_ROLES),
            'firmware.json: containers must be ' + ', '.join(FIRMWARE_ROLES) + ' in that order')
    files, lines = {}, []
    for entry in containers:
        name, flags = entry.get('file'), entry.get('flags', [])
        # the manifest is read by a shell: nothing in it may be more than a word
        require(isinstance(name, str) and re.fullmatch(r'[A-Za-z0-9_][A-Za-z0-9_.-]*', name) and isinstance(flags, list)
                and all(isinstance(flag, str) and re.fullmatch(r'--[a-z][a-z-]*', flag) for flag in flags),
                f'firmware.json: malformed entry for {entry.get("role")}')
        try:
            data = (directory / name).read_bytes()
        except OSError as error:
            raise BuildError(f'{error}; run uv run build.py firmware')
        require(len(data) == entry.get('size') and hashlib.sha256(data).hexdigest() == entry.get('sha256'),
                f'{directory / name} does not match firmware.json; run uv run build.py firmware')
        files[f'{FIRMWARE_DIR}/{name}'] = (data, 0o644)
        lines.append(' '.join([entry['role'], name, entry['sha256'], *flags]))
    manifest = ('# Generated from firmware.json by platform/rootfs/build.py.\n'
                f'SCHEMA={described["schema"]}\n'
                f'ROM_BASE={rom["base"]:#010x}\n'
                f'ROM_SIZE={rom["size"]}\n'
                f"ROM_SHA256='{' '.join(rom['sha256'])}'\n"
                "IMAGES='" + '\n'.join(lines) + "'\n")
    files[f'{FIRMWARE_DIR}/manifest'] = (manifest.encode(), 0o644)
    files[f'{FIRMWARE_DIR}/firmware.json'] = ((directory / 'firmware.json').read_bytes(), 0o644)
    return files


def overlay_files(with_sdr, with_tx=False):
    """Every overlay file as {relative path: (bytes, mode)}."""
    files = {}
    templates = UNIT / 'overlay'
    for path in sorted(templates.rglob('*')):
        if path.is_file():
            name = path.relative_to(templates).as_posix()
            if not with_tx and name in TX_OVERLAY_FILES:
                continue
            data = path.read_bytes()
            if not with_tx and name == 'etc/inittab':
                lines = [line for line in data.decode().splitlines(keepends=True)
                         if line.strip() != TX_INITTAB_LINE]
                data = ''.join(lines).encode()
            files[name] = (data, overlay_mode(name))
    files['etc/fw_env.config'] = (fw_env_config().encode(), 0o644)
    if with_sdr:
        needed = [MODULE, *(CLIENT_DIR / name for name in CLIENTS), SNIFFER, SIGWATCH, GPS, ELRS, ESB, ESB_VIDEO, DRONEID, SPECTRUM, HUB, SDRD]
        if with_tx:
            needed.append(TX)
        missing = [path for path in needed if not path.is_file()]
        hint = '; run uv run platform/linux/sdr.py' + (' --with-tx' if with_tx else '')
        require(not missing, 'missing ' + ', '.join(str(p.relative_to(ROOT)) for p in missing) + hint)
        files['lib/modules/w1700k_sdr.ko'] = (MODULE.read_bytes(), 0o644)
        for name in CLIENTS:
            files[f'usr/sbin/{name}'] = ((CLIENT_DIR / name).read_bytes(), 0o755)
        files['usr/share/licenses/w1700k_sdr/LICENSE.mt76'] = (LICENSE.read_bytes(), 0o644)
        files[f'usr/sbin/{SNIFFER.name}'] = (SNIFFER.read_bytes(), 0o755)
        files[f'usr/sbin/{SIGWATCH.name}'] = (SIGWATCH.read_bytes(), 0o755)
        files[f'usr/sbin/{GPS.name}'] = (GPS.read_bytes(), 0o755)
        files[f'usr/sbin/{ELRS.name}'] = (ELRS.read_bytes(), 0o755)
        files[f'usr/sbin/{ESB.name}'] = (ESB.read_bytes(), 0o755)
        files[f'usr/sbin/{ESB_VIDEO.name}'] = (ESB_VIDEO.read_bytes(), 0o755)
        files[f'usr/sbin/{DRONEID.name}'] = (DRONEID.read_bytes(), 0o755)
        files[f'usr/sbin/{SPECTRUM.name}'] = (SPECTRUM.read_bytes(), 0o755)
        files[f'usr/sbin/{HUB.name}'] = (HUB.read_bytes(), 0o755)
        files[f'usr/sbin/{SDRD.name}'] = (SDRD.read_bytes(), 0o755)
        if with_tx:
            files[f'usr/sbin/{TX.name}'] = (TX.read_bytes(), 0o755)
        for name, path in SNIFFER_LICENSES.items():
            files[f'usr/share/licenses/{name}'] = (path.read_bytes(), 0o644)
        files.update(firmware_files())
    return files


def stage_overlay(files):
    """Replace the staged overlay, and drop from target/ what the old one installed.

    Buildroot copies the overlay into target/ but never removes a file an earlier
    overlay put there, so a file dropped from the overlay would otherwise stay in
    every later image.
    """
    previous = ({str(p.relative_to(OVERLAY)) for p in OVERLAY.rglob('*') if p.is_file()}
                if OVERLAY.is_dir() else set())
    if OVERLAY.exists():
        shutil.rmtree(OVERLAY)
    for name, (data, mode) in files.items():
        target = OVERLAY / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
        target.chmod(mode)
    for name in sorted(previous - set(files)):
        stale = BUILDROOT_OUT / 'target' / name
        if stale.is_file() or stale.is_symlink():
            stale.unlink()


def configure():
    """Generate the Buildroot defconfig and apply it when it changed."""
    source = fetch.buildroot()
    seed = (UNIT / 'config.seed').read_text()
    seed += (f'BR2_ROOTFS_OVERLAY="{OVERLAY}"\n'
             f'BR2_PACKAGE_BUSYBOX_CONFIG_FRAGMENT_FILES="{UNIT / "busybox.fragment"}"\n'
             f'BR2_DL_DIR="{DOWNLOADS / "buildroot"}"\n')
    changed = write_if_changed(DEFCONFIG, seed)
    if changed or not (BUILDROOT_OUT / '.config').is_file():
        run(['make', '-C', source, f'O={BUILDROOT_OUT}', f'BR2_DEFCONFIG={DEFCONFIG}',
             'defconfig'], log=LOG)
    config = (BUILDROOT_OUT / '.config').read_text().splitlines()
    dropped = [line for line in REQUIRED if line not in config]
    require(not dropped, 'Buildroot dropped required options: ' + ', '.join(dropped))


def check_image():
    data = ROOTFS_IMAGE.read_bytes()
    require(data[:4] == b'hsqs', f'{ROOTFS_IMAGE} is not a SquashFS image')
    require(struct.unpack_from('<I', data, 12)[0] == 131072 and
            struct.unpack_from('<H', data, 20)[0] == 6,
            'the root is not a 128 KiB-block zstd SquashFS')
    require(len(data) <= partitions.ROOTFS_VOLUME_BYTES,
            f'the root is {len(data)} bytes, over the {partitions.ROOTFS_VOLUME_BYTES}-byte '
            'rootfs volume')
    return len(data)


def current(path, *parts):
    """True when the marker file `path` records the digest of exactly these inputs."""
    return path.is_file() and path.read_text() == digest(*parts)


def digest(*parts):
    hasher = hashlib.sha256()
    for part in parts:
        hasher.update(part if isinstance(part, bytes) else part.encode())
        hasher.update(b'\0')
    return hasher.hexdigest()


def toolchain():
    configure()
    inputs = (DEFCONFIG.read_text(), (UNIT / 'busybox.fragment').read_text())
    marker = BUILDROOT_OUT / '.w1700k-toolchain'
    if current(marker, *inputs) and (HOST_BIN / 'bison').is_file():
        print('rootfs: toolchain is current')
        return
    if not OVERLAY.is_dir():
        stage_overlay(overlay_files(with_sdr=False))
    buildroot_make()
    buildroot_make(*HOST_PACKAGES)
    marker.write_text(digest(*inputs))
    print(f'rootfs: toolchain and packages built in {BUILDROOT_OUT}')


def image(with_tx=False):
    configure()
    files = overlay_files(with_sdr=True, with_tx=with_tx)
    inputs = [DEFCONFIG.read_text()] + [name.encode() + mode.to_bytes(2, 'little') + data
                                        for name, (data, mode) in sorted(files.items())]
    marker = BUILDROOT_OUT / '.w1700k-image'
    if not (current(marker, *inputs) and ROOTFS_IMAGE.is_file()):
        stage_overlay(files)
        buildroot_make()
        marker.write_text(digest(*inputs))
    size = check_image()
    variant = 'with TX' if with_tx else 'RX-only (no TX)'
    print(f'rootfs: {ROOTFS_IMAGE} ({size} bytes, {variant})')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('step', choices=('toolchain', 'image'))
    tx_mode = parser.add_mutually_exclusive_group()
    tx_mode.add_argument('--with-tx', action='store_true',
                         help='include w1700k-txd, w1700k-tx, tx.conf, and its inittab entry')
    tx_mode.add_argument('--without-tx', action='store_true',
                         help='omit TX files from the rootfs (default RX-only path)')
    args = parser.parse_args(argv)
    os.umask(0o022)
    with_tx = True if args.with_tx else (False if args.without_tx else os.environ.get('W1700K_TX') == '1')
    if args.step == 'toolchain':
        toolchain()
    else:
        image(with_tx=with_tx)
    return 0


if __name__ == '__main__':
    main_guard(main)
