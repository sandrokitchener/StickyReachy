import { describe, expect, it } from 'vitest';
import { canConnectSticky, parseStickyControl, parseStickyStatus } from './stickyReachy';

const interactive = {
  protocol: 'sticky-reachy-v1',
  transport: 'sticks3',
  mode: 'interactive',
  connected: true,
};

describe('Sticky Reachy connection gate', () => {
  it('accepts only an interactive connected StickS3 and ready Pollen daemon', () => {
    const status = parseStickyStatus(interactive);
    expect(canConnectSticky(status, true)).toBe(true);
    expect(canConnectSticky(status, false)).toBe(false);
    expect(canConnectSticky(parseStickyStatus({ ...interactive, connected: false }), true)).toBe(false);
    expect(canConnectSticky(parseStickyStatus({ ...interactive, mode: 'read_only' }), true)).toBe(false);
  });

  it('rejects ordinary Pollen, simulation and malformed service responses', () => {
    for (const value of [
      null, {}, { state: 'running' }, { ...interactive, transport: 'emulated_stick' },
      { ...interactive, protocol: 'other' }, { ...interactive, mode: 'unknown' },
      { ...interactive, connected: 'true' },
    ]) {
      expect(parseStickyStatus(value)).toBeNull();
      expect(canConnectSticky(parseStickyStatus(value), true)).toBe(false);
    }
  });

  it('requires explicit opt-in for a declared Sticky simulation', () => {
    const simulated = parseStickyStatus({ ...interactive, transport: 'simulation', simulated: true });
    expect(canConnectSticky(simulated, true)).toBe(false);
    expect(canConnectSticky(simulated, true, true)).toBe(true);
    expect(canConnectSticky(simulated, false, true)).toBe(false);
    expect(parseStickyStatus({ ...interactive, transport: 'simulation' })).toBeNull();
  });

  it('validates desktop ownership responses', () => {
    for (const owner of [null, 'desktop']) {
      expect(parseStickyControl({ owner, client: 'desktop' })).toEqual({ owner, client: 'desktop' });
    }
    expect(parseStickyControl({ owner: 'desktop' })).toBeNull();
    expect(parseStickyControl({ owner: 'other', client: 'desktop' })).toBeNull();
    expect(parseStickyControl({ owner: null, client: 'other' })).toBeNull();
  });
});
