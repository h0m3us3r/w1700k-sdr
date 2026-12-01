#!/usr/bin/env -S uv run --script
# SPDX-License-Identifier: MIT
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Live-unit hardware probe for MT7996 silicon offload experiments (docs/wifi-silicon-offload.md).

Runs register-safe probes strictly through our WM control mailbox (W1700K_SDR_CTL) — never via
direct host BAR reads of 0x820c0000..0x830fffff (which hard-lock the host, see include/hw/mt7996/mac.h).

Subcommands:
  profile5   Approach #1: inspect UMAC SYSRAM pool partition (ROM patch evidence block at
             0x0090a000), PLE/PSE/PP/MLO state, per-band LMAC/PHY mode words, and live ICAP0
             ring advance (read-only; safe beside a running stream).
  subband    Approach #2: test zero-PLL-retune digital primary-20 MHz subband switching on a
             band by updating ONLY PHY_BN_MODE_PRI[23:20], TMAC_TFCR0_PRIM20M_CH[19:16],
             PHY_WFCOMM_0080_CH[7:4], and RMAC_CHFREQ[7:0], measuring WM cycle latency, PLL
             lock invariance, and ICAP0 ring continuity. Always restores original registers.
  sx1        Bonus MT7976 split-LO experiment: inspect die 0 banks k=0..4 (SX0, SX1, LO_SRC,
             LO_EN). With --probe-write, tests waking SX1 at k=4 and routing WF2-3 without
             setting LO_SRC_5G_PATH (bit 24), then restores all registers.

Use --dry-run on any subcommand to inspect the exact register plan without connecting to a unit.
"""
import argparse
import json
import shutil
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'host'))

from w1700k import config as wcfg  # noqa: E402
from w1700k import rf, wm          # noqa: E402
from w1700k.unit import Unit       # noqa: E402

# --- Verified hardware register addresses (include/hw/mt7996/*.h & include/hw/adie/mt7976.h) ---

# ROM patch SYSRAM layout evidence page (firmware/rom_patch/patch.py)
PATCH_STATUS_PAGE = 0x0090A000
PATCH_STATUS_MAGIC = 0x4B4F4F48  # 'HOOK'

# UMAC PLE / PSE / PP / MLO (WM-only! include/hw/mt7996/mac.h)
PLE_PG_HIF_GROUP = 0x820C000C
PLE_QUEUE_EMPTY = 0x820C0360
PLE_LOG_0 = 0x820C03B8
PSE_QUEUE_EMPTY_MASK = 0x820C80B4
PSE_PG_HIF0_GROUP = 0x820C8110
PP_TXP_CFG = 0x820CC000
PP_CSO_CTRL = 0x820CC040
MLO_SCR0 = 0x820D1000

# Per-band LMAC (WM-only! include/hw/mt7996/mac.h)
def lmac_base(band):
    return 0x830E0000 if band == 2 else (0x820F0000 if band == 1 else 0x820E0000)


def tmac_tcr0(band):
    return lmac_base(band) + 0x4000


def tmac_tfcr0(band):
    return lmac_base(band) + 0x40E8


def rmac_chfreq(band):
    return lmac_base(band) + 0x5090


def rmac_smps_ctrl(band):
    return lmac_base(band) + 0x5638


def rate_bwcr(band):
    return lmac_base(band) + 0xE008


# Per-band PHY (WM-only! include/hw/mt7996/phy.h)
def phy_bn_mode(band):
    return 0x83081000 + (band << 20)


def phy_wfcomm_0080(band):
    return 0x830A0080 + (band << 20)


# ICAP0 control/status (include/hw/mt7996/icap.h)
ICAP0_CR0 = 0x80023090
ICAP0_CR2 = 0x80023098
ICAP0_CR3 = 0x8002309C
ICAP0_CR8 = 0x800230B0
ICAP0_CR9 = 0x800230B4
ICAP0_CR10 = 0x800230B8

# Bitfield masks
BN_MODE_RF_MASK = 0x30000000       # [29:28]
BN_MODE_CODE_MASK = 0x0F000000     # [27:24] BW class (0=20, 1=40, 2=80, 3=160, 4=320)
BN_MODE_PRI_MASK = 0x00F00000      # [23:20] primary 20 MHz subband index
TMAC_TFCR0_PRI_MASK = 0x000F0000   # [19:16] PRIM20M_CH
WFCOMM_0080_CH_MASK = 0x000000F0   # [7:4]   2.4 GHz primary channel
RMAC_CHFREQ_MASK = 0x000000FF      # [7:0]   control channel number

# MT7976 A-die registers (die 0, include/hw/adie/mt7976.h)
MT7976_LO_SRC = 0x002
MT7976_LO_EN = 0x021
MT7976_LO_SRC2 = 0x022
MT7976_SX0_FRAC = 0xA4A
MT7976_SX0_INT = 0xA4B
MT7976_SX1_FRAC = 0xAEA
MT7976_SX1_INT = 0xAEB
MT7976_SX_LOCK_STS = 0xCA4
MT7976_LO_SRC_SX0 = 0x02200000
MT7976_LO_SRC_5G_BIT = 1 << 24


class _ParamikoProc:
    """Minimal Popen-compatible wrapper over a Paramiko exec channel for rf.CtlSession."""

    def __init__(self, channel):
        self._ch = channel
        self.stdin = channel.makefile_stdin('w')
        self.stdout = channel.makefile('r')

    def poll(self):
        return self._ch.recv_exit_status() if self._ch.exit_status_ready() else None

    def wait(self, timeout=10):
        deadline = time.monotonic() + timeout
        while not self._ch.exit_status_ready() and time.monotonic() < deadline:
            time.sleep(0.01)
        return self.poll()

    def kill(self):
        self._ch.close()


class _ParamikoUnit:
    """Drop-in Unit shim when the OpenSSH `ssh` CLI binary is absent (uses paramiko)."""

    def __init__(self, unit_cfg, key_path=None):
        import paramiko
        self._bin_dir = unit_cfg.bin_dir
        self._ssh = paramiko.SSHClient()
        self._ssh.set_missing_host_key_policy(paramiko.AutoAddPolicy())
        kf = str(key_path) if key_path else unit_cfg.ssh_key
        if not kf and (ROOT / '.ssh' / 'id_ed25519').exists():
            kf = str(ROOT / '.ssh' / 'id_ed25519')
        self._ssh.connect(unit_cfg.host, username=unit_cfg.user, key_filename=kf, timeout=5)

    def tool(self, name):
        return f'{self._bin_dir.rstrip("/")}/{name}'

    def popen(self, command):
        ch = self._ssh.get_transport().open_session()
        ch.exec_command(command)
        return _ParamikoProc(ch)

    def close(self):
        self._ssh.close()


def open_wm(args):
    cfg = wcfg.load(args.config) if args.config else wcfg.load()
    unit_cfg = cfg.unit
    if args.host:
        from dataclasses import replace
        unit_cfg = replace(unit_cfg, host=args.host)
    if args.user:
        from dataclasses import replace
        unit_cfg = replace(unit_cfg, user=args.user)
    if args.key:
        from dataclasses import replace
        unit_cfg = replace(unit_cfg, ssh_key=str(args.key))
    use_paramiko = (shutil.which('ssh') is None)
    unit = _ParamikoUnit(unit_cfg, args.key) if use_paramiko else Unit(unit_cfg)
    w = wm.Wm(unit)
    st = w.status()
    if st['magic'] != wm.MAGIC or st['state'] != wm.STATE_RUNNING:
        w.close()
        unit.close()
        raise SystemExit(
            f'Our WM is not running on {unit_cfg.host} (magic={st["magic"]:#010x} state={st["state"]}). '
            'Start a radio session or run `w1700k load` first.'
        )
    if w.locked() and getattr(args, 'unlock', False):
        w.unlock()
    return unit, w


def fmt_hex(val):
    return 'FAULT' if val is None else f'{val:#010x}'


# --- Subcommand 1: Approach #1 Profile 5 & Hybrid Coexistence Probe ---

def cmd_profile5(args):
    addrs = [
        ('patch_magic', PATCH_STATUS_PAGE + 0x00),
        ('patch_w1', PATCH_STATUS_PAGE + 0x04),
        ('patch_w2', PATCH_STATUS_PAGE + 0x08),
        ('patch_w3', PATCH_STATUS_PAGE + 0x0C),
        ('ple_pg_hif_group', PLE_PG_HIF_GROUP),
        ('ple_queue_empty', PLE_QUEUE_EMPTY),
        ('ple_log_0', PLE_LOG_0),
        ('pse_queue_empty_mask', PSE_QUEUE_EMPTY_MASK),
        ('pse_pg_hif0_group', PSE_PG_HIF0_GROUP),
        ('pp_txp_cfg', PP_TXP_CFG),
        ('pp_cso_ctrl', PP_CSO_CTRL),
        ('mlo_scr0', MLO_SCR0),
        ('icap0_cr0', ICAP0_CR0),
        ('icap0_cr2', ICAP0_CR2),
        ('icap0_cr3', ICAP0_CR3),
        ('icap0_cr8', ICAP0_CR8),
        ('icap0_cr9_t0', ICAP0_CR9),
        ('icap0_cr10', ICAP0_CR10),
    ]
    for b in range(3):
        addrs += [
            (f'b{b}_bn_mode', phy_bn_mode(b)),
            (f'b{b}_wfcomm_0080', phy_wfcomm_0080(b)),
            (f'b{b}_tmac_tfcr0', tmac_tfcr0(b)),
            (f'b{b}_rmac_chfreq', rmac_chfreq(b)),
            (f'b{b}_rmac_smps', rmac_smps_ctrl(b)),
            (f'b{b}_rate_bwcr', rate_bwcr(b)),
        ]

    if args.dry_run:
        plan = {'command': 'profile5', 'mode': 'read-only via WM mailbox',
                'reads': [{name: f'{addr:#010x}'} for name, addr in addrs]}
        print(json.dumps(plan, indent=2))
        return 0

    unit, w = open_wm(args)
    try:
        vals = w.read([a for _, a in addrs])
        time.sleep(0.05)
        cr9_t1 = w.read([ICAP0_CR9])[0]
        locked = w.locked()
    finally:
        w.close()
        unit.close()

    res = dict(zip([n for n, _ in addrs], vals))
    res['icap0_cr9_t1'] = cr9_t1
    res['wm_locked'] = locked

    if args.json:
        print(json.dumps({k: (fmt_hex(v) if isinstance(v, int) and not isinstance(v, bool) else v)
                          for k, v in res.items()}, indent=2))
        return 0

    print('=== Approach #1: UMAC Pool & Hybrid Band 0/1/2 Probe (WM read-only) ===')
    print(f'WM guard: {"LOCKED" if locked else "UNLOCKED (raw_access)"}')
    pm = res['patch_magic']
    print(f'ROM patch layout evidence @ {PATCH_STATUS_PAGE:#010x}: '
          f'magic={fmt_hex(pm)} ({"OK" if pm == PATCH_STATUS_MAGIC else "absent"}) '
          f'w1={fmt_hex(res["patch_w1"])} w2={fmt_hex(res["patch_w2"])} w3={fmt_hex(res["patch_w3"])}')
    print(f'UMAC PLE: PG_HIF_GROUP={fmt_hex(res["ple_pg_hif_group"])} '
          f'QUEUE_EMPTY={fmt_hex(res["ple_queue_empty"])} LOG_0={fmt_hex(res["ple_log_0"])}')
    print(f'UMAC PSE: PG_HIF0_GROUP={fmt_hex(res["pse_pg_hif0_group"])} '
          f'QUEUE_EMPTY_MASK={fmt_hex(res["pse_queue_empty_mask"])}')
    print(f'UMAC PP:  TXP_CFG={fmt_hex(res["pp_txp_cfg"])} CSO_CTRL={fmt_hex(res["pp_cso_ctrl"])}')
    print(f'MLO SCR0: {fmt_hex(res["mlo_scr0"])}')
    cr0 = res['icap0_cr0'] or 0
    ring_en = bool(cr0 & 0x2003 == 0x2003)
    cr9_delta = None
    if res['icap0_cr9_t0'] is not None and cr9_t1 is not None:
        cr9_delta = (cr9_t1 - res['icap0_cr9_t0']) & 0x3FFFF
    print(f'ICAP0:    CR0={fmt_hex(res["icap0_cr0"])} (ring_active={ring_en}) '
          f'CR2={fmt_hex(res["icap0_cr2"])} CR3={fmt_hex(res["icap0_cr3"])} '
          f'CR8={fmt_hex(res["icap0_cr8"])} CR10={fmt_hex(res["icap0_cr10"])}')
    print(f'          CR9 t0={fmt_hex(res["icap0_cr9_t0"])} -> t1(+50ms)={fmt_hex(cr9_t1)} '
          f'(delta_units={cr9_delta})')
    print('Per-band PHY/LMAC state:')
    for b in range(3):
        bm = res[f'b{b}_bn_mode']
        bw_code = ((bm >> 24) & 0xF) if bm is not None else -1
        pri = ((bm >> 20) & 0xF) if bm is not None else -1
        rf_id = ((bm >> 28) & 0x3) if bm is not None else -1
        ch = (res[f'b{b}_rmac_chfreq'] & 0xFF) if res[f'b{b}_rmac_chfreq'] is not None else -1
        print(f'  Band {b}: BN_MODE={fmt_hex(bm)} (rf={rf_id}, bw_code={bw_code}, pri={pri}) '
              f'WFCOMM_0080={fmt_hex(res[f"b{b}_wfcomm_0080"])} '
              f'TFCR0={fmt_hex(res[f"b{b}_tmac_tfcr0"])} '
              f'RMAC_CHFREQ={ch} ({fmt_hex(res[f"b{b}_rmac_chfreq"])}) '
              f'SMPS={fmt_hex(res[f"b{b}_rmac_smps"])} '
              f'BWCR={fmt_hex(res[f"b{b}_rate_bwcr"])}')
    return 0


# --- Subcommand 2: Approach #2 Digital Primary-20 Subband Switching Probe ---

def subband_channels(band, bw):
    """Representative (pri_index, control_channel) tuples inside one fixed LO."""
    if band == 0:
        # LO = 2442 MHz (center of 2.4 GHz ISM):
        # BW40 covers ~2422..2462 (20 MHz subbands around ch 5 / ch 9)
        # BW80 covers ~2402..2482 (4 x 20 MHz subbands around ch 1 / 5 / 9 / 13)
        if bw == 40:
            return [(0, 5), (1, 9)]
        return [(0, 1), (1, 5), (2, 9), (3, 13)]
    if bw == 40:
        return [(0, 36), (1, 40)]
    return [(0, 36), (1, 40), (2, 44), (3, 48)]


def cmd_subband(args):
    band = args.band
    bw = args.bw
    steps = subband_channels(band, bw)

    addr_bn = phy_bn_mode(band)
    addr_tfcr0 = tmac_tfcr0(band)
    addr_wfc = phy_wfcomm_0080(band)
    addr_chf = rmac_chfreq(band)

    if args.dry_run:
        plan = {
            'command': 'subband',
            'band': band,
            'bw_mhz': bw,
            'note': 'Writes ONLY digital primary-20 selectors with ZERO A-die / PLL writes; restores saved words.',
            'registers': {
                'PHY_BN_MODE': f'{addr_bn:#010x} (field PRI [23:20])',
                'TMAC_TFCR0': f'{addr_tfcr0:#010x} (field PRIM20M_CH [19:16])',
                'PHY_WFCOMM_0080': f'{addr_wfc:#010x} (field CH [7:4], band 0 only)',
                'RMAC_CHFREQ': f'{addr_chf:#010x} (field CH [7:0])',
            },
            'steps': [{'pri': p, 'ch': c} for p, c in steps],
        }
        print(json.dumps(plan, indent=2))
        return 0

    unit, w = open_wm(args)
    try:
        if w.locked():
            raise SystemExit(
                'WM guard is LOCKED. Enable `"raw_access": true` in ~/.config/w1700k/config.json '
                '(or run `w1700k load` with raw_access) to test digital subband register writes.'
            )

        saved_bn, saved_tfcr0, saved_wfc, saved_chf, cr9_start = w.read(
            [addr_bn, addr_tfcr0, addr_wfc, addr_chf, ICAP0_CR9]
        )
        if any(v is None for v in (saved_bn, saved_tfcr0, saved_wfc, saved_chf)):
            raise SystemExit('One or more target PHY/LMAC registers faulted on read; aborting.')

        synth_before = rf.synth_health(w.session)
        results = []

        try:
            for cyc in range(args.cycles):
                for pri, ch in steps:
                    ops = [
                        rf.rmw32(addr_bn, BN_MODE_PRI_MASK, (pri << 20) & BN_MODE_PRI_MASK),
                        rf.rmw32(addr_tfcr0, TMAC_TFCR0_PRI_MASK, (pri << 16) & TMAC_TFCR0_PRI_MASK),
                        rf.rmw32(addr_chf, RMAC_CHFREQ_MASK, ch & RMAC_CHFREQ_MASK),
                    ]
                    if band == 0:
                        ops.append(rf.rmw32(addr_wfc, WFCOMM_0080_CH_MASK, (ch << 4) & WFCOMM_0080_CH_MASK))
                    ops += [
                        rf.r32(addr_bn),
                        rf.r32(addr_tfcr0),
                        rf.r32(addr_chf),
                        rf.r32(ICAP0_CR9),
                    ]
                    out = w.run(ops)
                    wm_cycles = w.session.cycles
                    wm_us = wm_cycles / (rf.CORE_HZ / 1e6)
                    rb_bn, rb_tfcr0, rb_chf, rb_cr9 = out[-4:]
                    time.sleep(args.dwell_ms / 1000.0)
                    cr9_after = w.read([ICAP0_CR9])[0]
                    synth_now = rf.synth_health(w.session)[band]
                    results.append({
                        'cycle': cyc,
                        'pri': pri,
                        'ch': ch,
                        'wm_cycles': wm_cycles,
                        'wm_switch_us': round(wm_us, 2),
                        'rb_pri_bn': (rb_bn >> 20) & 0xF,
                        'rb_pri_tfcr0': (rb_tfcr0 >> 16) & 0xF,
                        'rb_chfreq': rb_chf & 0xFF,
                        'synth_flag': synth_now[0],
                        'synth_vtune': synth_now[1],
                        'icap0_cr9_before': rb_cr9,
                        'icap0_cr9_after': cr9_after,
                        'icap0_advancing': (rb_cr9 != cr9_after),
                    })
        finally:
            restore_ops = [
                rf.w32(addr_bn, saved_bn),
                rf.w32(addr_tfcr0, saved_tfcr0),
                rf.w32(addr_chf, saved_chf),
            ]
            if band == 0:
                restore_ops.append(rf.w32(addr_wfc, saved_wfc))
            w.run(restore_ops)
    finally:
        w.close()
        unit.close()

    report = {
        'band': band,
        'bw_mhz': bw,
        'saved': {
            'PHY_BN_MODE': fmt_hex(saved_bn),
            'TMAC_TFCR0': fmt_hex(saved_tfcr0),
            'PHY_WFCOMM_0080': fmt_hex(saved_wfc),
            'RMAC_CHFREQ': fmt_hex(saved_chf),
        },
        'synth_before': {'flag': synth_before[band][0], 'vtune': synth_before[band][1]},
        'results': results,
    }
    if args.json:
        print(json.dumps(report, indent=2))
        return 0

    print(f'=== Approach #2: Zero-PLL-Retune Digital Subband Switch (Band {band}, BW{bw}) ===')
    print(f'Saved: BN_MODE={fmt_hex(saved_bn)} TFCR0={fmt_hex(saved_tfcr0)} '
          f'WFCOMM_0080={fmt_hex(saved_wfc)} CHFREQ={fmt_hex(saved_chf)}')
    print(f'PLL before: flag={synth_before[band][0]} (0=locked) vtune={synth_before[band][1]}')
    for r in results:
        ok_rb = (r['rb_pri_bn'] == r['pri'] and r['rb_pri_tfcr0'] == r['pri'] and r['rb_chfreq'] == r['ch'])
        print(f'  cyc={r["cycle"]} pri={r["pri"]} ch={r["ch"]:2d}  '
              f'switch={r["wm_switch_us"]:6.2f} us ({r["wm_cycles"]} cyc)  '
              f'readback={"OK" if ok_rb else "MISMATCH"}  '
              f'pll_flag={r["synth_flag"]} vtune={r["synth_vtune"]}  '
              f'icap0_advancing={r["icap0_advancing"]}')
    print('Original PHY/LMAC registers restored.')
    return 0


# --- Subcommand 3: Bonus MT7976 SX1 Dual-LO Probe ---

def cmd_sx1(args):
    # Die 0 (MT7976), banks k=0..4
    regs = []
    for k in range(5):
        regs += [(k, MT7976_LO_SRC), (k, MT7976_LO_EN), (k, MT7976_LO_SRC2)]
    regs += [
        (0, MT7976_SX0_INT), (0, MT7976_SX0_FRAC), (0, MT7976_SX_LOCK_STS),
        (4, MT7976_SX1_INT), (4, MT7976_SX1_FRAC), (4, MT7976_SX_LOCK_STS),
    ]

    if args.dry_run:
        plan = {
            'command': 'sx1',
            'probe_write': bool(args.probe_write),
            'die': 0,
            'reads': [f'die0 k={k} reg={r:#05x}' for k, r in regs],
            'note': 'By default read-only. --probe-write tests k=4 LO_EN[31:28]=0xf and '
                    'k=2,3 LO_SRC=0x02300000 (bit 24 clear) then restores original values.',
        }
        print(json.dumps(plan, indent=2))
        return 0

    unit, w = open_wm(args)
    try:
        before = w.read_rf(regs)
        snapshot = {f'k{k}_{r:03x}': v for (k, r), v in zip(regs, before)}
        probe_out = None
        if args.probe_write:
            if w.locked():
                raise SystemExit('WM guard is LOCKED; `"raw_access": true` is required for --probe-write.')
            orig_k4_en = snapshot['k4_021']
            orig_k2_src = snapshot['k2_002']
            orig_k3_src = snapshot['k3_002']
            try:
                # Test waking k=4 SX1 bank and checking LO_SRC without setting BIT(24) (5G path)
                test_src = 0x02300000  # SEL low nibble 3 (SX1) while keeping BIT(24)=0 (2.4 GHz RF path)
                w.run([
                    rf.armw(rf.reg(0, 4, MT7976_LO_EN), 0xF0000000, 0xF0000000),
                    rf.delay(50),
                    rf.aw(rf.reg(0, 2, MT7976_LO_SRC), test_src),
                    rf.aw(rf.reg(0, 3, MT7976_LO_SRC), test_src),
                ])
                after = w.read_rf([
                    (4, MT7976_LO_EN), (4, MT7976_SX1_INT), (4, MT7976_SX1_FRAC), (4, MT7976_SX_LOCK_STS),
                    (2, MT7976_LO_SRC), (3, MT7976_LO_SRC),
                ])
                probe_out = {
                    'k4_021_after': fmt_hex(after[0]),
                    'k4_aeb_after': fmt_hex(after[1]),
                    'k4_aea_after': fmt_hex(after[2]),
                    'k4_ca4_after': fmt_hex(after[3]),
                    'k2_002_after': fmt_hex(after[4]),
                    'k3_002_after': fmt_hex(after[5]),
                }
            finally:
                w.run([
                    rf.aw(rf.reg(0, 2, MT7976_LO_SRC), orig_k2_src),
                    rf.aw(rf.reg(0, 3, MT7976_LO_SRC), orig_k3_src),
                    rf.aw(rf.reg(0, 4, MT7976_LO_EN), orig_k4_en),
                ])
    finally:
        w.close()
        unit.close()

    out = {
        'snapshot': {k: fmt_hex(v) for k, v in snapshot.items()},
        'probe_write': probe_out,
    }
    if args.json:
        print(json.dumps(out, indent=2))
        return 0

    print('=== Bonus Experiment: MT7976 (Die 0) SX0 / SX1 Dual-LO State ===')
    for k in range(5):
        print(f'  k={k}: LO_SRC(0x002)={fmt_hex(snapshot[f"k{k}_002"])} '
              f'LO_EN(0x021)={fmt_hex(snapshot[f"k{k}_021"])} '
              f'LO_SRC2(0x022)={fmt_hex(snapshot[f"k{k}_022"])}')
    print(f'  SX0 (k=0): INT(0xa4b)={fmt_hex(snapshot["k0_a4b"])} '
          f'FRAC(0xa4a)={fmt_hex(snapshot["k0_a4a"])} STS(0xca4)={fmt_hex(snapshot["k0_ca4"])}')
    print(f'  SX1 (k=4): INT(0xaeb)={fmt_hex(snapshot["k4_aeb"])} '
          f'FRAC(0xaea)={fmt_hex(snapshot["k4_aea"])} STS(0xca4)={fmt_hex(snapshot["k4_ca4"])}')
    if probe_out:
        print('  Probe write results (restored afterwards):')
        for k, v in probe_out.items():
            print(f'    {k}: {v}')
    return 0


def main(argv=None):
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument('--config', type=Path, default=argparse.SUPPRESS, help='Path to w1700k config.json')
    common.add_argument('--host', default=argparse.SUPPRESS, help='Override unit IP/host (e.g. 10.77.0.1)')
    common.add_argument('--user', default=argparse.SUPPRESS, help='Override SSH user (default root)')
    common.add_argument('--key', type=Path, default=argparse.SUPPRESS, help='SSH private key path')
    common.add_argument('--unlock', action='store_true', default=argparse.SUPPRESS,
                        help='Unlock WM guard for write probes (until next firmware reload)')
    common.add_argument('--dry-run', action='store_true', default=argparse.SUPPRESS,
                        help='Print register plan without connecting to a unit')
    common.add_argument('--json', action='store_true', default=argparse.SUPPRESS,
                        help='Emit machine-readable JSON')

    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
                                 parents=[common])

    sub = ap.add_subparsers(dest='cmd', required=True)

    p1 = sub.add_parser('profile5', parents=[common],
                        help='Approach #1: inspect UMAC pool partition, LMAC/PHY, and ICAP0')
    p1.set_defaults(func=cmd_profile5)

    p2 = sub.add_parser('subband', parents=[common],
                        help='Approach #2: test zero-PLL-retune digital primary-20 switching')
    p2.add_argument('--band', type=int, default=0, choices=(0, 1, 2), help='Band index (default 0 = 2.4 GHz)')
    p2.add_argument('--bw', type=int, default=40, choices=(40, 80), help='Channel bandwidth class to step (40 or 80)')
    p2.add_argument('--dwell-ms', type=float, default=50.0, help='Dwell per subband in ms (default 50)')
    p2.add_argument('--cycles', type=int, default=2, help='Number of full subband sweeps (default 2)')
    p2.set_defaults(func=cmd_subband)

    p3 = sub.add_parser('sx1', parents=[common],
                        help='Bonus MT7976 SX1 dual-LO inspection / probe')
    p3.add_argument('--probe-write', action='store_true',
                    help='Test waking SX1 at k=4 and writing LO_SRC on WF2-3 (restores on exit)')
    p3.set_defaults(func=cmd_sx1)

    args = ap.parse_args(argv)
    for attr, val in (('config', None), ('host', None), ('user', None), ('key', None),
                      ('unlock', False), ('dry_run', False), ('json', False)):
        if not hasattr(args, attr):
            setattr(args, attr, val)
    return args.func(args)


if __name__ == '__main__':
    sys.exit(main())
