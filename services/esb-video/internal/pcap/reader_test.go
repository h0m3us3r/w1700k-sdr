package pcap

import (
	"bytes"
	"encoding/binary"
	"encoding/hex"
	"testing"
)

func buildTestPCAP(frames [][]byte) []byte {
	var buf bytes.Buffer
	// 24-byte global header (LE, v2.4, snap=65535, linktype=147)
	_ = binary.Write(&buf, binary.LittleEndian, uint32(MagicMicroLE))
	_ = binary.Write(&buf, binary.LittleEndian, uint16(2))
	_ = binary.Write(&buf, binary.LittleEndian, uint16(4))
	_ = binary.Write(&buf, binary.LittleEndian, int32(0))
	_ = binary.Write(&buf, binary.LittleEndian, uint32(0))
	_ = binary.Write(&buf, binary.LittleEndian, uint32(65535))
	_ = binary.Write(&buf, binary.LittleEndian, uint32(LinkTypeUser0))

	for i, f := range frames {
		_ = binary.Write(&buf, binary.LittleEndian, uint32(3708))
		_ = binary.Write(&buf, binary.LittleEndian, uint32(1000*(i+1)))
		_ = binary.Write(&buf, binary.LittleEndian, uint32(len(f)))
		_ = binary.Write(&buf, binary.LittleEndian, uint32(len(f)))
		buf.Write(f)
	}
	return buf.Bytes()
}

func TestParseRealFrames(t *testing.T) {
	// Real captured ShockBurst 32B video packet (flags=0x11)
	rawSB, err := hex.DecodeString("0117051100b8a1025eaf20005695a9a9cf00d3a00231e590213f31e011d6a7e132103339ea4fad3e08ca032370474cf527da")
	if err != nil {
		t.Fatal(err)
	}
	// Real captured FHSS 31B ESB NO_ACK sync packet (flags=0x1b)
	rawESB, err := hex.DecodeString("0136051b03b3a10238791f005695a9a9cf000fa5a51400ebff0599c2010103800909002351e6251900391109000000340c")
	if err != nil {
		t.Fatal(err)
	}
	// Real captured Logitech Unifying 5B keepalive (flags=0x13)
	rawHID, err := hex.DecodeString("014f051303c9a10260aa05004a579fff0800004000219f")
	if err != nil {
		t.Fatal(err)
	}

	stream := buildTestPCAP([][]byte{rawSB, rawESB, rawHID})
	reader, err := NewReader(bytes.NewReader(stream))
	if err != nil {
		t.Fatalf("NewReader failed: %v", err)
	}
	if reader.Header().LinkType != LinkTypeUser0 {
		t.Fatalf("expected linktype %d, got %d", LinkTypeUser0, reader.Header().LinkType)
	}

	p1, err := reader.Next()
	if err != nil {
		t.Fatalf("read p1: %v", err)
	}
	if p1.Channel != 23 || p1.FreqMHz != 2423 || p1.Address != "56:95:a9:a9:cf" {
		t.Fatalf("unexpected p1 meta: ch=%d freq=%d addr=%s", p1.Channel, p1.FreqMHz, p1.Address)
	}
	if p1.IsESB || p1.PayloadLen != 32 || p1.RSSI != -72 || p1.Noise != -95 || p1.SNR != 23 {
		t.Fatalf("unexpected p1 fields: isESB=%v plen=%d rssi=%d noise=%d snr=%d", p1.IsESB, p1.PayloadLen, p1.RSSI, p1.Noise, p1.SNR)
	}
	if p1.Decoded.Kind != "video_burst" || p1.Decoded.Seq == nil || *p1.Decoded.Seq != 0xa7 {
		t.Fatalf("unexpected p1 decode: %+v", p1.Decoded)
	}

	p2, err := reader.Next()
	if err != nil {
		t.Fatalf("read p2: %v", err)
	}
	if p2.Channel != 54 || !p2.IsESB || !p2.NoAck || p2.PayloadLen != 31 || p2.PID != 3 {
		t.Fatalf("unexpected p2 fields: ch=%d isESB=%v noAck=%v plen=%d pid=%d", p2.Channel, p2.IsESB, p2.NoAck, p2.PayloadLen, p2.PID)
	}
	if p2.Decoded.Kind != "fhss_sync" || p2.Decoded.DirType != "0x1400" || p2.Decoded.Seq == nil || *p2.Decoded.Seq != 0x99 {
		t.Fatalf("unexpected p2 decode: %+v", p2.Decoded)
	}

	p3, err := reader.Next()
	if err != nil {
		t.Fatalf("read p3: %v", err)
	}
	if p3.Channel != 79 || !p3.IsESB || p3.NoAck || p3.Address != "4a:57:9f:ff:08" || p3.Decoded.Kind != "hid_keepalive" {
		t.Fatalf("unexpected p3: %+v", p3)
	}
	if !p1.Rate2Mbps || p1.CRCLen != 2 || !p1.CRCOK {
		t.Fatalf("expected p1 2Mbps CRC16 CRCOK, got rate2M=%v crcLen=%d crcOK=%v", p1.Rate2Mbps, p1.CRCLen, p1.CRCOK)
	}
}

func TestRateCodeAndCRC8Flags(t *testing.T) {
	// 1 Mbps CRC-8 ESB packet WITH have_dbm (flags=0x12, rate_code=0x01, addr_len=6 clamped to 5, ext9=1 at raw[17])
	raw1M, err := hex.DecodeString("0128061201c0a10100420200112233445501abcd")
	if err != nil {
		t.Fatal(err)
	}
	// 2 Mbps CRC-16 ESB packet WITHOUT have_dbm (flags=0x03, rate_code=0x02)
	raw2MNoDBM, err := hex.DecodeString("0128050301c0a10234120200112233445500abcd")
	if err != nil {
		t.Fatal(err)
	}
	p1, err := ParseESBFrame(raw1M)
	if err != nil {
		t.Fatal(err)
	}
	if p1.Rate2Mbps || p1.CRCLen != 1 || !p1.CRCOK || p1.AddrLen != 5 || p1.Address != "11:22:33:44:55" {
		t.Fatalf("unexpected 1M CRC8 parse: rate2M=%v crcLen=%d crcOK=%v addrLen=%d addr=%s",
			p1.Rate2Mbps, p1.CRCLen, p1.CRCOK, p1.AddrLen, p1.Address)
	}
	p2, err := ParseESBFrame(raw2MNoDBM)
	if err != nil {
		t.Fatal(err)
	}
	if !p2.Rate2Mbps || p2.CRCLen != 2 || !p2.CRCOK {
		t.Fatalf("unexpected 2M no-dBm parse: rate2M=%v crcLen=%d crcOK=%v", p2.Rate2Mbps, p2.CRCLen, p2.CRCOK)
	}
}
