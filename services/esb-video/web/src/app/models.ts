export interface SourceStatus {
  address: string;
  mode: string;
  connected: boolean;
  last_error?: string;
  connected_at?: string;
  reconnects: number;
  link_type?: number;
}

export interface PeerCluster {
  label: string;
  packet_count: number;
  avg_rssi: number;
  min_rssi: number;
  max_rssi: number;
  dir_types?: string[];
}

export interface DeviceSummary {
  id: string;
  display_addr: string;
  addresses: string[];
  addr_len: number;
  category: 'video_tx' | 'hid' | 'other' | 'noise' | string;
  confidence: number;
  is_video_tx: boolean;
  reasons: string[];
  active_mode: string;
  total_packets: number;
  total_bytes: number;
  packets_per_sec: number;
  bytes_per_sec: number;
  peak_pps: number;
  avg_payload_len: number;
  max_payload_len: number;
  large_payload_pct: number;
  no_ack_or_sb_pct: number;
  channels: number[];
  channel_counts: Record<string, number>;
  current_channel: number;
  current_freq_mhz: number;
  min_rssi: number;
  avg_rssi: number;
  max_rssi: number;
  avg_noise: number;
  avg_snr: number;
  mode_counts: Record<string, number>;
  peers?: PeerCluster[];
  first_seen: string;
  last_seen: string;
}

export interface ThroughputPoint {
  ts: number;
  matched_pps: number;
  matched_kbps: number;
  filtered_pps: number;
}

export interface StatsSnapshot {
  total_packets: number;
  matched_packets: number;
  filtered_packets: number;
  matched_bytes: number;
  video_tx_devices: number;
  filtered_hid_devices: number;
  filtered_other_devices: number;
  filtered_noise_devices: number;
  channel_activity: Record<string, number>;
  history: ThroughputPoint[];
}

export interface VideoStats {
  has_video: boolean;
  frames_decoded: number;
  fps: number;
  video_packets: number;
  audio_packets: number;
  packet_loss_pct: number;
  last_frame_bytes: number;
  last_slices: number;
  quality_byte?: number;
  aligned_mode?: string;
  width: number;
  height: number;
  dri: number;
  last_frame_at?: string;
}

export interface SnapshotPayload {
  server_time: string;
  uptime_sec: number;
  source: SourceStatus;
  stats: StatsSnapshot;
  devices: DeviceSummary[];
  video?: Record<string, VideoStats>;
}

export interface DecodedFrame {
  kind: string;
  summary: string;
  sub_idx?: number;
  dir_type?: string;
  seq?: number;
  ack?: number;
}

export interface Packet {
  id: number;
  ts_sec: number;
  ts_usec: number;
  timestamp: number;
  received_at: string;
  version: number;
  channel: number;
  freq_mhz: number;
  addr_len: number;
  flags: number;
  crc_ok: boolean;
  is_esb: boolean;
  no_ack: boolean;
  rate_2mbps: boolean;
  mode: string;
  pid: number;
  rssi: number;
  noise: number;
  snr: number;
  crc_len: number;
  crc: number;
  payload_len: number;
  address: string;
  payload_hex: string;
  device_id?: string;
  decoded: DecodedFrame;
}
