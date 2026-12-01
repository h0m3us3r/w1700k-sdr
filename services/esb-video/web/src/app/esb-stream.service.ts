import { Injectable, OnDestroy, signal } from '@angular/core';
import { Packet, SnapshotPayload } from './models';

const MAX_PACKETS = 300;

@Injectable({ providedIn: 'root' })
export class EsbStreamService implements OnDestroy {
  readonly snapshot = signal<SnapshotPayload | null>(null);
  readonly packets = signal<Packet[]>([]);
  readonly paused = signal(false);
  readonly includeAll = signal(false);
  readonly sseConnected = signal(false);
  readonly sseError = signal<string | null>(null);

  private es: EventSource | null = null;
  private reconnectTimer: ReturnType<typeof setTimeout> | null = null;

  constructor() {
    this.connect();
  }

  connect(): void {
    this.disconnect();
    const url = this.includeAll() ? '/api/stream?all=true' : '/api/stream';
    const es = new EventSource(url);
    this.es = es;

    es.onopen = () => {
      this.sseConnected.set(true);
      this.sseError.set(null);
    };

    es.addEventListener('snapshot', (ev: MessageEvent) => {
      try {
        const data = JSON.parse(ev.data) as SnapshotPayload;
        this.snapshot.set(data);
      } catch {
        // ignore malformed frame
      }
    });

    es.addEventListener('packets', (ev: MessageEvent) => {
      if (this.paused()) {
        return;
      }
      try {
        const batch = JSON.parse(ev.data) as Packet[];
        if (!Array.isArray(batch) || batch.length === 0) {
          return;
        }
        // Newest packets first
        const reversed = [...batch].reverse();
        this.packets.update((existing) => {
          const merged = [...reversed, ...existing];
          return merged.length > MAX_PACKETS ? merged.slice(0, MAX_PACKETS) : merged;
        });
      } catch {
        // ignore malformed frame
      }
    });

    es.onerror = () => {
      this.sseConnected.set(false);
      this.sseError.set('Reconnecting to server stream...');
      es.close();
      this.es = null;
      this.scheduleReconnect();
    };
  }

  private scheduleReconnect(): void {
    if (this.reconnectTimer !== null) {
      return;
    }
    this.reconnectTimer = setTimeout(() => {
      this.reconnectTimer = null;
      this.connect();
    }, 1500);
  }

  disconnect(): void {
    if (this.reconnectTimer !== null) {
      clearTimeout(this.reconnectTimer);
      this.reconnectTimer = null;
    }
    if (this.es) {
      this.es.close();
      this.es = null;
    }
  }

  togglePause(): void {
    this.paused.update((v) => !v);
  }

  setIncludeAll(all: boolean): void {
    if (this.includeAll() === all) {
      return;
    }
    this.includeAll.set(all);
    this.packets.set([]);
    this.connect();
  }

  clearPackets(): void {
    this.packets.set([]);
  }

  async resetCounters(): Promise<void> {
    try {
      await fetch('/api/reset', { method: 'POST' });
      this.packets.set([]);
    } catch {
      // ignore
    }
  }

  ngOnDestroy(): void {
    this.disconnect();
  }
}
