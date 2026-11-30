# KISS FFT (vendored)

The burst detector's 64-point transform (`sniffer/src/detect.c`) and the OFDM receiver's
(`sniffer/src/ofdm.c`) are Mark Borgerding's KISS FFT, unmodified:

| | |
|---|---|
| Upstream | https://github.com/mborgerding/kissfft |
| Release | 131.1.0 |
| Commit | `8f47a67f595a6641c566087bf5277034be64f24d` |
| License | BSD-3-Clause (`COPYING` here, `LICENSES/BSD-3-Clause` at the top) |
| Files | `kiss_fft.c`, `kiss_fft.h`, `_kiss_fft_guts.h`, `kiss_fft_log.h`, `COPYING` |

It is built as single-precision floating point (its default), with no SIMD option set.
`tests/test_sniffer_parts.py` holds every file to the release's SHA-256, so a change here is a
change of release: replace the files, then the hashes and this table.

Why a vendored transform and not a library: the unit's programs are static musl binaries built
by `platform/linux/` with nothing but the C library, and a transform of 64 points is all that
is needed; KISS FFT is two files and has been stable for years.
