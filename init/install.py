#!/usr/bin/env -S uv run --script
# SPDX-License-Identifier: MIT
# /// script
# requires-python = ">=3.10"
# dependencies = [
#     "pyserial>=3.5",
# ]
# ///
"""Cross-platform installer for W1700K / XR1710G (Linux, macOS, Windows).

    uv run init/install.py                   # back up stock NAND and install SDR system
    uv run init/install.py --list-ports      # list detected serial adapters
    uv run init/install.py --uart COM4       # Windows (or --uart /dev/cu.usbserial-* on macOS)
    uv run init/install.py --backup-only     # back up stock NAND without writing anything

Connect the unit's 3.3 V serial console (115200 8N1) and cable its `lan3` port to a host
interface configured with 192.168.1.10/24, then run this script and power the unit on when
asked. On macOS and Windows it defaults to `--uart auto` and `--stock-transport serial`
(no root, port 69, or firewall redirect needed); rootfs provisioning uses local
squashfs-tools when available and falls back to Docker/Podman otherwise.

See docs/quickstart.md and docs/platform-and-firmware.md.
"""
import argparse
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from initkit import config, install, nand, session    # noqa: E402
from initkit.console import StepFailed                # noqa: E402
from initkit.provision import ProvisionError          # noqa: E402


def main(argv=None):
    settings = config.load()
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    config.add_arguments(parser, settings)
    parser.add_argument('--expect-serial', metavar='SERIAL',
                        help='stop before writing anything unless the unit has this serial')
    parser.add_argument('--authorized-key', metavar='FILE',
                        default=settings['authorized_key'],
                        help='SSH public key for root logins (default: ~/.ssh/id_ed25519.pub, '
                             'id_ecdsa.pub or id_rsa.pub)')
    parser.add_argument('--no-login-key', action='store_true',
                        help='build no login key into the root: the unit takes its key from its '
                             'reset button alone (init/key)')
    parser.add_argument('--import-host-key', metavar='FILE',
                        help='use this SSH host key for the unit instead of making one '
                             '(OpenSSH or Dropbear Ed25519 private key)')
    parser.add_argument('--backup-only', action='store_true',
                        help='stop after the backup; nothing is written to the unit')
    parser.add_argument('--force', action='store_true',
                        help='install even though stock already boots our loader')
    parser.add_argument(nand.UNTESTED_FLAG, dest='accept_untested', action='store_true',
                        help='install on a NAND part this project has never run on a unit '
                             '(the W25N04LV), at the risk of corrupting it')
    parser.add_argument('--enable-ble', action='store_true',
                        help='opt-in: persist EFR32MG21 BLE/Zigbee on (--keep) and reboot so /dev/ttyS1 is active')
    parser.add_argument('--enable-gps', action='store_true',
                        help='opt-in: persist AG3352Q GNSS on (--keep) and reboot so /dev/ttyS2 is active')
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
    try:
        return install.run(session.settings_from(args), args.expect_serial,
                           args.authorized_key, args.import_host_key, args.force,
                           args.backup_only, args.accept_untested,
                           no_login_key=args.no_login_key,
                           enable_ble=args.enable_ble, enable_gps=args.enable_gps)
    except (StepFailed, ProvisionError, RuntimeError) as error:
        sys.exit(f'install: {error}')
    except KeyboardInterrupt:
        sys.exit('install: interrupted')


if __name__ == '__main__':
    sys.exit(main())
