#!/usr/bin/env -S uv run --script
# SPDX-License-Identifier: MIT
# /// script
# requires-python = ">=3.10"
# dependencies = [
#     "pyserial>=3.5",
# ]
# ///
"""Cross-platform updater for an installed W1700K / XR1710G (Linux, macOS, Windows).

    uv run init/flash.py --rootfs --ssh --device-ip 10.77.0.1  # fast rootfs update over eth1
    uv run init/flash.py --rootfs --ssh --no-rollback          # omit rootfs.old backup (W25N04LV)
    uv run init/flash.py --rootfs --ssh                        # over lan3 (192.168.1.1)
    uv run init/flash.py --ssh                                 # loader + rootfs in one reboot
    uv run init/flash.py --bundle FILE --device-ip 10.77.0.1   # from w1700k-update.tar
    uv run init/flash.py --system                              # kernel FIT + rootfs over serial
    uv run init/flash.py --loader                              # first-stage U-Boot over serial
    uv run init/flash.py --recovery                            # boot recovery from RAM
    uv run init/flash.py --detect-only                         # report console state

Run `uv run build.py sdr rootfs images` (or `uv run build.py [--with-tx]`) first. See docs/platform-and-firmware.md.
"""
import argparse
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from initkit import config, remote, session, update   # noqa: E402
from initkit.console import StepFailed                # noqa: E402
from initkit.provision import ProvisionError          # noqa: E402


def main(argv=None):
    settings = config.load()
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    config.add_arguments(parser, settings)
    parser.add_argument('--system', action='store_true', help='the FIT and the root')
    parser.add_argument('--fit', action='store_true', help='the system FIT')
    parser.add_argument('--rootfs', action='store_true', help="the unit's root")
    parser.add_argument('--loader', action='store_true', help='our U-Boot')
    parser.add_argument('--durable', action='store_true',
                        help='erase durable storage (its contents are lost)')
    parser.add_argument('--recovery', action='store_true',
                        help='boot the recovery system from RAM instead of writing')
    parser.add_argument('--detect-only', action='store_true',
                        help='report the console state and exit')
    parser.add_argument('--ssh', action='store_true',
                        help="with --rootfs or --loader: over the network alone; the unit's "
                             'loader does the writing at its next boot')
    parser.add_argument('--bundle', metavar='FILE', type=Path,
                        help='over the network alone: the loader and the root from this update '
                             'archive (w1700k-update.tar), with one reboot')
    parser.add_argument('--no-boot', action='store_true',
                        help='stay at the loader prompt afterwards')
    parser.add_argument('--unit', metavar='SERIAL',
                        help='the unit whose keys go into the root (default: the only '
                             'known unit)')
    parser.add_argument('--authorized-key', metavar='FILE',
                        default=settings['authorized_key'],
                        help='SSH public key for root logins')
    parser.add_argument('--no-login-key', action='store_true',
                        help='build no login key into the root: the unit takes its key from its '
                             'reset button alone (init/key)')
    parser.add_argument('--no-rollback', action='store_true',
                        help='with --ssh or --bundle: stage rootfs.new without keeping a rootfs.old '
                             'rollback copy in durable storage (needed on W25N04LV 256 KiB-block NAND)')
    args = parser.parse_args(argv)
    if args.list_ports:
        ports = session.available_ports()
        if not ports:
            print('no serial ports detected')
        else:
            for dev, desc, is_usb in ports:
                tag = ' [USB]' if is_usb else ''
                print(f'{dev}\t{desc}{tag}')
        return 0
    targets = (args.system, args.fit, args.rootfs, args.loader, args.durable)
    if args.bundle and (args.ssh or args.recovery or args.detect_only or args.no_boot or any(targets)):
        parser.error('--bundle is an update by itself: the loader and the root from the archive, over ssh')
    if args.ssh and not any(targets):       # the loader and the root, together
        args.rootfs = args.loader = True
    if args.recovery and any(targets):
        parser.error('--recovery writes nothing; it cannot be combined with an update')
    targets = (args.system, args.fit, args.rootfs, args.loader, args.durable)
    if not (args.detect_only or args.recovery or args.bundle or any(targets)):
        parser.error('say what to update: --system, --fit, --rootfs, --loader or --durable')
    if args.ssh and (not (args.rootfs or args.loader) or args.system or args.fit or args.durable
                     or args.detect_only or args.no_boot):
        parser.error('--ssh updates the root or the loader: use it with --rootfs, --loader or both')
    if args.no_rollback and not (args.bundle or (args.ssh and args.rootfs)):
        parser.error('--no-rollback applies only to network rootfs updates (--rootfs --ssh, --ssh, or --bundle)')
    settings = session.settings_from(args)
    try:
        if args.detect_only:
            return update.detect(settings)
        if args.bundle or (args.ssh and args.loader and args.rootfs):
            return remote.run_joint(settings, args.unit, authorized_key=args.authorized_key,
                                    bundle_path=args.bundle, no_login_key=args.no_login_key,
                                    no_rollback=args.no_rollback)
        if args.ssh and args.loader:
            return remote.run_loader(settings, args.unit, authorized_key=args.authorized_key)
        if args.ssh:
            return remote.run(settings, args.unit, authorized_key=args.authorized_key,
                              no_login_key=args.no_login_key, no_rollback=args.no_rollback)
        return update.run(settings, args.unit, fit=args.fit or args.system,
                          rootfs=args.rootfs or args.system, durable=args.durable,
                          loader=args.loader, recovery=args.recovery,
                          boot=not args.no_boot, authorized_key=args.authorized_key,
                          no_login_key=args.no_login_key)
    except (StepFailed, ProvisionError, RuntimeError) as error:
        sys.exit(f'flash: {error}')
    except KeyboardInterrupt:
        sys.exit('flash: interrupted')


if __name__ == '__main__':
    sys.exit(main())
