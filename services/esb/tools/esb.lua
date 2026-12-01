-- SPDX-License-Identifier: MIT
-- Wireshark dissector for w1700k-esbd's PCAP pseudo-header (esb/src/esb_capture.c).
-- The capture is DLT_USER0 (147). Point Wireshark at this file:
--   Wireshark: Help > About > Folders > "Personal Lua Plugins", drop esb.lua there,
--     then Analyze > Reload Lua Plugins. It binds to DLT_USER0 automatically.
--   tshark:    tshark -X lua_script:esb/tools/esb.lua -r capture.pcap
-- If another DLT_USER0 dissector is already bound, set:
--   Preferences > Protocols > DLT_USER > Encapsulations Table: DLT=147 -> payload "esb".

local esb = Proto("esb", "nRF24 Enhanced ShockBurst / XN297")

local f_ver   = ProtoField.uint8 ("esb.version",     "Version")
local f_ch    = ProtoField.uint8 ("esb.channel",     "RF channel")
local f_freq  = ProtoField.string("esb.freq",        "Frequency")
local f_alen  = ProtoField.uint8 ("esb.addr_len",    "Address length")
local f_flags = ProtoField.uint8 ("esb.flags",       "Flags", base.HEX)
local f_crc16 = ProtoField.bool  ("esb.crc16",       "CRC-16")
local f_enh   = ProtoField.bool  ("esb.enhanced",    "Enhanced ShockBurst")
local f_xn    = ProtoField.bool  ("esb.xn297",       "XN297")
local f_noack = ProtoField.bool  ("esb.no_ack",      "No-ACK")
local f_dbm   = ProtoField.bool  ("esb.rssi_is_dbm", "RSSI/Noise in dBm")
local f_ext9  = ProtoField.bool  ("esb.ext9",        "Extended 9-bit header (257-bit)")
local f_pid   = ProtoField.uint8 ("esb.pid",         "PID")
local f_rssi  = ProtoField.int8  ("esb.rssi",        "RSSI")
local f_noise = ProtoField.int8  ("esb.noise",       "Noise")
local f_rate  = ProtoField.uint8 ("esb.rate",        "Data rate", base.DEC,
                                  {[0]="250 kbps", [1]="1 Mbps", [2]="2 Mbps"})
local f_crc   = ProtoField.uint16("esb.crc",         "CRC", base.HEX)
local f_plen  = ProtoField.uint16("esb.payload_len", "Payload length")
local f_addr  = ProtoField.bytes ("esb.addr",        "Address")
local f_pay   = ProtoField.bytes ("esb.payload",     "Payload")

esb.fields = { f_ver, f_ch, f_freq, f_alen, f_flags, f_crc16, f_enh, f_xn, f_noack,
               f_dbm, f_ext9, f_pid, f_rssi, f_noise, f_rate, f_crc, f_plen, f_addr, f_pay }

function esb.dissector(buf, pinfo, tree)
	if buf:len() < 18 then return end
	pinfo.cols.protocol = "ESB"
	local t = tree:add(esb, buf(0, buf:len()))
	t:add(f_ver,  buf(0, 1))
	local ch = buf(1, 1):uint()
	t:add(f_ch,   buf(1, 1))
	t:add(f_freq, buf(1, 1), string.format("%d MHz", 2400 + ch))
	local alen = buf(2, 1):uint()
	if alen > 5 then alen = 5 end
	t:add(f_alen, buf(2, 1))
	local flags = buf(3, 1):uint()
	local ft = t:add(f_flags, buf(3, 1))
	ft:add(f_crc16, buf(3, 1), (flags & 0x01) ~= 0)
	ft:add(f_enh,   buf(3, 1), (flags & 0x02) ~= 0)
	ft:add(f_xn,    buf(3, 1), (flags & 0x04) ~= 0)
	ft:add(f_noack, buf(3, 1), (flags & 0x08) ~= 0)
	ft:add(f_dbm,   buf(3, 1), (flags & 0x10) ~= 0)
	ft:add(f_ext9,  buf(3, 1), (flags & 0x20) ~= 0)
	local unit = ((flags & 0x10) ~= 0) and "dBm" or "dBFS"
	t:add(f_pid,  buf(4, 1))
	t:add(f_rssi, buf(5, 1)):append_text(" " .. unit)
	t:add(f_noise, buf(6, 1)):append_text(" " .. unit)
	t:add(f_rate, buf(7, 1))
	t:add_le(f_crc,  buf(8, 2))
	local plen = buf(10, 2):le_uint()
	t:add_le(f_plen, buf(10, 2))
	local addr = ""
	if alen > 0 then
		t:add(f_addr, buf(12, alen))
		addr = buf(12, alen):bytes():tohex()
	end
	if buf:len() >= 18 + plen and plen > 0 then
		t:add(f_pay, buf(18, plen))
	end
	pinfo.cols.info = string.format("ch %d  addr %s  %s  pid %d  len %d", ch, addr,
		({[0]="250k", [1]="1M", [2]="2M"})[buf(7, 1):uint()] or "?", buf(4, 1):uint(), plen)
end

DissectorTable.get("wtap_encap"):add(wtap_encap.USER0, esb)
