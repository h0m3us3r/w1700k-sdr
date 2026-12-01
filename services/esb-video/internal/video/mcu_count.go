package video

// Fast Annex K 4:2:0 JPEG Huffman MCU counter (8-bit LUT + 64-bit bit reservoir)
// and exact bit-level lossless 4:2:0 MCU splicer (zero IDCT/FDCT, zero re-compression).

type huffTable struct {
	lutSym  [256]uint8
	lutLen  [256]uint8 // 1..8 for codes <= 8 bits, 0 if code > 8 bits
	maxCode [17]int32
	valPtr  [17]int32
	syms    []uint8
	encCode [12]uint16 // canonical encode lookup for DC symbols 0..11
	encLen  [12]uint8
}

func buildHuffTable(counts [16]uint8, syms []uint8) huffTable {
	var t huffTable
	t.syms = syms
	var code int32
	var idx int32
	for bits := 1; bits <= 16; bits++ {
		c := int32(counts[bits-1])
		if c == 0 {
			t.maxCode[bits] = -1
		} else {
			t.valPtr[bits] = idx - code
			for k := int32(0); k < c; k++ {
				sym := syms[idx+k]
				curCode := code + k
				if int(sym) < len(t.encLen) && t.encLen[sym] == 0 {
					t.encCode[sym] = uint16(curCode)
					t.encLen[sym] = uint8(bits)
				}
				if bits <= 8 {
					shift := uint(8 - bits)
					base := int(curCode) << shift
					fill := 1 << shift
					for f := 0; f < fill; f++ {
						t.lutSym[base+f] = sym
						t.lutLen[base+f] = uint8(bits)
					}
				}
			}
			code += c
			t.maxCode[bits] = code - 1
			idx += c
		}
		code <<= 1
	}
	return t
}

var (
	huffDCLum = buildHuffTable(
		[16]uint8{0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0},
		[]uint8{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11},
	)
	huffDCChr = buildHuffTable(
		[16]uint8{0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0},
		[]uint8{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11},
	)
	huffACLum = buildHuffTable(
		[16]uint8{0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d},
		[]uint8{
			0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
			0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
			0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
			0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
			0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
			0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
			0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
			0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
			0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
			0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
			0xf9, 0xfa,
		},
	)
	huffACChr = buildHuffTable(
		[16]uint8{0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77},
		[]uint8{
			0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
			0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
			0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
			0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
			0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
			0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
			0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
			0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
			0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
			0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
			0xf9, 0xfa,
		},
	)
)

type bitReader struct {
	data         []byte
	bytePos      int
	bitBuf       uint64
	nBits        int
	bitsConsumed int
	eof          bool
}

func (br *bitReader) refill() {
	for br.nBits <= 56 && !br.eof {
		if br.bytePos >= len(br.data) {
			br.eof = true
			return
		}
		b := br.data[br.bytePos]
		br.bytePos++
		if b == 0xff {
			if br.bytePos < len(br.data) && br.data[br.bytePos] == 0x00 {
				br.bytePos++
			} else {
				// Hit a JPEG marker -> end of entropy scan
				br.bytePos--
				br.eof = true
				return
			}
		}
		br.bitBuf = (br.bitBuf << 8) | uint64(b)
		br.nBits += 8
	}
}

func (br *bitReader) skipBits(n int) bool {
	if br.nBits < n {
		br.refill()
		if br.nBits < n {
			return false
		}
	}
	br.nBits -= n
	br.bitsConsumed += n
	return true
}

func (br *bitReader) readBits(n int) (int, bool) {
	if n == 0 {
		return 0, true
	}
	if br.nBits < n {
		br.refill()
		if br.nBits < n {
			return 0, false
		}
	}
	br.nBits -= n
	br.bitsConsumed += n
	mask := (uint64(1) << uint(n)) - 1
	return int((br.bitBuf >> uint(br.nBits)) & mask), true
}

func (br *bitReader) decodeHuff(t *huffTable) (int, bool) {
	if br.nBits < 16 && !br.eof {
		br.refill()
	}
	if br.nBits >= 8 {
		idx := byte(br.bitBuf >> uint(br.nBits-8))
		if l := int(t.lutLen[idx]); l != 0 {
			br.nBits -= l
			br.bitsConsumed += l
			return int(t.lutSym[idx]), true
		}
	}
	var code int32
	for bits := 1; bits <= 16; bits++ {
		if br.nBits == 0 {
			if br.eof {
				return -1, false
			}
			br.refill()
			if br.nBits == 0 {
				return -1, false
			}
		}
		br.nBits--
		br.bitsConsumed++
		bit := int32((br.bitBuf >> uint(br.nBits)) & 1)
		code = (code << 1) | bit
		if t.maxCode[bits] >= 0 && code <= t.maxCode[bits] {
			idx := int(t.valPtr[bits] + code)
			if idx >= 0 && idx < len(t.syms) {
				return int(t.syms[idx]), true
			}
			return -2, false
		}
	}
	return -2, false
}

func (br *bitReader) remainingBits() int {
	rem := br.nBits
	for i := br.bytePos; i < len(br.data); i++ {
		if br.data[i] == 0xff {
			if i+1 < len(br.data) && br.data[i+1] == 0x00 {
				rem += 8
				i++
				continue
			}
			break
		}
		rem += 8
	}
	return rem
}

// CountCleanMCUs420 parses a Baseline 4:2:0 JPEG entropy-coded slice (with standard Annex K tables)
// and returns:
//   - mcus: number of complete valid 4:2:0 MCUs decoded (each = 4 Y + 1 Cb + 1 Cr blocks)
//   - remBits: remaining unconsumed bits in the slice after the last complete MCU
//   - invalid: true if a syntax/Huffman/block-overflow error occurred before EOF
func CountCleanMCUs420(data []byte, maxMCUs int) (mcus int, remBits int, invalid bool) {
	br := bitReader{data: data}
	var dcY, dcCb, dcCr int

	for maxMCUs <= 0 || mcus < maxMCUs {
		savedByte := br.bytePos
		savedBuf := br.bitBuf
		savedN := br.nBits
		savedConsumed := br.bitsConsumed
		savedEOF := br.eof

		for bi := 0; bi < 6; bi++ {
			dcTbl := &huffDCChr
			acTbl := &huffACChr
			if bi < 4 {
				dcTbl = &huffDCLum
				acTbl = &huffACLum
			}

			s, ok := br.decodeHuff(dcTbl)
			if !ok {
				br.bytePos, br.bitBuf, br.nBits, br.bitsConsumed, br.eof = savedByte, savedBuf, savedN, savedConsumed, savedEOF
				return mcus, br.remainingBits(), s == -2
			}
			if s > 11 {
				br.bytePos, br.bitBuf, br.nBits, br.bitsConsumed, br.eof = savedByte, savedBuf, savedN, savedConsumed, savedEOF
				return mcus, br.remainingBits(), true
			}
			rawDC, ok := br.readBits(s)
			if !ok {
				br.bytePos, br.bitBuf, br.nBits, br.bitsConsumed, br.eof = savedByte, savedBuf, savedN, savedConsumed, savedEOF
				return mcus, br.remainingBits(), false
			}
			diff := extendSign(rawDC, s)
			if bi < 4 {
				dcY += diff
				if dcY < -260 || dcY > 260 {
					br.bytePos, br.bitBuf, br.nBits, br.bitsConsumed, br.eof = savedByte, savedBuf, savedN, savedConsumed, savedEOF
					return mcus, br.remainingBits(), true
				}
			} else if bi == 4 {
				dcCb += diff
				if dcCb < -200 || dcCb > 200 {
					br.bytePos, br.bitBuf, br.nBits, br.bitsConsumed, br.eof = savedByte, savedBuf, savedN, savedConsumed, savedEOF
					return mcus, br.remainingBits(), true
				}
			} else {
				dcCr += diff
				if dcCr < -200 || dcCr > 200 {
					br.bytePos, br.bitBuf, br.nBits, br.bitsConsumed, br.eof = savedByte, savedBuf, savedN, savedConsumed, savedEOF
					return mcus, br.remainingBits(), true
				}
			}

			k := 1
			for k < 64 {
				rs, ok := br.decodeHuff(acTbl)
				if !ok {
					br.bytePos, br.bitBuf, br.nBits, br.bitsConsumed, br.eof = savedByte, savedBuf, savedN, savedConsumed, savedEOF
					return mcus, br.remainingBits(), rs == -2
				}
				if rs == 0x00 { // EOB
					break
				}
				run := rs >> 4
				sz := rs & 0x0f
				k += run
				if k >= 64 {
					br.bytePos, br.bitBuf, br.nBits, br.bitsConsumed, br.eof = savedByte, savedBuf, savedN, savedConsumed, savedEOF
					return mcus, br.remainingBits(), true
				}
				if sz > 0 && !br.skipBits(sz) {
					br.bytePos, br.bitBuf, br.nBits, br.bitsConsumed, br.eof = savedByte, savedBuf, savedN, savedConsumed, savedEOF
					return mcus, br.remainingBits(), false
				}
				k++
			}
		}
		mcus++
	}
	return mcus, br.remainingBits(), false
}

func extendSign(v, s int) int {
	if s == 0 {
		return 0
	}
	if v < (1 << uint(s-1)) {
		return v - (1 << uint(s)) + 1
	}
	return v
}

type bitWriter struct {
	out    []byte
	bitBuf uint64
	nBits  int
}

func (bw *bitWriter) writeBits(v uint64, n int) {
	if n == 0 {
		return
	}
	mask := (uint64(1) << uint(n)) - 1
	bw.bitBuf = (bw.bitBuf << uint(n)) | (v & mask)
	bw.nBits += n
	for bw.nBits >= 8 {
		bw.nBits -= 8
		b := byte((bw.bitBuf >> uint(bw.nBits)) & 0xff)
		bw.out = append(bw.out, b)
		if b == 0xff {
			bw.out = append(bw.out, 0x00)
		}
	}
}

func (bw *bitWriter) flush() {
	if bw.nBits > 0 {
		pad := 8 - bw.nBits
		bw.writeBits((uint64(1)<<uint(pad))-1, pad)
	}
}

func (bw *bitWriter) writeDC(t *huffTable, diff int) bool {
	if diff < -2047 || diff > 2047 {
		return false
	}
	absVal := diff
	if absVal < 0 {
		absVal = -absVal
	}
	cat := 0
	for tmp := absVal; tmp > 0; tmp >>= 1 {
		cat++
	}
	if cat > 11 || t.encLen[cat] == 0 {
		return false
	}
	bw.writeBits(uint64(t.encCode[cat]), int(t.encLen[cat]))
	if cat > 0 {
		val := diff
		if diff < 0 {
			val = diff + (1 << uint(cat)) - 1
		}
		bw.writeBits(uint64(val), cat)
	}
	return true
}

// copyUnstuffedBitRange copies unstuffed entropy bits [startBit, endBit) from JPEG scan data into bw.
func copyUnstuffedBitRange(bw *bitWriter, data []byte, startBit, endBit int) bool {
	if startBit >= endBit {
		return startBit == endBit
	}
	bitPos := 0
	for i := 0; i < len(data) && bitPos < endBit; i++ {
		b := data[i]
		if b == 0xff {
			if i+1 < len(data) && data[i+1] == 0x00 {
				i++
			} else {
				break
			}
		}
		nextBitPos := bitPos + 8
		if nextBitPos <= startBit {
			bitPos = nextBitPos
			continue
		}
		lo := 0
		if startBit > bitPos {
			lo = startBit - bitPos
		}
		hi := 8
		if endBit < nextBitPos {
			hi = endBit - bitPos
		}
		cnt := hi - lo
		shift := uint(8 - hi)
		bw.writeBits(uint64(b>>shift), cnt)
		bitPos = nextBitPos
	}
	return bitPos >= endBit
}

func skipACBlock(br *bitReader, acTbl *huffTable) bool {
	k := 1
	for k < 64 {
		rs, ok := br.decodeHuff(acTbl)
		if !ok {
			return false
		}
		if rs == 0x00 {
			return true
		}
		run := rs >> 4
		sz := rs & 0x0f
		k += run
		if k >= 64 {
			return false
		}
		if sz > 0 && !br.skipBits(sz) {
			return false
		}
		k++
	}
	return true
}

func parseMCUsTrackDC(data []byte, count int) (endBit, dcY, dcCb, dcCr int, ok bool) {
	br := bitReader{data: data}
	for m := 0; m < count; m++ {
		for y := 0; y < 4; y++ {
			s, good := br.decodeHuff(&huffDCLum)
			if !good || s > 11 {
				return 0, 0, 0, 0, false
			}
			raw, good := br.readBits(s)
			if !good {
				return 0, 0, 0, 0, false
			}
			dcY += extendSign(raw, s)
			if !skipACBlock(&br, &huffACLum) {
				return 0, 0, 0, 0, false
			}
		}
		// Cb
		s, good := br.decodeHuff(&huffDCChr)
		if !good || s > 11 {
			return 0, 0, 0, 0, false
		}
		raw, good := br.readBits(s)
		if !good {
			return 0, 0, 0, 0, false
		}
		dcCb += extendSign(raw, s)
		if !skipACBlock(&br, &huffACChr) {
			return 0, 0, 0, 0, false
		}
		// Cr
		s, good = br.decodeHuff(&huffDCChr)
		if !good || s > 11 {
			return 0, 0, 0, 0, false
		}
		raw, good = br.readBits(s)
		if !good {
			return 0, 0, 0, 0, false
		}
		dcCr += extendSign(raw, s)
		if !skipACBlock(&br, &huffACChr) {
			return 0, 0, 0, 0, false
		}
	}
	return br.bitsConsumed, dcY, dcCb, dcCr, true
}

// SpliceMCUs420 losslessly splices MCUs [0 .. splitMCU-1] from newPref with MCUs [splitMCU .. totalMCUs-1]
// from prevRow directly at the Huffman bitstream level (adjusting only the 3 DC predictors of MCU splitMCU).
// Zero IDCT, zero FDCT, zero re-quantization loss, and zero image allocations.
func SpliceMCUs420(newPref, prevRow []byte, splitMCU, totalMCUs int) ([]byte, bool) {
	if splitMCU <= 0 || splitMCU >= totalMCUs || len(newPref) == 0 || len(prevRow) == 0 {
		return nil, false
	}

	// 1. Parse MCUs [0..splitMCU-1] of newPref to find exact bit boundary and ending DC predictors.
	newEndBit, newY, newCb, newCr, ok := parseMCUsTrackDC(newPref, splitMCU)
	if !ok {
		return nil, false
	}

	// 2. Parse prevRow up to splitMCU, tracking its DC predictors, then parse boundary MCU splitMCU
	//    and all remaining MCUs [splitMCU+1..totalMCUs-1].
	br := bitReader{data: prevRow}
	var oldY, oldCb, oldCr int
	for m := 0; m < splitMCU; m++ {
		for y := 0; y < 4; y++ {
			s, good := br.decodeHuff(&huffDCLum)
			if !good || s > 11 {
				return nil, false
			}
			raw, good := br.readBits(s)
			if !good {
				return nil, false
			}
			oldY += extendSign(raw, s)
			if !skipACBlock(&br, &huffACLum) {
				return nil, false
			}
		}
		s, good := br.decodeHuff(&huffDCChr)
		if !good || s > 11 {
			return nil, false
		}
		raw, good := br.readBits(s)
		if !good {
			return nil, false
		}
		oldCb += extendSign(raw, s)
		if !skipACBlock(&br, &huffACChr) {
			return nil, false
		}
		s, good = br.decodeHuff(&huffDCChr)
		if !good || s > 11 {
			return nil, false
		}
		raw, good = br.readBits(s)
		if !good {
			return nil, false
		}
		oldCr += extendSign(raw, s)
		if !skipACBlock(&br, &huffACChr) {
			return nil, false
		}
	}

	// Boundary MCU (index = splitMCU): capture its 3 DC diffs + exact bit spans for AC & Y1..Y3.
	sY0, good := br.decodeHuff(&huffDCLum)
	if !good || sY0 > 11 {
		return nil, false
	}
	rawY0, good := br.readBits(sY0)
	if !good {
		return nil, false
	}
	diffY0 := extendSign(rawY0, sY0)
	y0ACStart := br.bitsConsumed
	if !skipACBlock(&br, &huffACLum) {
		return nil, false
	}
	// Y1, Y2, Y3 are relative to Y0 -> copy their entire DC+AC bitstream verbatim!
	for y := 1; y < 4; y++ {
		sy, good := br.decodeHuff(&huffDCLum)
		if !good || sy > 11 || !br.skipBits(sy) || !skipACBlock(&br, &huffACLum) {
			return nil, false
		}
	}
	y123End := br.bitsConsumed

	// Cb DC + AC
	sCb, good := br.decodeHuff(&huffDCChr)
	if !good || sCb > 11 {
		return nil, false
	}
	rawCb, good := br.readBits(sCb)
	if !good {
		return nil, false
	}
	diffCb := extendSign(rawCb, sCb)
	cbACStart := br.bitsConsumed
	if !skipACBlock(&br, &huffACChr) {
		return nil, false
	}
	cbACEnd := br.bitsConsumed

	// Cr DC + AC
	sCr, good := br.decodeHuff(&huffDCChr)
	if !good || sCr > 11 {
		return nil, false
	}
	rawCr, good := br.readBits(sCr)
	if !good {
		return nil, false
	}
	diffCr := extendSign(rawCr, sCr)
	crACStart := br.bitsConsumed
	if !skipACBlock(&br, &huffACChr) {
		return nil, false
	}

	// Remaining MCUs [splitMCU+1 .. totalMCUs-1]: copy verbatim right after Cr AC!
	for m := splitMCU + 1; m < totalMCUs; m++ {
		for y := 0; y < 4; y++ {
			sy, good := br.decodeHuff(&huffDCLum)
			if !good || sy > 11 || !br.skipBits(sy) || !skipACBlock(&br, &huffACLum) {
				return nil, false
			}
		}
		for c := 0; c < 2; c++ {
			sc, good := br.decodeHuff(&huffDCChr)
			if !good || sc > 11 || !br.skipBits(sc) || !skipACBlock(&br, &huffACChr) {
				return nil, false
			}
		}
	}
	tailEndBit := br.bitsConsumed

	// Guard against implausible chroma/luma DC jumps across a splice point (prevents neon pink/cyan bars).
	if dY := oldY - newY; dY < -260 || dY > 260 {
		return nil, false
	}
	if dCb := oldCb - newCb; dCb < -160 || dCb > 160 {
		return nil, false
	}
	if dCr := oldCr - newCr; dCr < -160 || dCr > 160 {
		return nil, false
	}

	// 3. Emit the lossless spliced entropy bitstream!
	bw := bitWriter{out: make([]byte, 0, len(prevRow)+16)}
	if !copyUnstuffedBitRange(&bw, newPref, 0, newEndBit) {
		return nil, false
	}
	if !bw.writeDC(&huffDCLum, diffY0+(oldY-newY)) {
		return nil, false
	}
	if !copyUnstuffedBitRange(&bw, prevRow, y0ACStart, y123End) {
		return nil, false
	}
	if !bw.writeDC(&huffDCChr, diffCb+(oldCb-newCb)) {
		return nil, false
	}
	if !copyUnstuffedBitRange(&bw, prevRow, cbACStart, cbACEnd) {
		return nil, false
	}
	if !bw.writeDC(&huffDCChr, diffCr+(oldCr-newCr)) {
		return nil, false
	}
	if !copyUnstuffedBitRange(&bw, prevRow, crACStart, tailEndBit) {
		return nil, false
	}
	bw.flush()
	return bw.out, true
}
