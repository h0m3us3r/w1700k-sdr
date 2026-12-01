# Tri-Band Full-Duplex Arbitrary-IQ TX SDR Research & Architecture

This document records the hardware verification, silicon limits, DSP/ARM software architecture, standard SDR TX API, and persistent-integration roadmap for turning the Gemtek W1700K (Airoha AN7581 + MediaTek MT7996 + MT7976GN / MT7977BN / MT7977AN) into a **simultaneous tri-band full-duplex arbitrary-IQ SDR**.

> **RF Safety & Testing Scope:** Every hardware measurement reported here was performed either **purely digitally inside the D-die (0 mW)** or through **on-die A-die TX→RX loopback (`ADIE_CHAIN_EN_LOOP`, external PA/FEM strictly OFF)**. No external antenna radiation or persistent flash/NAND modification was performed.

---

## 1. Executive Summary & Signal Path

The MT7996's `TONEGEN` calibration block contains a **live, unlatched, single-write 12-bit signed complex I/Q register (`BN +0xfc08`)** directly feeding the per-band TX DAC datapath on all three bands (**2.4 GHz**, **5 GHz**, and **6 GHz**).

Driving `BN +0xfc08` from each band's dedicated **640 MHz MRV5 RISC-V DSP core** (completely independent of the 720 MHz WM/WA cores) turns the W1700K into an autonomous **3-band simultaneous arbitrary-IQ transmitter** running concurrently with **40–320 Msps full-duplex ICAP0 RX streaming**:

```mermaid
flowchart LR
  subgraph ARM["AN7581 Quad Cortex-A53 (Linux)"]
    APP["SDR Client / GNU Radio / SoapySDR / Full-Duplex Tools"]
    CTL["/dev/w1700k-sdr (CTL / Future WFDMA TX17)"]
    RXR["1 GiB ICAP0 RX Ring (mmap)"]
  end

  subgraph DDie["MT7996 D-Die"]
    WM["WM 720 MHz + MEM_DMA (718-852 MB/s)"]
    DSP0["DSP0 640 MHz (Band 0)<br/>0x8308fc08 @ 17.78 Msps"]
    DSP1["DSP1 640 MHz (Band 1)<br/>0x8308fc08 @ 17.78 Msps"]
    DSP2["DSP2 640 MHz (Band 2)<br/>0x8308fc08 @ 17.78 Msps"]
    DFE["TX DFE: BN +0xfc08 -> +0xfd34 Gain -> TXFLAT 17-tap FIR -> TXLO"]
    ICAP["ICAP0 RX Capture + WA Packer (40-320 Msps)"]
  end

  subgraph ADies["Tri-Band A-Dies (ePA OFF in Loopback)"]
    A0["MT7976GN (2.4 GHz)<br/>TX DAC -> Loopback -> RX ADC"]
    A1["MT7977BN (5 GHz)<br/>TX DAC -> Loopback -> RX ADC"]
    A2["MT7977AN (6 GHz)<br/>TX DAC -> Loopback -> RX ADC"]
  end

  APP --> CTL --> WM
  WM -->|"MEM_DMA 850 MB/s"| DSP0 & DSP1 & DSP2
  DSP0 & DSP1 & DSP2 --> DFE --> A0 & A1 & A2
  A0 & A1 & A2 --> ICAP -->|"WFDMA RX0 1.28 GB/s"| RXR --> APP
```

### Headline Verified Results (Live Silicon, `10.77.0.1`, ePA Strictly OFF)

| Metric | Band 0 (2.442 GHz, MT7976GN) | Band 1 (5.180 GHz, MT7977BN) | Band 2 (6.105 GHz, MT7977AN) |
| --- | --- | --- | --- |
| **Max DSP TX Sample Rate** | **17.78 Msps** (`36.00 cyc`) | **17.78 Msps** (`36.00 cyc`) | **17.78 Msps** (`36.00 cyc`) |
| **Simultaneous Tri-Band TX** | **48.00 Msps** paced (3 × 16.0 Msps) / **53.33 Msps** max aggregate alongside 40 Msps RX | | |
| **Uncalibrated SSB IMRR (16 Msps)** | **46.8 dB** | **51.1–52.7 dB** | **44.4–52.7 dB** |
| **Closed-Loop Auto-Calibrated IMRR** | **60.6 dB** (+19.3 dB) | **45.0 dB** (+4.7 dB) | **57.0 dB** (+4.3 dB) |
| **Closed-Loop Auto-Calibrated LO/DC** | **-46.8 dBc** (-20.0 dB) | **-26.9 dBc** (RX DCOC dominated) | **-47.1 dBc** (-16.9 dB) |
| **4 Mbps RRC-QPSK (2 Msym/s, α=0.35)** | **EVM = 3.16% (-30.0 dB)**, **0/1024 BER** | — | — |
| **1 Mbps On-DSP GFSK (BT=0.5, h=0.5)** | **256/256 bits decoded** | — | **256/256 bits decoded** (incl. 2.4G→6G ARM relay) |
| **On-DSP LoRa/CSS (SF7, 500 kHz)** | **100% preamble + sync `0x12` + 2.25 SFD + payload symbols exact** | — | — |
| **Full-Duplex FMCW Radar (4.4 MHz BW)** | **+49.6 dB compressed SNR**, **23.7 dB PSLR**, **300 ns** pulse width | — | — |
| **MEM_DMA ULM1 → DSP DTCM (4 KiB)** | **718.1 MB/s** (`5.70 µs`) | **850.1 MB/s** (`4.82 µs`) | **851.9 MB/s** (`4.81 µs`) |

---

## 2. Verified Hardware Register Map & Critical Silicon Findings

All register findings below were verified directly on live MT7996 silicon (`10.77.0.1`):

### 2.1 Direct TX I/Q Port (`BN +0xfc08`)

| Register (MCU view, `B = band << 20`) | DSP Local View | Writable Mask | Verified Behavior |
| --- | --- | --- | --- |
| `0x8308fc08 + B` (`TONEGEN_IQ`) | `0x8308fc08` | `0x0fff0fff` | **Live unlatched complex DAC input** (no strobe required!). `[27:16]` = signed 12-bit **I** (`-2048..+2047`), `[11:0]` = signed 12-bit **Q** (`-2048..+2047`). |
| `0x8308fc00 + B` (`TONEGEN`) | `0x8308fc00` | — | `0xc2030000` (bits 31 & 30 both set, `bin = 0`) enables DC/direct-IQ output to TX DAC. Clearing either bit 31 or bit 30 mutes output to zero. |
| `0x8308fc0c + B` (`TONEGEN_CTL`) | `0x8308fc0c` | — | Initial arm pulses `0x00010123 → 0x00010122` once (`0x00000120` readback). Subsequent `0x8308fc08` writes take effect immediately with **no** strobe. |
| `0x8308fd34 + B` (`DFE_FD34`) | `0x8308fd34` | — | Live digital TX gain: `0x80008000 | ((s8_gain & 0xff) << 16)`. Verified **0.125 dB/LSB** linear over `-16.0 .. +15.875 dB` (`-128..+127`). |
| `0x8300d030..+0xd044 + (wf<<16) + B` | — | 11-bit taps | **17-tap hardware `TXFLAT` FIR** (`MT7996_PHY_TXFLAT_TAPS`) is **active in the `TONEGEN` path** (`h8 = 0x200` unity; `0x300` verified exact `+3.51 dB`, runs at high DFE rate). |
| `0x83007660 / 0x83007680 + (wf<<16) + B` | — | — | `MT7996_PHY_TXLO_I / Q`: live hardware fine LO leakage trim (~2.4 RX ADC counts per step). |
| `0x8308a004 / 0x8308a008 + B` | — | — | `MT7996_PHY_SIGGEN_START / CFG`: hardware wideband multitone generator (`0x8308a008 = 0x012c4000`, `0x8308a004 = 0xc1000000` verified producing booming tones out to `±16.25 MHz` at BW40, and capable of BW160/BW320 calibration sounding). |

### 2.2 Key Hardware Quirks & Traps Discovered

1. **Hardwired `+1024` Q DC Offset in `TONEGEN` DC Mode:**
   When `0x8308fc00 = 0xc2030000` (`bin = 0`), the internal NCO outputs `(I = 0, Q = +1024)` which sums directly with `BN +0xfc08` (tested `0x8308fc04 = 0`, `0x8308fc10 = 0`, `0x8308fc00[25] = 0` — none disable it). Always bias Q by `-1024` (`Q_reg = clamp(Q - 1024, -2048, 2047)`, so idle zero is `0x00000c00`). This yields **11-bit fully symmetric linear I/Q (`±1023`)** on both channels with >80 dB FFT SNR.
2. **Full-Duplex `BN_CLK0` Bit 25 (`CAPTURE`) Preservation:**
   The vendor `START_TX_TONE` / `STOP_TX_TONE` sequences write `0x83080004 = 0x01b60000` / `0x0`, which **clears bit 25 (`0x02000000`, `CAPTURE`)** and immediately stalls ICAP0 RX capture! Always use RMW:
   - Arm: `RMW(0x83080004 + B, 0x01b60000, 0x01b60000)` (leaves bit 25 = 1 → `0x03b60000`)
   - Disarm: `RMW(0x83080004 + B, 0x01b60000, 0)` (preserves RX capture!)
3. **Every DSP Core Uses Band-Local Address `0x8308fc08`:**
   - DSP0 writing `0x8308fc08` hits Band 0 (`0x8308fc08` MCU view).
   - DSP1 writing `0x8308fc08` hits Band 1 (`0x8318fc08` MCU view).
   - DSP2 writing `0x8308fc08` hits Band 2 (`0x8328fc08` MCU view).
   Writing `0x8318fc08` or `0x8328fc08` from DSP1/DSP2 silently misses. All three DSP cores therefore run the **exact same 7.2 KiB binary**!
4. **Safe DSP Hot-Reload Protocol (Zero Bus Hang, Zero Traps):**
   - Never access `0x86000000 + b<<22` (ITCM) or `0x86200000 + b<<22` (DTCM) while `MT7996_DSP_CORE_ENABLE` (`0x81020010`) bit `b` is `0` — clock-gated TCM access hangs the WM AHB bus.
   - Setting `MT7996_DSP_CORE_RESET` (`0x81020014`) bit `b` alone does **not** halt a running DSP core.
   - **Verified safe sequence:**
     1. `ENABLE &= ~(1<<b); RESET |= (1<<b);` (1 ms settle — halts core cleanly)
     2. `ENABLE |= (1<<b);` (1 ms settle — turns TCM clock back ON while core stays halted in reset)
     3. Write new ITCM binary (`0x86000000 + b<<22`) safely with zero race
     4. `ENABLE &= ~(1<<b);` (1 ms) → `ENABLE |= (1<<b); RESET &= ~(1<<b);` (boots cleanly from `0x00000000` with `mstatus.MIE = 0`)
5. **On-Die Analog TX→RX Loopback Recipes (`rfmodes.h` `T1{7,11,15}`, ePA Strictly OFF):**
   - **D-die TX clocks (band `b`, `B = b << 20`):** `0x830a3000+B |= 0x8`, `TRX_CLK` (`0x83007254+B`) = `0xf0` (WF0 RX+TX), WF1..3 = `0xe0`, `0x83080070+B |= 0xff00ff00`, `0x83081044+B |= 0x3`.
   - **Band 0 (MT7976GN, `die=0`, WF0):** banks `0..3`: `0x001 [9:8]=3,[17:16]=2`, `0x605 [0]=1`; WF0 `0x060 [6:3]=2`, `TOP 0x070 = 0x8888d005`, WF0 `0x600 = 0x00010418`, WF0 `0x200 = 0x00010010` (low PA drive), WF0 `0x010 = 0x40fbfbcf` (`ADIE_CHAIN_EN_LOOP`), WF1..3 `0x010 = 0x23c1`, banks `0..3` `0x011 = 0x80000000`. Keep `TOP 0x744 = 0xaa800800` (ePA OFF).
   - **Band 1 & Band 2 (MT7977BN/AN, `die=1,2`, WF0):** banks `0..3`: `0x001 [9:8]=3,[17:16]=2`, `0x4a0 [10:9]=2`, `0x477 [31]=0`; WF0 `0x13b [31]=1`, `0x12b [0]=1`, `TOP 0x043 [31:28]=0xb`, WF0 `0x600 = 0x00010110`, WF0 `0x240 [30]=1`, `0x241 [27:21]=0x14`, WF0 `0x010 = 0x40fbfbc5`, WF1..3 `0x010 = 0x23c1`, banks `0..3` `0x011 = 0x80000000`, then WF0 `0x010 = 0x40fbfbcf`. Keep `TOP 0x4a8 = 0` (ePA OFF).
   - **Always restore** `0x011 = 0`, `0x010 = 0`, `TOP 0x070/0x043`, and disarm `BN +0xfc00 = 0` on exit.

---

## 3. Solid Hardware Limits vs. Expandable Limits

A critical design question is which observed TX limits are **hard silicon physics** versus **expandable software/architecture limits**:

### 3.1 Hard Silicon Limits (Verified Invariant)

| Limit | Measured Value | Evidence & Root Cause |
| --- | --- | --- |
| **Per-band `BN +0xfc08` write rate** | **17.78 Msps** (`36.00 cycles` @ 640 MHz) | Identical across `BW20`, `BW40`, and `BW80` (`294,908`–`295,115` cycles for 8192 writes = `160 MHz / 9`). Hard PHY APB/AHB bus-bridge posted-write latency. WM (720 MHz) is 2.67× slower (`108.0 cyc = 6.67 Msps`). |
| **Nyquist instantaneous arbitrary-IQ BW** | **±8.89 MHz** (~**15–17 MHz** usable) | Direct consequence of 17.78 Msps ZOH DAC updates. Measured passband flatness at BW40: `±0.6 dB` from `0.5` to `7.5 MHz` (`+67.0..+65.9 dB`, `46.2 dB` IMRR), `-5.8 dB` roll-off at `8.5 MHz`. |
| **Per-band DSP DTCM waveform buffer** | **60 KiB** (`15,296` 32-bit samples) | Hard 64 KiB DTCM per MRV5 core (minus 256 B mailbox + ~3.5 KiB stack/BSS). Holds `0.96 ms` @ 16 Msps, `3.06 ms` @ 5 Msps, or `15.3 ms` @ 1 Msps natively before needing ring refills. |
| **Direct DAC sample resolution** | **11-bit symmetric I/Q** (`±1023`) | `0x0fff0fff` 12-bit signed mask minus hardwired `+1024` Q offset. Still delivers >80 dB FFT SNR and `-30.0 dB` (3.16%) 4 Mbps QPSK EVM. |

### 3.2 Expandable Limits & How to Push Past Them

1. **Aggregate Bandwidth — 3× Scaling (`53.33 Msps` Simultaneous Tri-Band):**
   All three 640 MHz MRV5 DSP cores run concurrently on independent buses (`DSP0` 2.4 GHz + `DSP1` 5 GHz + `DSP2` 6 GHz). Verified simultaneously at `3 × 16.000 Msps = 48.000 Msps` with zero interference and zero RX drops.
2. **Analog Anti-Imaging Filter Selection (`RF_FILTER` 20 vs 40 MHz):**
   Because `BN +0xfc08` is a zero-order-hold (ZOH) DAC input, sampling images appear at `f ± Fs`.
   - At **`RF_FILTER = 20 MHz`** (passband ±10 MHz), the MT7976/MT7977 analog TX LPF acts as a **free hardware reconstruction filter**, suppressing ZOH aliases by **-27 dBc at ±1.75 MHz** and **-48.6 dBc at ±0.25 MHz** (verified via VNA sweep).
   - At **`RF_FILTER = 40 MHz`**, the passband opens cleanly out to **±7.5..±8.5 MHz** (useful for wideband FMCW radar and 10–15 MHz modulations).
3. **Wideband Calibration / Sounding Beyond ±8.9 MHz (`SIGGEN`):**
   `MT7996_PHY_SIGGEN_START` (`0x8308a004`) generates wideband multitone/OFDM-like signals at full channel clock — verified out to **±16.25 MHz** at BW40, and used by stock OTFIQ calibration across **160 MHz and 320 MHz** channels.
4. **4-Antenna Phased-Array / Beamforming TX (`ant_mask = 0xf`):**
   `0x830ad4d0` (`ant_mask << 24`) and `0x8300d008 + wf<<16` enable up to 4 simultaneous TX chains per band driven coherently from the same LO and `BN +0xfc08`, while per-chain `TXIQC` (`RFINTF +0x600`) and `TXFLAT` (`+0xd034..+0xd044`) are independent per `wf = 0..3`, allowing hardware per-antenna amplitude/phase weighting.
5. **Unbounded Host → DSP Continuous Streaming Rate (`0.275 Msps` → `0.55 Msps` → `17.78 Msps`):**
   The `0.275 Msps` (`1.10 MB/s`) continuous rate measured today is **purely a software artifact** of stock `W1700K_SDR_CTL` (which runs 4 PCIe MMIO ops per 32-bit word via `sdr_select()` in `kernel/w1700k_sdr/pci.c` and caps at 64 words/ioctl).
   - **Immediate 2× gain (already implemented, zero kernel changes):** `DSP_CMD_PLAY_RING_I8` packs 2 × `cs8` complex samples per 32-bit word → **`0.549 Msps` continuous**.
   - **On-DSP modulation (already implemented, zero kernel changes):** host sends raw bytes/symbols (<125 KB/s), DSP synthesizes **5.000 Msps** RF directly → **effective 5–16 Msps with <5% CTL bandwidth**.
   - **Full-rate 17.78 Msps unbounded DMA streaming (Section 5):** via the already-bound **`SDR_DMA_WM_TX` (WFDMA0 TX17)** → **`MCU_DMA0 RX0`** → **`MEM_DMA` (verified 718–852 MB/s to DSP0/1/2 DTCM!)**.

---

## 4. On-DSP Real-Time Modulators & Live Pre-Distortion (`dsp_tx.c` v2.2)

The bare-metal RV32IMAF DSP kernel compiles to **7,216 bytes** (`11%` of 64 KiB ITCM) and runs identically on DSP0, DSP1, and DSP2 with `mstatus.MIE = 0` (zero interrupt-nesting hazard). Every real-time modulator runs `rdcycle`-paced with live 4-parameter IQ/LO pre-distortion applied on every sample:

$$I_{\text{out}} = I + \lfloor (Q \cdot p_{Q14}) / 2^{14} \rfloor + b_I, \qquad Q_{\text{out}} = \lfloor (Q \cdot g_{Q14}) / 2^{14} \rfloor + b_Q$$

### Implemented DSP Commands (`struct dsp_tx_box` at DTCM `0x00200000`)

| Cmd ID | Mode | Verified Rate | Description |
| --- | --- | --- | --- |
| `1` | `DSP_CMD_BENCH` | up to 17.78 Msps | Measures exact 640 MHz cycle counts for unrolled `sw`, `lw+sw`, and `rdcycle`-paced loops |
| `2` / `3` | `PLAY_LOOP` / `PLAY_ONCE` | **up to 17.78 Msps** | Plays up to 15,296 pre-packed complex IQ samples from DTCM `0x00200100` (exact `640 MHz / period` or unthrottled) |
| `4` | `PLAY_RING` | **up to 17.78 Msps** | Lock-free 8192-sample (`32 KiB`) SPSC ring buffer (`head`/`tail`/`underruns`) for unbounded continuous IQ |
| `9` | `PLAY_RING_I8` | **up to 17.78 Msps** | 2× compressed `cs8` ring stream (2 complex samples/u32 word + live pre-distortion; **0.549 Msps** on stock kernel) |
| `5` | `LIVE_NCO` | **5.000 Msps** | 32-bit phase-accumulator complex SSB tone (`sub-Hz` resolution) with live IQ/LO pre-distortion (used by `autocal`) |
| `6` | `MOD_FMCW` | **5.000 Msps** | Continuous sawtooth or triangular quadratic-phase FMCW radar / VNA chirp sweeper |
| `7` | `MOD_GFSK` | **5.000 Msps** | Real-time GFSK/2-FSK packet modulator (BLE 1 Mbps, ESB, custom bitrate/dev/IF; host writes raw bytes only) |
| `8` | `MOD_LORA` | **5.000 Msps** | Real-time LoRa/CSS (ELRS-compatible!) modulator: SF5–SF12, arbitrary BW/OSR, preamble upchirps, sync word (`0x12`/`0x34`), 2.25 downchirp SFD, arbitrary symbol payload |
| `10` | `MOD_FM_RING` | **5.000–8.000 Msps** | Real-time NBFM/WBFM modulator from 16-bit audio ring (`2 audio samples/word`, ×160 on-DSP upsampling — 50 ksps audio takes only 100 KB/s!) |

---

## 5. Wideband Host → MT7996 → DSP Continuous Streaming Architecture

To unlock **unbounded continuous 17.78 Msps per band (71 MB/s/band, 213 MB/s tri-band)** from Linux userspace / GNU Radio / SoapySDR without any DTCM length cap:

### Verified Hardware Building Blocks Already Present
1. **Host WFDMA0 TX Ring 17 (`SDR_DMA_WM_TX`)** is **already allocated (256 descriptors × 4 KiB = 1 MiB in-flight)**, bound, and enabled in [`kernel/w1700k_sdr/dma-ring.c`](../kernel/w1700k_sdr/dma-ring.c) (`sdr_dma_tx_submit()` / `sdr_dma_tx_reap()`).
2. **`MEM_DMA` (`0x58000000`) → DSP0 / DSP1 / DSP2 DTCM** was live-verified on `10.77.0.1` for 4096-byte transfers from ULM1 patch SRAM (`0x0090d500`):
   - `→ DSP0 DTCM (0x86201000)`: **4,107 cycles @ 720 MHz = 5.70 µs = 718.1 MB/s (179.5 Msps)**
   - `→ DSP1 DTCM (0x86601000)`: **3,469 cycles @ 720 MHz = 4.82 µs = 850.1 MB/s (212.5 Msps)**
   - `→ DSP2 DTCM (0x86a01000)`: **3,462 cycles @ 720 MHz = 4.81 µs = 851.9 MB/s (213.0 Msps)**
   Every hop has **>4× bandwidth margin** over the 71.1 MB/s (17.78 Msps) per-band TX DAC rate!

### Persistent Kernel + WM Pipeline Architecture (Implemented in `--with-tx`)

```text
Userspace TX Ring (mmap or write())
   └─► w1700k_sdr.ko: W1700K_SDR_STREAM_TX ioctl (new ABI v6)
        └─► sdr_dma_tx_submit(SDR_DMA_WM_TX, 4096 B chunk)  [~1.4 GB/s PCIe Gen3 x2]
             └─► MT7996 MCU_DMA0 RX0 (WM ULM2 staging buffer, 8 × 4 KiB)
                  └─► WM polls RX0 DIDX (zero CPU payload touch!)
                       └─► MEM_DMA TX0→RX0 (4096 B in 4.8 µs = 850 MB/s)
                            └─► DSP b DTCM PLAY_RING (32 KiB) & updates box->head
                                 └─► DSP b clocks BN +0xfc08 @ exact 1..17.78 Msps!
```

*Bonus quick win in `kernel/w1700k_sdr/pci.c` (`sdr_ctl_apply_held`):* caching the active `L2_REMAP` window across consecutive words in `W1700K_SDR_CTL` (and adding a `W1700K_SDR_WRITE_SRAM` bulk ioctl) eliminates 3 redundant PCIe MMIO round-trips per word and immediately accelerates even non-DMA SRAM writes by **4–8×**.

---

## 6. Custom Full-Duplex ARM + DSP RF Tools (Live-Verified Prototypes)

Combining the AN7581's quad Cortex-A53 cores (NEON SIMD, 1 GiB RX ring, 10 GbE) with three 640 MHz MRV5 DSP cores enables full-duplex RF instruments impossible on half-duplex Wi-Fi hardware. All four tools below are implemented in [`w1700k-tx`](#8-building-flashing--on-unit-cli---with-tx) and verified live on `10.77.0.1` (ePA OFF):

### 6.1 Closed-Loop 3-Band TX LO & IQ Auto-Calibrator (`w1700k-tx autocal`)
DSP runs `LIVE_NCO` (`+1.250 MHz @ 5.000 Msps`) in on-die loopback while ARM captures simultaneous 40 Msps RX FFTs and runs 4-stage coordinate descent over `(iq_gain_q14, iq_phase_q14, i_bias, q_bias)`:
- **Band 0 (2.442 GHz):** IMRR `41.3 dB → 60.6 dB` (**+19.3 dB**), LO/DC `-26.8 → -46.8 dBc` (**-20.0 dB**)
- **Band 1 (5.180 GHz):** IMRR `40.3 dB → 45.0 dB` (+4.7 dB), LO/DC `-21.4 → -26.9 dBc`
- **Band 2 (6.105 GHz):** IMRR `52.7 dB → 57.0 dB` (**+4.3 dB**), LO/DC `-30.2 → -47.1 dBc` (**-16.9 dB**)

### 6.2 Full-Duplex Vector Loopback S21 / Response Analyzer (`w1700k-tx vna`)
DSP steps phase-coherent SSB tones across `-7..+7 MHz` (`16.0 Msps`) while ARM simultaneously computes exact single-bin Goertzel magnitude, phase, IMRR, and ZOH image power (`Band 0, BW20` measured):

| Freq (MHz) | Mag (dB) | IMRR (dB) | ZOH Image (dBc) |
| ---: | ---: | ---: | ---: |
| `-7.000` | `+69.86` | `47.2` | `-3.1` |
| `-5.250` | `+71.33` | `46.5` | `-9.1` |
| `-3.500` | `+72.08` | `49.3` | `-16.5` |
| `-1.750` | `+72.35` | `46.5` | `-27.1` |
| `+0.250` | `+72.37` | `52.8` | `-48.6` |
| `+1.750` | `+72.35` | `46.0` | `-27.1` |
| `+3.500` | `+72.06` | `47.7` | `-16.4` |
| `+5.250` | `+71.28` | `36.0` | `-9.2` |
| `+7.000` | `+69.73` | `51.2` | `-3.2` |

### 6.3 Full-Duplex FMCW Radar / Pulse-Compression Engine (`w1700k-tx radar`)
DSP0 continuously transmits phase-coherent FMCW chirps (`4.4 MHz BW`, `204.8 µs` sweep, `2,855` consecutive sweeps) while ARM simultaneously captures 40 Msps RX and performs 16,384-point Hamming-weighted FFT matched-filter dechirping:
- **Compressed Peak SNR:** **`+49.6 dB`** (~29.5 dB pulse-compression gain)
- **Peak-to-Sidelobe Ratio (PSLR):** **`23.7 dB`**
- **-3 dB Compressed Pulse Width:** **`12` RX samples (`300.0 ns`)** (scales down to `~70 ns` / `10.7 m` range resolution with 14 MHz pre-rendered DTCM chirps @ 16 Msps!)

### 6.4 Cross-Band ARM + DSP Digital Transponder / Relay (`w1700k-tx relay`)
Demonstrates a real-time multi-band digital repeater spanning 2.4 GHz and 6 GHz:
1. DSP0 transmits 1 Mbps on-DSP GFSK (`"W1700K:2.4G-TO-6G-LIVE-OK!"`) on Band 0 (2.442 GHz).
2. ARM captures 40 Msps RX, runs FM-discriminator demodulation + frame sync, and decodes the 32-byte payload (`256/256 bits`).
3. ARM re-tags the payload (`"RELAY!:..."`) and dispatches it to DSP2 (`6.105 GHz`), which synthesizes 1 Mbps GFSK in real time and verifies reception on Band 2.

### 6.5 Additional High-Value Full-Duplex Applications Unlocked
- **Bidirectional ELRS / LoRa Transceiver:** Existing `services/elrs/` demodulator on ARM + `DSP_CMD_MOD_LORA` on DSP0/1/2 (sub-millisecond turnaround, simultaneous multi-channel listen while transmitting on another hop!).
- **Cross-Band Frequency Translator / Active Repeater:** Receive 2.4 GHz ISM on Band 0 ICAP0 → ARM DDC/filter → re-transmit on 5 GHz or 6 GHz (or vice versa) in full duplex!
- **Autonomous Protocol Fuzzing & Loopback CI:** Self-test `services/droneid`, `services/elrs`, `services/esb`, and `services/sniffer` on live RF silicon with zero external signal generator and zero over-the-air radiation!

---

## 7. Standard SDR TX API Compatibility (`w1700k-tx serve` & SoapySDR)

### 7.1 Survey of How Existing SDR Tools Send TX Traffic

| Ecosystem / Tool | Native TX Transport | Sample Format | Compatibility Strategy |
| --- | --- | --- | --- |
| **GNU Radio** (`TCP Sink`, `UDP Sink`, `ZMQ PUB/PUSH`) | Raw TCP or UDP byte stream | `CF32` (`complex64`), `CS16` (`sc16`), `CS8` (`sc8`) | **Directly supported today** by `w1700k-tx serve` (`TCP/UDP :7701`) |
| **SoapySDR / SDRangel / LuaRadio / Pothos** | `SoapySDR::Device::setupStream(SOAPY_SDR_TX)` + `writeStream()` | `CF32`, `CS16`, `CS8` | **Directly supported today** in [`host/soapy/src/w1700k_soapy.cpp`](../host/soapy/src/w1700k_soapy.cpp) (`SOAPY_SDR_TX` over `:7701` IQ + `:7702` JSON control) |
| **Python / NumPy / `csdr` / `nc`** | Raw socket or JSON-line RPC | `CF32`, `CS16`, `CS8`, or JSON modulator commands | **Directly supported today** (`:7701` IQ + `:7702` JSON RPC) |

### 7.2 Implemented Network API (`w1700k-tx serve`)

- **IQ Data Plane (`TCP :7701` and `UDP :7701`):** Accepts raw interleaved `CF32`, `CS16`, or `CS8` complex samples directly from GNU Radio `TCP Sink` / `UDP Sink` or Python sockets and feeds the DSP DTCM ring (`PLAY_RING` / `PLAY_RING_I8`). Disconnecting TCP immediately disarms TX cleanly.
- **Control Plane (`TCP :7702`, newline-delimited JSON — mirroring `w1700k serve`):**
  - `{"cmd":"status"}` — returns band, LO, rate, format, mode, `samples_sent`, `underruns`
  - `{"cmd":"config","band":0,"freq_mhz":2442,"rate_msps":0.40,"format":"cs8","gain_db":0,"mode":"loopback"}`
  - `{"cmd":"tone","freq_khz":1250,"amp":600}` — live on-DSP SSB tone
  - `{"cmd":"gfsk","text":"HELLO","bitrate_kbps":1000,"dev_khz":250,"loop":1}` — live on-DSP GFSK
  - `{"cmd":"lora","sf":7,"bw_khz":500,"preamble":8,"sync_word":18,"loop":1}` — live on-DSP LoRa/CSS
  - `{"cmd":"rx_cap","band":0,"slices":16,"probe_khz":1250}` — triggers full-duplex RX measurement & returns `sig_db`, `imrr_db`, `lo_dbc`
  - `{"cmd":"stop"}` — immediately disarms TX and restores A-die/D-die registers

#### GNU Radio / Python Quick Client Example
```python
import socket, json, numpy as np

# 1. Configure Band 0 on-die loopback via JSON control plane (:7702)
def ctl(msg):
    with socket.create_connection(("10.77.0.1", 7702), timeout=5) as s:
        s.sendall((json.dumps(msg) + "\n").encode())
        return json.loads(s.recv(1024).decode())

ctl({"cmd": "config", "band": 0, "freq_mhz": 2442, "rate_msps": 0.40, "format": "cs8", "mode": "loopback"})

# 2. Stream raw complex IQ over TCP :7701 (identical to GNU Radio TCP Sink!)
fs = 400e3
t = np.arange(8000) / fs
cs8 = np.empty(16000, dtype=np.int8)
cs8[0::2] = np.round(110 * np.cos(2 * np.pi * 80e3 * t)).astype(np.int8)
cs8[1::2] = np.round(110 * np.sin(2 * np.pi * 80e3 * t)).astype(np.int8)
with socket.create_connection(("10.77.0.1", 7701), timeout=5) as iq:
    iq.sendall(cs8.tobytes())
```

### 7.3 Full-Duplex SoapySDR Integration (`host/soapy/src/w1700k_soapy.cpp`)

`driver=w1700k` now implements full-duplex `SOAPY_SDR_TX` stream and RF control methods backed by `w1700k-txd` (`:7701` TCP IQ / `:7702` JSON control) when `tx_host=<ip>` or `tx=true` is passed in device arguments (omitting `tx_host`/`tx` keeps the module strictly RX-only for backward compatibility):

1. **Capabilities (`SOAPY_SDR_TX`, channel 0):** `getFullDuplex() == true` (when RX stream service is also connected; `controller=none,service=none` enables TX-only mode), antennas `{"2.4G", "5G", "6G"}`, formats `{"CS8", "CS16", "CF32"}` (native `CS16`, full-scale `32767`), sample rates `0.05..17.78 Msps`, and digital gain `TX_DIGITAL` `[-16.0, +15.875]` dB (`0.125 dB` steps).
2. **Safety Interlock:** `tx_mode=loopback|digital` defaults strictly to `loopback` (internal A-die loopback, ePA/FEM OFF, 0 mW external). `setFrequency`/`setSampleRate`/`setGain`/`setAntenna`/`writeSetting("tx_mode", ...)` translate to `:7702` JSON `config` RPCs.
3. **Streaming:** `setupStream`/`activateStream`/`writeStream`/`deactivateStream`/`closeStream` stream raw `CS8`/`CS16`/`CF32` samples directly to `w1700k-txd`'s dedicated TX IQ thread on `:7701` (with `W1700K_SDR_STREAM_TX` + WM `MEM_DMA` ring bridge when running `--with-tx` firmware, or automatic fallback to `CTL`+`MEM_DMA`).

```sh
# Full-duplex RX + TX (loopback default, ePA OFF):
SoapySDRUtil --probe="driver=w1700k,tx_host=10.77.0.1,tx_port=7701,tx_ctl_port=7702,tx_mode=loopback"

# Pure TX without running w1700k-stream on host:
SoapySDRUtil --probe="driver=w1700k,tx_host=10.77.0.1,controller=none,service=none"
```

---

## 8. Building, Flashing & On-Unit CLI (`--with-tx`)

The TX SDR stack is an **opt-in build path** (`--with-tx` or `W1700K_TX=1`) gating both the firmware (`firmware/build.py --with-tx`: co-resident DSP TX engine + WM DMA TX bridge + guarded loopback ops) and the unit rootfs (`services/tx/`: `/usr/sbin/w1700k-txd`, `/usr/sbin/w1700k-tx`, `/etc/w1700k/tx.conf`, and dynamic Hub tile in `w1700k-hubd`). Even when installed, `TX_ENABLE=0` and `TX_MODE=loopback` keep the unit **completely silent on boot**. Default builds (`uv run build.py` / `--without-tx`) omit all TX firmware code, binaries, configs, Hub tile, and `inittab` entries completely.

```sh
# Build the --with-tx firmware + persistent rootfs & update archive (vs default RX-only `uv run build.py`):
uv run build.py firmware sdr rootfs images --with-tx

# Flash over SSH (add --no-rollback on W25N04LV 256 KiB-block NAND units):
uv run init/flash.py --rootfs --ssh --device-ip 10.77.0.1
uv run init/flash.py --rootfs --ssh --no-rollback --device-ip 10.77.0.1
```

On the unit:

```sh
# 1. Hardware benchmark (DSP vs WM vs MEM_DMA to DSP0/1/2 vs stock CTL streaming)
w1700k-tx bench -b 0

# 2. Closed-loop ARM+DSP auto-calibration (boosts IMRR up to 60.6 dB, LO to -47 dBc)
w1700k-tx autocal -b 0
w1700k-tx autocal -b 1
w1700k-tx autocal -b 2

# 3. Full-duplex Vector Loopback S21 sweep
w1700k-tx vna -b 0 --f0 -7000 --f1 7000 --steps 15

# 4. Full-duplex FMCW radar pulse compression
w1700k-tx radar -b 0 --bw 4400 --len 1024

# 5. Cross-band ARM+DSP 1 Mbps GFSK digital relay (2.4 GHz -> ARM demod -> 6 GHz TX)
w1700k-tx relay --band-a 0 --band-b 2 --text "2.4G-TO-6G-LIVE-OK!"

# 6. On-DSP real-time LoRa/CSS (ELRS-compatible SF7 500 kHz) + full-duplex RX capture
w1700k-tx tx -b 0 --mod-lora 7,500,8,0x12 --rx /tmp/lora_rx.bin --slices 64

# 7. GNU Radio / SoapySDR-compatible TX network server (loopback ePA OFF)
w1700k-tx start            # starts managed 2-thread daemon on TCP/UDP :7701 (IQ) & TCP :7702 (JSON)
w1700k-tx status
w1700k-tx stop             # stops daemon and disarms all 3 bands cleanly
```

---

## 9. Completed Integration & Bench Safety Precautions

All four TX integration milestones are now implemented and verified (strictly gated on `--with-tx` so the default build remains receive-only):

- [x] **Kernel Driver (`kernel/w1700k_sdr/` & `include/uapi/w1700k_sdr.h`):**
  - Added `W1700K_SDR_STREAM_TX` (`_IOWR('Q', 0x22, struct w1700k_sdr_stream_tx)`) capability-gated via `W1700K_SDR_CAP_STREAM_TX` (ABI v5 backward-compatible), exposing `SDR_DMA_WM_TX` (WFDMA0 TX17) to userspace for host→MT7996 TX DMA.
  - Added `struct sdr_mmio_cache` (`L2_REMAP` / `L1_REMAP` caching) across words in `sdr_ctl_apply_held()` (~4× fewer PCIe MMIO transactions per `W1700K_SDR_CTL` batch).
- [x] **Firmware (`firmware/dsp/`, `firmware/wm/`, `firmware/stream/guard.h`):**
  - Integrated co-resident DSP TX engine (`dsp_tx.h`, `DSP_WITH_TX=1`) alongside `occ.c` (`7,504 B` of `65,536 B` ITCM, disjoint DTCM mailbox `0x0080..0x00ff`, `'TX01'` capability tag at `+0x14`).
  - Added WM `MCU_DMA0 RX0` → `MEM_DMA` → DSP0/1/2 DTCM ring bridge (`tx_bridge.h`, `WM_WITH_TX=1`, mailbox `MT7996_PROBE_TXBR_*` at `0x0090ff00..0x0090ff5f`).
  - Added guarded loopback control mode (`MT7996_PROBE_OWN_WM_LOOPBACK_MAGIC = 0x4b42504c`, `'LPBK'`) in `firmware/stream/guard.h` permitting exact `AW` of `ADIE_CHAIN_EN_LOOP` (`0x40fbfbcf`) while keeping external TX, FEM/ePA pins, eFuses, CONN semaphores, MAC `ARB_SCR`, and `HAZARD` ops strictly denied.
- [x] **On-Unit Services (`services/tx/` & `services/hub/`):**
  - Split `w1700k-txd serve` into a dedicated TX IQ feeder thread (`:7701` TCP/UDP) and dedicated JSON control/RX thread (`:7702`), automatically using `W1700K_SDR_STREAM_TX` + WM TX bridge when present and falling back to `CTL`+`MEM_DMA` otherwise.
  - Added dynamic TX tile in `w1700k-hubd` / Hub SPA (shown **only** when `/usr/sbin/w1700k-tx` is installed, with prominent `INTERLOCK: LOOPBACK · ePA OFF (0 mW external)` badge and copyable SoapySDR arg string).
- [x] **Host SoapySDR (`host/soapy/src/w1700k_soapy.cpp`):**
  - Implemented full-duplex `SOAPY_SDR_TX` stream & RF control methods backed by `w1700k-txd` (`:7701` / `:7702`), defaulting strictly to `tx_mode=loopback`.

### External Antenna TX Precautions (Future Bench Testing Only)

- Never enable external TX into an open u.FL connector — always terminate with a 50 Ω dummy load or ≥30 dB attenuator into a spectrum analyzer.
- Transition A-die `0x010` from `ADIE_CHAIN_EN_LOOP` (`0x40fbfbcf`) to `ADIE_CHAIN_EN_TX` and enable FEM/ePA (`MT7976 TOP 0x744` WF field `= 3`, `MT7977 TOP 0x4a8` WF bit) starting at **minimum digital gain (`-16 dB`, `0x8308fd34 = 0x80808000`)** and minimum PA index, monitoring die temperature continuously.
