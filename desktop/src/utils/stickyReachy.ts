export type StickyStatus = {
  protocol: 'sticky-reachy-v1';
  transport: 'sticks3' | 'simulation';
  mode: 'read_only' | 'interactive';
  connected: boolean;
  simulated?: boolean;
  media?: boolean;
  camera_state?: string | null;
  motion_paused?: boolean;
  passive_antennas?: number;
  armed?: boolean;
  motors_enabled?: boolean;
  transport_error?: string;
};

export function parseStickyStatus(value: unknown): StickyStatus | null {
  if (!value || typeof value !== 'object') return null;
  const status = value as Partial<StickyStatus>;
  if (
    status.protocol !== 'sticky-reachy-v1' ||
    (status.transport !== 'sticks3' && status.transport !== 'simulation') ||
    (status.transport === 'simulation' && status.simulated !== true) ||
    (status.mode !== 'read_only' && status.mode !== 'interactive') ||
    typeof status.connected !== 'boolean' ||
    (status.armed !== undefined && typeof status.armed !== 'boolean') ||
    (status.motors_enabled !== undefined && typeof status.motors_enabled !== 'boolean') ||
    (status.transport_error !== undefined && (typeof status.transport_error !== 'string'
      || status.transport_error.length > 200))
  ) return null;
  return status as StickyStatus;
}

export function canConnectSticky(
  status: StickyStatus | null, daemonReady: boolean, allowSimulation = false
): boolean {
  return !!status && (status.transport === 'sticks3' || allowSimulation) &&
    status.mode === 'interactive' && status.connected && daemonReady;
}

export type ControlOwner = 'desktop' | null;
export type StickyControl = { owner: ControlOwner; client: 'desktop' };

export function parseStickyControl(value: unknown): StickyControl | null {
  if (!value || typeof value !== 'object') return null;
  const control = value as Partial<StickyControl>;
  if (control.client !== 'desktop' ||
    (control.owner !== null && control.owner !== 'desktop')) return null;
  return control as StickyControl;
}
