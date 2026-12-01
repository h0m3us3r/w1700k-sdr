# 802.11 All-Band Wardriving Optimization & Silicon Offload Architecture

This document covers two complementary layers of performance work for the W1700K 802.11 wardriving sniffer (`w1700k-sniffd`, `--frames mgmt`), strictly preserving **simultaneous all-channel capture** (never locking the receiver to a single channel):

1. **Implemented Software, DSP, and ARM64 NEON Optimizations** inside [`services/sniffer/`](../services/sniffer/) — deployed directly in `w1700k-sniffd`.
2. **Purpose-Built Silicon Offload Architecture & Hardware Experiments** leveraging the MT7996 tri-band hardware MAC, zero-PLL-retune digital subband switching, MT7976 dual synthesizer (`SX1`), MT7996 MRV5 DSP cores, and the AN7581 8-core RISC-V NPU — accompanied by [`tools/mac_monitor_probe.py`](../tools/mac_monitor_probe.py) for live-unit validation.

---

## 1. Implemented `w1700k-sniffd` Optimizations (All-Channel Wardriving)

For wardriving (`SNIFFER_FRAMES=mgmt`), we only need 802.11 management frames (beacons, probe requests/responses, auth/assoc) across all 13 channels simultaneously at 160 Msps. Busy 2.4 GHz environments are dominated by high-rate HT A-MPDU data bursts and 14-byte ACK/CTS control frames.

### Key Changes

| Module | Optimization | Benefit |
| --- | --- | --- |
| [`build.py`](../services/sniffer/build.py) | `-fno-math-errno -fno-trapping-math` alongside `-O3 -mcpu=cortex-a53 -fcx-limited-range` | Compiles `sqrtf`, `lrintf`, `floor`, `fmaxf`, `fminf` to single ARM64 instructions (`fsqrt`, `fcvtns`, `frintm`, `fmaxnm`, `fminnm`) with zero libm branches |
| [`detect.c`](../services/sniffer/src/detect.c) & [`sniff.c`](../services/sniffer/src/sniff.c) | **Fused 64-pt 3-pass radix-4 DIF NEON FFT** (`unpack_fft64_power_neon` with 128-bit `vld2q_s16` + integer `vpadalq_s16`/`vmaxq_s16` DC/peak, double-buffered `pbuf[2][N_MAX]` eliminating `prev[]` stores, zero intermediate `wr/wi`, zero scalar bit-reversal, hardware `vst4q_f32` digit-reversal + FFT-shifted power), prefix-sum channel power + lazy narrowband check, `open_mask` bit-scan + bitmask `taken`/`skirt`, branchless NEON noise-floor update on both quiet and active looks, and 32-slice batched `detector_main` with 4-cache-line DRAM prefetch | Cuts live detector CPU on Cortex-A53 from `80.7%` -> `39.7%` -> **`27%`** (**~3× faster overall**, DRAM-stride limited) |
| [`detect.c`](../services/sniffer/src/detect.c) & [`sniff.c`](../services/sniffer/src/sniff.c) | Dynamic atomic channel mask (`detect_set_channels()` / `sniff_set_channels()`), `UNSURE = 0.45` centroid threshold, low-SNR `second_tries` gating in `mgmt` mode (`power >= 5.0 * floor`, i.e. `>= 7 dB` SNR), gain-step-aware bounded preamble hunt in `mgmt` mode (`HUNT_S = 160 µs` primary / `80 µs` alt, automatically suspended for 60 ms across gain steps), and wardriving `--beacon-dedup-ms` (`250 ms` default in `sniffer.conf`, skipping redundant 10 Hz copies of the exact same BSSID beacon while never dropping probe requests/responses or new APs) | Stops 1–41 ms 40 MHz / non-Wi-Fi bursts from converting their entire payload, cuts futile low-SNR `second_tries`, and eliminates redundant 10×/s 1 Mbit/s DSSS beacon re-decoding while preserving full mid-burst and gain-step-up reception |
| [`ddc.c`](../services/sniffer/src/ddc.c) & [`wifi.h`](../services/sniffer/src/wifi.h) | Per-channel NCO cache, **fused Stage 0 (`mix_and_halve0_neon`)** with channel-aware zero-load NCO fast paths (`nco_n == 1` zero-mul for ch 7; `16 % nco_n == 0` hoisted constant NEON registers for ch 1, 3, 5, 9, 11, 13; `nco_n == 32` hoisted + 1-cycle `vnegq_f32` sign toggle for ch 2, 4, 6, 8, 10, 12), `vld4q_s16` hardware even/odd de-interleave + register sliding window (`vextq_f32`) + DRAM prefetch (eliminating 32 KiB/slice of Stage 0 memory traffic), **4-accumulator fused Re+Im NEON half-band stages** (`halfband_pairs_ri` Stage 1 + register-carried 12-tap `vfmaq_laneq_f32` Stage 2 eliminating Cortex-A53 in-order FMA stalls and reducing Stage 2 loads 12×), tighter `cs_window` read-ahead (`+16`) | Boosts per-sample Cortex-A53 DDC throughput by `>50%` while maintaining `< 0.05` exactness against `DownConverterTest` |
| [`phy.c`](../services/sniffer/src/phy.c) | Single-pass NEON `xr/xi` de-interleave, NEON STF lag-16 & narrowband lag-4/8/12 checks, 4-lane NEON prefix sum (`sr/si`) + split-rail Barker energy correlation | Cuts preamble search overhead across every burst |
| [`ofdm.c`](../services/sniffer/src/ofdm.c) | Split-rail 64-pt radix-4/2 DIT NEON FFT (`fft64`), NEON 4-lane CFO derotation in `symbol_fft`, 2-offset 4-accumulator NEON LTF cross-correlation, branchless `clamp8`, 7-bit register LFSR descrambler | Faster OFDM & HT symbol processing and LTF preamble search |
| [`dsss.c`](../services/sniffer/src/dsss.c) | NEON 8-tap complex sinc interpolation, fast phase reduction + `cosf`/`sinf`, binary-mode single `atan2f` in `phase_step`, multiply-free analytical `i4` max in `cck_symbol`, early 32-symbol `SYNC_HUNT` noise abort | Cuts DSSS/CCK beacon demodulation cost and false-alarm lock time |
| [`wifi.h`](../services/sniffer/src/wifi.h), [`sniff.c`](../services/sniffer/src/sniff.c), [`ofdm.c`](../services/sniffer/src/ofdm.c), [`dsss.c`](../services/sniffer/src/dsss.c) | Pre-PSDU `header_peek` early-abort callback right after L-SIG / HT-SIG / PLCP header (including immediate `< 28`-byte reject in `mgmt` mode before DSSS second-try) | Immediately aborts HT A-MPDUs and `< 28`-byte ACK/CTS/RTS control frames before PSDU demodulation |
| [`sniffer.conf`](../platform/rootfs/overlay/etc/w1700k/sniffer.conf) & [`capture.c`](../services/sniffer/src/capture.c) | `SNIFFER_WORKERS=2`, `SNIFFER_BEACON_DEDUP_MS=250`, `SNIFFER_TRIBAND=1`, `SNIFFER_MAC_DWELL_MS=110`, and automatic `RT_CHAN_5GHZ` (`0x0100`) Radiotap/PPI flag when `freq_hz >= 4900 MHz` | Leaves ~1.4 full Cortex-A53 cores idle while running simultaneous tri-band 2.4 + 5 + 6 GHz wardriving |

### Measured Benchmarks (Host `x86_64` & Live W1700K Cortex-A53 `10.77.0.1`)

#### A. Live Over-the-Air Tri-Band RF on W1700K (`10.77.0.1`, 160 Msps 2.4 GHz + HW-MAC 5 & 6 GHz, 5.0 s steady-state)

| Metric | Pre-Optimization Tri-Band (3 workers) | Pass 1–4 (`dedup=250 ms`, 2 workers) | Pass 5 Confirmed OTA (`dedup=250 ms` + zero-load NCO + low-SNR retry gate) | Delta vs Pre-Opt |
| --- | --- | --- | --- | --- |
| **Total User CPU (`detector + workers + mac_mon`)** | `293.2%` | `202.0%` | **`158.8%`** | **`-45.8%` user CPU** |
| **Detector Thread CPU** | `39.7%` (`80.7%` original) | `27.2%` | **`26.8%` user** (`28.0%` total) | **`-66.8%`** vs original |
| **Worker Threads CPU (combined)** | `253.7%` (pegged) | `174.6%` (`86.8 / 87.8%`) | **`131.2%`** (`66.4 / 64.8%`) | **`-48.3%` worker CPU** |
| **5 GHz + 6 GHz HW-MAC Thread (`mac_mon`)** | `0.4%` | `0.4%` | **`0.4%`** | Near-zero CPU |
| **Total Process CPU (incl. 102% kernel DMA pump)** | `396.9%` / `400%` (saturated) | `305.6%` / `400%` | **`262.4%` / `400%`** (**1.38 cores free**, Hub `57.6%`) | **`-134.5%` CPU saved** |
| **Overload Shedding (`bursts_shed/s`)** | `868.8 / s` (87% behind) | `0.0 / s` | **`0.0 / s`** | **Zero overload** |
| **Drops (`slices_lost / bursts_dropped / mac_ring_drops`)** | `0 / 0 / 0` | `0 / 0 / 0` | **`0 / 0 / 0`** | **Zero steady-state drops** |
| **2.4 GHz Wideband IQ (all 13 ch simultaneously)** | `64` in 5 s (`100%` FCS) | `207/207` FCS ok (14 MACs) | **`225/225` FCS ok** (14 MACs) | **3.5× more frames** |
| **5 GHz HW-MAC Sweep (UNII-1/2A/2C/3, ch 36–165)** | `67/67` valid FCS | `37/37` valid FCS (22 MACs) | **`44/44` valid FCS** (29 MACs) | **100% valid FCS** |
| **6 GHz HW-MAC Sweep (all 15 PSCs, ch 5–229)** | `24/24` valid FCS | `15/15` valid FCS (2 MACs) | **`13/13` valid FCS** (2 MACs) | **100% valid FCS** |
| **MT7996 PSE Free Pages** | `1024 / 1024` | `1024 / 1024` | **`1024 / 1024`** | **Zero PSE leaks** |

#### B. Deterministic Replay on W1700K Cortex-A53 (`0.08 s` @ 160 Msps, 2 workers, avg of 5 runs)

| Mode | Baseline (`OLD`) | Optimized (`NEON`) | Speedup |
| --- | --- | --- | --- |
| **`mgmt` (wardriving)** | `84.0 ms` (`0.95x RT` — falling behind) | **`72.0 ms` (`1.11x RT` — real-time)** | **1.17× faster** |
| **`all`** | `146.0 ms` (`0.55x RT`) | **`124.0 ms` (`0.65x RT`)** | **1.18× faster** |

#### C. Deterministic Host Benchmark (`tools/sniffer_bench.py`, `0.150 s` @ 160 Msps, 2 workers, scalar `x86_64`)

| Mode | Metric | Baseline | Optimized (Scalar x86_64) | Delta |
| --- | --- | --- | --- | --- |
| **`mgmt` (wardriving)** | Best / Avg wall time | `19.0 ms` / `20.5 ms` | **`13.8 ms` / `14.2 ms`** | **-30.7% avg (`1.37x` faster)** |
| **`mgmt` (wardriving)** | Realtime factor | `7.89x RT` | **`10.84x RT`** | **+37.4%** |
| **`mgmt` (wardriving)** | Frames / Bad FCS | `66/66` / `0` | **`66/66` / `0`** | Exact parity |
| **`all`** | Best / Avg wall time | `26.3 ms` / `26.5 ms` | **`23.7 ms` / `24.3 ms`** | **-9.9% best (`1.11x` faster)** |
| **`all`** | Frames / Bad FCS | `238/244` / `4` | **`238/244` / `4`** | Exact parity |

Reproduce anytime with:
```sh
uv run services/sniffer/build.py host
uv run --with numpy python3 tools/sniffer_bench.py --seconds 0.15 --workers 2 --repeats 3
```

---

## 2. Approach #1: Hybrid Simultaneous Hardware MAC Monitor Mode + Wideband ICAP

### Why the Hardware MAC Cannot Replace Wideband IQ on One Band — and Where It Excels

The MT7996 has **three independent Wi-Fi 7 hardware MAC/PHY chains** (Band 0 = 2.4 GHz MT7976, Band 1 = 5 GHz MT7977, Band 2 = 6 GHz MT7977). However, each hardware MAC/PHY chain decodes only **one primary 20 MHz channel** at a time (beacons and probe requests are transmitted on a channel's primary 20 MHz subband). Therefore:

- Locking Band 0 to a single hardware MAC channel is **not acceptable** for simultaneous 13-channel 2.4 GHz wardriving — **ICAP0 wideband 160 Msps IQ + `w1700k-sniffd` remains essential for all-channel 2.4 GHz capture**.
- Conversely, **Band 1 (5 GHz) and Band 2 (6 GHz) sit completely idle** while ICAP0 streams Band 0 (`ICAPCR8 = 0`)! Because the hardware MAC and ICAP0 share the 704-bank (1408 KiB) UMAC SYSRAM pool cleanly, **all three bands can capture simultaneously**:

| Band | Radio / Die | Capture Engine | Role |
| --- | --- | --- | --- |
| **Band 0 (2.4 GHz)** | MT7976 (die 0) | **ICAP0 Wideband IQ** (160 Msps, LO 2442 MHz) -> `w1700k-sniffd` | Simultaneous all-13-channel DSSS/CCK/OFDM/HT management capture |
| **Band 1 (5 GHz)** | MT7977 (die 1) | **Hardware LMAC1/RMAC1 Monitor Mode** -> PSE `HIF Q2` / `CPU Q0` -> WM SRAM ring (`0x0090b980..0x0090cfff`) -> `w1700k-sniffd` (`mac_mon.c`) | Sweeps all 25 5 GHz channels (`UNII-1/2A/2C/3`, ch 36–165) via 2.05 µs zero-PLL subband hops + LO steps at `0.4%` A53 CPU |
| **Band 2 (6 GHz)** | MT7977 (die 2) | **Hardware LMAC2/RMAC2 Monitor Mode** -> PSE `HIF Q3` / `CPU Q0` -> WM SRAM ring -> `w1700k-sniffd` (`mac_mon.c`) | Sweeps all 15 6 GHz PSC channels (ch 5–229, 5975–7095 MHz) for 6 GHz HE/EHT management frames at `0.4%` A53 CPU |
| **Band 0 WF4 (2.4 / 5 GHz DFS)** | MT7976 `k=4` (die 0, independent TTG PLL) | **Hardware `BGRX` / `RDD1` Radar Detector** -> PHY AHB bridge -> SYSRAM `0x0041f400..0x0041f600` -> WM CRAM [`rdd_mon.c`](../firmware/radio/rdd_mon.c) -> SRAM ring (`0x0090b5c0..0x0090b7bf`) -> `w1700k-sigwatchd` (`dfs_ingest.c`) | Independent 5 GHz UNII-2A/2C DFS radar pulse & PRI monitoring (plus CSD RSSI) alongside Band 0 ICAP0 + Band 1/2 HW-MAC |

### Implemented Receive-Only MT7996 Hardware MAC RX & PSE Recipe (`firmware/stream/mac_mon.h` & `services/sniffer/src/mac_mon.c`)

Implemented directly inside our custom WM firmware ([`mac_mon.h`](../firmware/stream/mac_mon.h), hooked into [`producer.c`](../firmware/stream/producer.c)) and host poller ([`mac_mon.c`](../services/sniffer/src/mac_mon.c)), requiring **zero kernel module changes**:

1. **Strictly receive-only:** `MT7996_LMAC_ARB_SCR_TX_DIS` stays asserted on all three bands; TX is never enabled.
2. **LMAC/RMAC/DMA monitor enable (Bands 1 & 2):**
   - `UMAC_BAND_EN` (`0x820d0000`): enable Band 1/2 clocks (never clear existing bits).
   - `ARB_RQCR` (`0x820f3070` / `0x830e3070`): set `BIT(0) | BIT(4)` (enable RX queue 0 & 4).
   - `RMAC_RFCR` (`0x820f5000` / `0x830e5000`): clear drop bits (`0x00001000` drop FCS-error only; accept broadcast/unicast/mgmt beacons & probes).
   - `RMAC_RFCR1` (`0x820f5004` / `0x830e5004`): enable RX vector capture (`BIT(11)`).
   - `DMA_DCR0` (`0x820f7000` / `0x830e7000`): set `DMA_DCR0_RXD_G3_EN` (`BIT(22)`) for Connac3 16-byte RXD Group 3 (P-RXV, carrying 4-chain RCPI in `rxv[3]`, `dBm = (rcpi >> 1) - 110`).
   - **Critical MDP rule:** Leave `BIT(30)` set on `0x820cc988` / `0x820cca68` (clearing it stalls MDP in `MDP RX Q` bit 18). With default MDP routing, Band 1 management frames land in PSE `HIF Q2 (pid=0, qid=2)`, Band 2 management in `HIF Q3 (pid=0, qid=3)`, Action frames in `CPU Q0 (pid=1, qid=0)`, and data frames in `HIF Q6/Q12` (drained and released immediately).
3. **Zero-leak PSE dequeue & release:**
   - Dequeue FID via `MT7996_PSE_C_DE_QUEUE` (`0x820c8330 = 0x80000000 | (qid << 24) | (pid << 14)`), read FID from `0x820c833c & 0x1fff`, read packet pages directly from PSE SRAM (`0xa0000000 + fid * 256`), parse Connac3 RXD (32 B base + optional G4/G1/G2/G3/G5 = 16/16/16/16/96 B), extract 802.11 management frame + RCPI + rate + band/channel, and copy into the lock-free 5,760-byte SPSC SRAM ring at `0x0090b980..0x0090cfff` (`MT7996_PROBE_MACMON_*` control block at `0x0090b900..0x0090b97f`).
   - Release the entire multi-page PSE chain in one atomic op to `RLS Q`: `0x820c8324 = (fid & 0x1fff) | (0x1fff << 16)`, then `0x820c8320 = 0x80000000 | (0x7f << 24) | (1 << 16) | (3 << 14)` (`op=1, qid=0x7f, pid=3`). Verified steady-state `pse_free = 1024/1024` (zero leaks).
4. **Hybrid 2.05 µs subband hopper + LO stepper:**
   - Inside each `BW160` LO window, WM steps `PHY_BN_MODE(band)` `PRI[23:20]` + `TMAC_TFCR0` + `RMAC_CHFREQ` across the active 8-subband bitmask every `mac_dwell_ms` (default `110 ms`) with zero PLL disturbance.
   - Host `mac_mon.c` polls the SRAM ring via `W1700K_SDR_CTL` every `15 ms`, appends IEEE 802.11 CRC-32 FCS (`wifi_crc32`), tags GPS fixes via `locator_current_fix()`, merges PPI/Radiotap + pcapng blocks into `TCP@10.77.0.1:57012`, and rotates LO centers across Band 1 (`5250, 5570, 5650, 5815 MHz` — all 25 5 GHz channels) and Band 2 (`6025..7145 MHz` — all 15 6 GHz PSCs) via mutex-protected `RF TUNE`.

### UMAC SYSRAM Pool Partitioning (`rom_patch/patch.py` & `include/hw/mt7996/mcu_map.h`)

The MT7996 UMAC SYSRAM pool has **704 × 2 KiB = 1408 KiB** split among ICAP0, PLE (Payload), and PSE (Packet/Descriptor):

| Layout | ICAP0 Banks | PLE Banks | PSE Banks | Notes |
| --- | --- | --- | --- | --- |
| Stock Boot (Profile 4) | `0` (0 KiB) | `256` (512 KiB) | `448` (896 KiB) | Normal router; ICAP cannot write pool |
| **Current W1700K ROM Patch** (`patch.py`) | **`512` (1024 KiB)** | **`64` (128 KiB)** | **`128` (256 KiB)** | Active today — PLE & PSE are already non-zero! |
| **Hybrid Profile 5** (`MT7996_MCU_POOL_P5_*`) | **`256` (512 KiB)** | **`192` (384 KiB)** | **`256` (512 KiB)** | 512 KiB ICAP0 ring still easily carries 160 Msps while giving PLE/PSE 3×/2× deeper queues for concurrent Band 1+2 HW-MAC RX |

### Band 0 Heavy-Hitter Hardware MAC Coexistence — Live Silicon Finding (`10.77.0.1`)

We probed enabling Band 0's own Hardware LMAC0/RMAC0 on `PRI = 0` (Channel 1, `2412 MHz`, exact-aligned inside `BW80 @ LO = 2442 MHz`) alongside live 160 Msps `ICAP0` streaming:

- **Coexistence works cleanly:** With `ARB_SCR(0)` receive-only (`TX_DIS=1`, `RX_DIS=0`), `RMAC_RFCR(0) = 0x00000002` (drop FCS-fail only), `RMAC_RFCR1(0) = 0`, and `ARB_RQCR(0) = 1`, Band 0 HW-MAC received Channel 1 **OFDM** (`mode=1`, `HIF Q3`) and **HT** (`mode=2`, `HIF Q0`) frames simultaneously with `ICAP0` at **`0` `slices_lost`** and **`1024 / 1024` PSE free pages** after release.
- **Why Band 0 stays on wideband IQ (silicon limitation in `BW80`):** Because IEEE 802.11 defines only 20/40 MHz channels in 2.4 GHz, MT7996's 2.4 GHz **DSSS/CCK (`mode=0`) demodulator is inactive when Band 0 PHY runs in `BW80`** (`PHY_BN_MODE0 = 0x82000000`, required for 160 Msps wideband `ICAP0`). Live air capture confirmed **100% of Channel 1 management frames (70/70: beacons, probe responses, auth/assoc/action)** are transmitted at 1 or 11 Mbit/s DSSS/CCK. Masking Channel 1 out of software `detect.c` in `BW80` would therefore drop all 2.4 GHz beacons on Channel 1, so Band 0 remains 100% software-decoded across all 13 channels simultaneously (`sniff_set_channels()` stays available for future 5 GHz wideband or OFDM-only modes).

### Live-Unit Verification Results (`10.77.0.1`, alongside live 160 Msps `ICAP0`)

Verified live via `uv run --with paramiko tools/mac_monitor_probe.py --host 10.77.0.1 profile5`:

* **UMAC Pool & ROM Patch:** `0x0090a000` reads `'HOOK'` (`0x4b4f4f48`); UMAC PLE (`PG_HIF_GROUP = 0x1fff0040`, `QUEUE_EMPTY = 0xf133ffff`), PSE (`PG_HIF0_GROUP = 0x01000020`), PP (`TXP_CFG = 0x00030210`, `CSO_CTRL = 0x000f0001`), and MLO (`SCR0 = 0x07010740` — identical to stock with `LINK_ACTIVE(0..2)` set) are all powered and answering cleanly alongside a live 160 Msps `ICAP0` ring (`CR0 = 0x00026403`, `CR9` advancing continuously).
* **LMAC RX Gate & Monitor Prerequisites:** `ARB_SCR` on all 3 bands reads `0xf0007100` (`TX_DIS = 1` safe, `RX_DIS = 0` already enabled!). `BN0_WF_MIB +0x028` ticks live (~109k/s), while `RMAC_00 (0x820e5000) = 0x000fef9a` (default frame drop filters active) and `PHY_BN_MODE` has bit 31 set (`0x82000000` / `0x93000000` / `0xa3000000` for Band 0/1/2 at `BW80`/`BW160`/`BW160`). Enabling Band 1/2 HW-MAC monitor RX into WFDMA0 RX4/RX5 requires clearing the RMAC drop mask and configuring normal RXD path + WFDMA0 RX4/RX5 descriptors.

> **Hazard reminder (`include/hw/mt7996/mac.h`):** Never read `0x820c0000..0x830fffff` directly from the A53 host PCIe BAR — it hard-locks the SoC and wedges the MT7996 until power cycle. `mac_monitor_probe.py` routes every read/write exclusively through our WM via `W1700K_SDR_CTL`.

---

## 3. Approach #2: Zero-PLL-Retune Digital Subband Switching & MT7976 `SX1` Probe

### Live-Unit Measurements (`10.77.0.1`)

Verified live via `uv run --with paramiko tools/mac_monitor_probe.py --host 10.77.0.1 --unlock subband ...`:

| Experiment | Registers Toggled (Zero PLL / A-Die Writes) | Measured Switch Time | Readback | PLL Lock & `vtune` | `ICAP0` Ring |
| --- | --- | --- | --- | --- | --- |
| **Band 0 (`BW80`, 2442 MHz)** `PRI = 0, 1, 2, 3` (`ch 1, 5, 9, 13`) | `PHY_BN_MODE_PRI[23:20]`, `TMAC_TFCR0_PRIM20M_CH[19:16]`, `PHY_WFCOMM_0080_CH[7:4]`, `RMAC_CHFREQ[7:0]` | **`2.29–2.35 µs`** (`1647–1692` WM cycles) | **OK (8/8)** | `flag=0`, `vtune=16` (unchanged) | **Advancing uninterrupted** |
| **Band 1 (`BW160`, 5250 MHz)** `PRI = 0, 1, 2, 3` (`ch 36, 40, 44, 48`) | `PHY_BN_MODE_PRI[23:20]`, `TMAC_TFCR0_PRIM20M_CH[19:16]`, `RMAC_CHFREQ[7:0]` | **`2.05–2.07 µs`** (`1478–1492` WM cycles) | **OK (4/4)** | `flag=0`, `vtune=15` (unchanged) | **Advancing uninterrupted** |
| **Bonus MT7976 `SX1` (`sx1 --probe-write`)** | Die 0 `k=4` `LO_EN=0xf0000000`, `k=2,3` `LO_SRC=0x02300000` (bit 24 clear) | — | **OK** (`k4_021=0xf0000000`, `k2/k3_002=0x02300000`) | `SX0` locked (`0x18b10000`), `SX1` dormant (`0x20010002`, needs VCO lock sequence to tune) | Restored cleanly |

**Conclusion:** Digital primary-20 MHz subband switching works in **~2.1–2.3 µs** (roughly **500–2000× faster** than a 1–5 ms PLL retune) with zero PLL perturbation and zero interruption to the concurrent Band 0 `ICAP0` wideband IQ stream. Combined with Approach #1, Band 1 (5 GHz @ `BW160` = 8 × 20 MHz subbands) and Band 2 (6 GHz @ `BW160`/`BW320`) can sweep across all primary 20 MHz subbands inside a single LO lock in ~2 µs per hop.

### Reproducing the Live Probes

```sh
# Approach #1 (read-only, safe while streaming):
uv run --with paramiko tools/mac_monitor_probe.py --host 10.77.0.1 profile5

# Approach #2 (restores all saved registers in finally:):
uv run --with paramiko tools/mac_monitor_probe.py --host 10.77.0.1 --unlock subband --band 0 --bw 80 --dwell-ms 50 --cycles 2
uv run --with paramiko tools/mac_monitor_probe.py --host 10.77.0.1 --unlock subband --band 1 --bw 80 --dwell-ms 50 --cycles 1

# Bonus MT7976 SX1 inspection / probe:
uv run --with paramiko tools/mac_monitor_probe.py --host 10.77.0.1 sx1
uv run --with paramiko tools/mac_monitor_probe.py --host 10.77.0.1 --unlock sx1 --probe-write
```

---

## 4. Additional On-Chip Compute Silicon (Future Offload Roadmap)

Beyond the hardware MAC/PHY, the W1700K contains two under-utilized RISC-V compute islands already documented in `include/hw/`:

1. **Kernel `pump_main` Interrupt / Coalesced-Poll Pacing (`kernel/w1700k_sdr/pump.c`, `102%` sys CPU today):**
   - The single largest remaining CPU consumer on the AN7581 is `pump_main` busy-spinning on WFDMA RX descriptors on CPU 1 (`102.4%` sys CPU). Adding adaptive short-sleep / WFDMA RX interrupt coalescing (`50–100 µs` batches = `4–8` slices at 160 Msps, far below the 10 ms descriptor-starvation limit) requires recompiling `w1700k_sdr.ko` against the unit's Linux kernel headers (not present in the container build root) and is projected to cut ~`85–95%` sys CPU.
2. **MT7996 MRV5 DSP Cores (`DSP0`–`DSP2`, 3 × 640 MHz RV32IMAFC + single-precision FMA; `include/hw/mt7996/dsp.h`):**
   - Already proven in `firmware/dsp/occ.c` & `firmware/stream/occ.h` for sampled live spectrum occupancy (`68` chunks/s at 160 Msps, `350 µs` per 32-FFT chunk = `10.9 µs`/FFT in C, `7 µs` per 8 KiB `MEM_DMA` transfer).
   - **Real-time burst-detector feasibility:** `detect.c` runs `1 × 64-pt` FFT per 2048-sample (`12.8 µs`) slice (`78,125` looks/s, `256 B`/slice). While a hand-tuned radix-4 FFT on `DSP0` could fit inside `12.8 µs` (`~3.5–4 µs`), scheduling `MEM_DMA` + `DSP0` synchronization on all `78,125` chunks/s would consume ~25–30% of the WM `producer.c` loop (competing directly with `MCU_DMA0 TX0`, `ctl_step` RF tunes, and `mac_mon_step` and increasing `ST_OVERRUN` risk), while only freeing `27.8%` on CPU 0 (which is already >70% idle) and leaving worker CPU (`146.8%`) unchanged. Therefore `DSP0` is best kept for sampled occupancy (`w1700k occupancy`).
   - **Hazard:** Clear `mstatus.MIE` for the entire duration of custom DSP code (vendor IRQ wrapper nests and wedges on unhandled traps).
3. **AN7581 NPU (8 × 800 MHz RV32IMAC Rocket cores, 480 KiB banked pool RAM + 256 KiB L2C; `include/hw/an7581/npu.h`):**
   - No hardware FPU (integer-only), ~6.4 Gops/s aggregate, 1.09 GB/s DRAM read bandwidth alongside a 1.28 GB/s PCIe stream (shares DRAM ceiling with A53).
   - Best suited for fixed-point Q15 integer DDC decimation (`7/15/47`-tap half-band filters require only shifts + integer MACs), freeing Cortex-A53 worker cores exclusively for OFDM/HT Viterbi & DSSS/CCK demodulation.
   - **Hazard:** Never let the A53 read `0x1e900000..0x1ebfffff` (hangs the entire SoC until power cycle); only registers from `+0x300000` (`0x1ec00000`) are A53-readable.
