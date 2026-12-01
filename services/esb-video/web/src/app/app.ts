import { CommonModule } from '@angular/common';
import { Component, computed, inject, signal } from '@angular/core';
import { FormsModule } from '@angular/forms';
import { EsbStreamService } from './esb-stream.service';
import { DeviceSummary, Packet, VideoStats } from './models';

export interface ChannelBar {
  channel: number;
  freqMHz: number;
  count: number;
  heightPct: number;
}

export interface HexDumpLine {
  offset: string;
  hex: string;
  ascii: string;
}

export interface VideoPreset {
  id: string;
  label: string;
  w: number;
  h: number;
  dri: number;
}

export const VIDEO_PRESETS: VideoPreset[] = [
  { id: '480x272', label: '480×272 (Native 30×17)', w: 480, h: 272, dri: 30 },
  { id: '640x480', label: '640×480 (VGA 40×30)', w: 640, h: 480, dri: 40 },
  { id: '640x360', label: '640×368 (40×23)', w: 640, h: 368, dri: 40 },
  { id: '800x480', label: '800×480 (WVGA)', w: 800, h: 480, dri: 50 },
  { id: '320x240', label: '320×240 (QVGA)', w: 320, h: 240, dri: 20 },
];

@Component({
  selector: 'app-root',
  standalone: true,
  imports: [CommonModule, FormsModule],
  templateUrl: './app.html',
  styleUrl: './app.css',
})
export class App {
  protected readonly stream = inject(EsbStreamService);
  protected readonly videoPresets = VIDEO_PRESETS;

  protected readonly selectedDeviceId = signal<string>('');
  protected readonly channelFilter = signal<string>('');
  protected readonly kindFilter = signal<string>('');
  protected readonly searchQuery = signal<string>('');
  protected readonly inspectedPacket = signal<Packet | null>(null);

  // Per-device video preset & reload nonce
  protected readonly devicePreset = signal<Record<string, string>>({});
  protected readonly deviceQuality = signal<Record<string, number>>({});
  protected readonly streamNonce = signal<Record<string, number>>({});

  protected readonly snapshot = this.stream.snapshot;
  protected readonly devices = computed(() => this.snapshot()?.devices ?? []);

  protected hubUrl(): string {
    return `${window.location.protocol}//${window.location.hostname}/`;
  }
  protected readonly videoDevices = computed(() => this.devices().filter((d) => d.is_video_tx));
  protected readonly videoStatsMap = computed(() => this.snapshot()?.video ?? {});
  protected readonly stats = computed(() => this.snapshot()?.stats ?? null);
  protected readonly source = computed(() => this.snapshot()?.source ?? null);

  protected readonly liveMatchedPPS = computed(() => {
    return this.videoDevices().reduce((acc, d) => acc + d.packets_per_sec, 0);
  });

  protected readonly liveMatchedKBps = computed(() => {
    return this.videoDevices().reduce((acc, d) => acc + d.bytes_per_sec, 0) / 1024;
  });

  protected readonly activeChannels = computed<ChannelBar[]>(() => {
    const act = this.stats()?.channel_activity ?? {};
    const entries = Object.entries(act)
      .map(([ch, count]) => ({ channel: Number(ch), count }))
      .filter((e) => !Number.isNaN(e.channel) && e.count > 0)
      .sort((a, b) => a.channel - b.channel);

    const max = entries.reduce((m, e) => (e.count > m ? e.count : m), 1);
    return entries.map((e) => ({
      channel: e.channel,
      freqMHz: 2400 + e.channel,
      count: e.count,
      heightPct: Math.max(8, Math.round((e.count / max) * 100)),
    }));
  });

  protected readonly sparklinePath = computed(() => {
    const hist = this.stats()?.history ?? [];
    if (hist.length < 2) {
      return '';
    }
    const maxPps = Math.max(10, ...hist.map((p) => p.matched_pps));
    const width = 400;
    const height = 84;
    const step = width / (hist.length - 1);
    return hist
      .map((pt, i) => {
        const x = (i * step).toFixed(1);
        const y = (height - (pt.matched_pps / maxPps) * (height - 10) - 4).toFixed(1);
        return `${i === 0 ? 'M' : 'L'}${x},${y}`;
      })
      .join(' ');
  });

  protected readonly sparklineAreaPath = computed(() => {
    const line = this.sparklinePath();
    if (!line) {
      return '';
    }
    return `${line} L400,84 L0,84 Z`;
  });

  protected readonly sparklinePeakPPS = computed(() => {
    const hist = this.stats()?.history ?? [];
    return hist.reduce((m, p) => (p.matched_pps > m ? p.matched_pps : m), 0);
  });

  protected readonly filteredPackets = computed(() => {
    const devId = this.selectedDeviceId();
    const chStr = this.channelFilter().trim();
    const kind = this.kindFilter();
    const q = this.searchQuery().trim().toLowerCase();

    return this.stream.packets().filter((p) => {
      if (devId && p.device_id !== devId) {
        return false;
      }
      if (chStr && String(p.channel) !== chStr) {
        return false;
      }
      if (kind && p.decoded.kind !== kind) {
        return false;
      }
      if (q) {
        const matchAddr = p.address.toLowerCase().includes(q);
        const matchHex = p.payload_hex.toLowerCase().includes(q);
        const matchSum = p.decoded.summary.toLowerCase().includes(q);
        if (!matchAddr && !matchHex && !matchSum) {
          return false;
        }
      }
      return true;
    });
  });

  protected readonly inspectedHexLines = computed<HexDumpLine[]>(() => {
    const pkt = this.inspectedPacket();
    if (!pkt || !pkt.payload_hex) {
      return [];
    }
    const hex = pkt.payload_hex;
    const bytes: number[] = [];
    for (let i = 0; i < hex.length; i += 2) {
      bytes.push(parseInt(hex.slice(i, i + 2), 16));
    }
    const lines: HexDumpLine[] = [];
    for (let offset = 0; offset < bytes.length; offset += 16) {
      const slice = bytes.slice(offset, offset + 16);
      const hexPart = slice.map((b) => b.toString(16).padStart(2, '0')).join(' ');
      const asciiPart = slice
        .map((b) => (b >= 32 && b <= 126 ? String.fromCharCode(b) : '.'))
        .join('');
      lines.push({
        offset: offset.toString(16).padStart(4, '0'),
        hex: hexPart,
        ascii: asciiPart,
      });
    }
    return lines;
  });

  protected videoStats(deviceId: string): VideoStats | null {
    return this.videoStatsMap()[deviceId] ?? null;
  }

  protected getPresetId(deviceId: string): string {
    return this.devicePreset()[deviceId] ?? '480x272';
  }

  protected getQuality(deviceId: string): number {
    return this.deviceQuality()[deviceId] ?? 55;
  }

  protected setPreset(deviceId: string, presetId: string): void {
    this.devicePreset.update((m) => ({ ...m, [deviceId]: presetId }));
    this.bumpStream(deviceId);
  }

  protected setQuality(deviceId: string, q: number): void {
    this.deviceQuality.update((m) => ({ ...m, [deviceId]: Number(q) }));
    this.bumpStream(deviceId);
  }

  protected bumpStream(deviceId: string): void {
    this.streamNonce.update((m) => ({ ...m, [deviceId]: (m[deviceId] ?? 0) + 1 }));
  }

  protected videoStreamUrl(deviceId: string): string {
    const presetId = this.getPresetId(deviceId);
    const preset = VIDEO_PRESETS.find((p) => p.id === presetId) ?? VIDEO_PRESETS[0];
    const q = this.getQuality(deviceId);
    const n = this.streamNonce()[deviceId] ?? 0;
    const params = new URLSearchParams({
      device_id: deviceId,
      w: String(preset.w),
      h: String(preset.h),
      dri: String(preset.dri),
      q: String(q),
      n: String(n),
    });
    return `/api/video/mjpg?${params.toString()}`;
  }

  protected snapshotUrl(deviceId: string): string {
    const presetId = this.getPresetId(deviceId);
    const preset = VIDEO_PRESETS.find((p) => p.id === presetId) ?? VIDEO_PRESETS[0];
    const q = this.getQuality(deviceId);
    const params = new URLSearchParams({
      device_id: deviceId,
      w: String(preset.w),
      h: String(preset.h),
      dri: String(preset.dri),
      q: String(q),
    });
    return `/api/video/frame.jpg?${params.toString()}`;
  }

  protected selectDevice(dev: DeviceSummary): void {
    if (this.selectedDeviceId() === dev.id) {
      this.selectedDeviceId.set('');
    } else {
      this.selectedDeviceId.set(dev.id);
    }
  }

  protected selectChannel(ch: number): void {
    const next = String(ch);
    this.channelFilter.set(this.channelFilter() === next ? '' : next);
  }

  protected inspectPacket(pkt: Packet): void {
    this.inspectedPacket.set(pkt);
  }

  protected closeInspector(): void {
    this.inspectedPacket.set(null);
  }

  protected onIncludeAllChange(checked: boolean): void {
    this.selectedDeviceId.set('');
    this.stream.setIncludeAll(checked);
  }

  protected formatHexGrouped(hex: string): string {
    if (!hex) return '—';
    const trimmed = hex.length > 64 ? hex.slice(0, 64) : hex;
    return trimmed.replace(/(.{2})/g, '$1 ').trim();
  }

  protected formatHex16(v: number): string {
    return '0x' + v.toString(16).padStart(4, '0');
  }

  protected formatHex8(v: number): string {
    return '0x' + v.toString(16).padStart(2, '0');
  }

  protected formatBytes(bytes: number): string {
    if (bytes < 1024) return `${bytes} B`;
    if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} KB`;
    return `${(bytes / (1024 * 1024)).toFixed(2)} MB`;
  }

  protected rssiPercent(rssi: number): number {
    const clamped = Math.max(-95, Math.min(-30, rssi));
    return Math.round(((clamped + 95) / 65) * 95 + 5);
  }

  protected categoryLabel(cat: string): string {
    switch (cat) {
      case 'video_tx':
        return 'VIDEO TX';
      case 'hid':
        return 'HID / PERIPHERAL';
      case 'noise':
        return 'NOISE';
      default:
        return 'OTHER ESB';
    }
  }

  protected kindBadgeClass(kind: string): string {
    switch (kind) {
      case 'video_start':
      case 'video_eoi':
        return 'badge-emerald';
      case 'video_rst':
      case 'video_burst':
        return 'badge-amber';
      case 'fhss_sync':
        return 'badge-emerald';
      case 'fhss_data':
      case 'audio_burst':
        return 'badge-cyan';
      case 'fhss_pad':
        return 'badge-muted';
      default:
        return 'badge-slate';
    }
  }
}
