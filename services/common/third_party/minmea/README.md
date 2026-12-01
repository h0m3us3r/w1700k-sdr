# minmea (vendored)

The sentences of the unit's GPS receiver (`sniffer/src/gps.c`) are checked and taken apart by
Kosma Moczek's minmea, unmodified:

| | |
|---|---|
| Upstream | https://github.com/kosma/minmea |
| Release | v1.0.0 |
| Commit | `a8745af0462870c1297fa4b8ee1ce13192485c3c` |
| License | MIT, by the author's grant (`LICENSE.grants`, `LICENSE.MIT`; its own notice, `COPYING`, is the WTFPL) |
| Files | `minmea.c`, `minmea.h`, `COPYING`, `LICENSE.MIT`, `LICENSE.grants` |

`tests/test_sniffer_parts.py` holds every file to the release's SHA-256, so a change here is
a change of release: replace the files, then the hashes and this table.

What is used of it: the check of a sentence and its checksum, the kind of sentence, and the
fields of RMC, GGA, GSA and GST as numbers. What is not: its conversion of a coordinate to
degrees, which is in single precision, whose steps at these numbers are half a metre to a metre
and a half; `gps.c` divides the same two integers in double precision.

A number is held as a 32-bit integer and a scale, so a coordinate keeps ten digits where they
are less than 2147483648 and nine where they are not: a hundred-thousandth of a minute, under
two centimetres. A receiver that sends a sixth decimal has it dropped north of 21 degrees
(`tests/test_sniffer_gps.py`); the unit's own sends four.
