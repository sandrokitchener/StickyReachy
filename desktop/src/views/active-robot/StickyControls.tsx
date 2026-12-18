import { STICKY_URL } from '../../config/stickyPort';
import { useCallback, useEffect, useRef, useState } from 'react';
import { Alert, Box, Button, Typography } from '@mui/material';
import {
  parseStickyControl,
  parseStickyStatus,
  type ControlOwner,
  type StickyControl,
  type StickyStatus,
} from '../../utils/stickyReachy';

const BASE = `${STICKY_URL}/api/sticky`;

async function request(path: string, owner?: ControlOwner): Promise<unknown> {
  const controller = new AbortController();
  const timeout = setTimeout(() => controller.abort(), 3000);
  try {
    const response = await fetch(BASE + path, {
      method: owner === undefined ? 'GET' : 'POST',
      ...(owner === undefined
        ? {}
        : {
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ owner }),
          }),
      signal: controller.signal,
    });
    if (response.status === 409)
      throw new Error('Control transfer is busy. Wait for motion to finish.');
    if (!response.ok) throw new Error('Sticky control request failed.');
    return await response.json();
  } finally {
    clearTimeout(timeout);
  }
}

export default function StickyControls({
  busy,
  onMedia,
}: {
  busy: boolean;
  onMedia: (available: boolean) => void;
}) {
  const [status, setStatus] = useState<StickyStatus | null>(null);
  const [control, setControl] = useState<StickyControl | null>(null);
  const [seen, setSeen] = useState(false);
  const [pending, setPending] = useState(false);
  const [error, setError] = useState('');
  const changing = useRef(false);

  const refresh = useCallback(async () => {
    try {
      const current = parseStickyStatus(await request('/status'));
      onMedia(current?.media !== false);
      if (!current) {
        setStatus(null);
        setControl(null);
        return;
      }
      setSeen(true);
      setStatus(current);
      const owner = parseStickyControl(await request('/control'));
      if (!owner) throw new Error('Invalid control status.');
      if (!changing.current) setControl(owner);
    } catch {
      if (!seen) onMedia(true);
      setStatus(null);
      if (!changing.current) setControl(null);
    }
  }, [onMedia, seen]);

  useEffect(() => {
    let cancelled = false;
    let timer: ReturnType<typeof setTimeout>;
    const poll = async () => {
      await refresh();
      if (!cancelled) timer = setTimeout(poll, 2000);
    };
    void poll();
    return () => {
      cancelled = true;
      clearTimeout(timer);
    };
  }, [refresh]);

  async function transfer(owner: ControlOwner) {
    if (changing.current || busy || !status?.connected || status.mode !== 'interactive' || !control)
      return;
    if (
      control.owner === null
        ? owner !== 'desktop'
        : control.owner !== 'desktop' || owner === 'desktop'
    )
      return;
    changing.current = true;
    setPending(true);
    setError('');
    try {
      const updated = parseStickyControl(await request('/control', owner));
      if (!updated) throw new Error('Invalid control response. Refreshing ownership.');
      setControl(updated);
    } catch (e) {
      setControl(null);
      setError(e instanceof Error ? e.message : 'Control transfer failed.');
    } finally {
      changing.current = false;
      setPending(false);
      void refresh();
    }
  }

  async function motorMode(mode: 'enabled' | 'disabled') {
    if (
      changing.current ||
      !status?.connected ||
      control?.owner !== 'desktop' ||
      (mode === 'enabled' && (!status.armed || busy))
    )
      return;
    changing.current = true;
    setPending(true);
    setError('');
    try {
      const response = await fetch(`${STICKY_URL}/api/motors/set_mode/${mode}`, {
        method: 'POST',
        signal: AbortSignal.timeout(10000),
      });
      if (!response.ok)
        throw new Error('Motor mode request failed. Check the Stick connection and arm state.');
    } catch (e) {
      setError(e instanceof Error ? e.message : 'Motor mode request failed.');
    } finally {
      changing.current = false;
      setPending(false);
      void refresh();
    }
  }

  if (!seen) return null;
  const blocked =
    busy || pending || !status?.connected || status.mode !== 'interactive' || !control;
  const transferBlocked = blocked || !!status?.armed || !!status?.motors_enabled;
  return (
    <Box sx={{ display: 'grid', gap: 0.75, mb: 1.5 }}>
      <Typography variant="caption">
        {status?.transport === 'simulation' ? 'Sticky simulation' : 'Sticky Reachy'} · Control
        owner: {control?.owner ?? (control ? 'unclaimed' : 'unavailable')}
        {busy ? ' · Busy' : ''}
      </Typography>
      {error && <Alert severity="warning">{error}</Alert>}
      {status?.transport_error && <Alert severity="warning">{status.transport_error}</Alert>}
      {status?.transport === 'sticks3' &&
        status.connected &&
        !status.transport_error &&
        control?.owner === 'desktop' && (
          <Typography variant="caption">
            {status.motors_enabled
              ? 'Motors enabled'
              : status.armed
                ? 'Physical arm verified. Enable motors when ready.'
                : 'Hold the Stick A button for 1–3 seconds, then release to arm.'}
          </Typography>
        )}
      <Box sx={{ display: 'flex', gap: 0.5, flexWrap: 'wrap' }}>
        {control?.owner === null && (
          <Button size="small" disabled={transferBlocked} onClick={() => void transfer('desktop')}>
            Take control
          </Button>
        )}
        {control?.owner === 'desktop' && (
          <>
            {status?.transport === 'sticks3' &&
              (status.motors_enabled ? (
                <Button
                  size="small"
                  disabled={pending || !status.connected}
                  onClick={() => void motorMode('disabled')}
                >
                  Disable motors
                </Button>
              ) : (
                <Button
                  size="small"
                  disabled={blocked || !status.armed}
                  onClick={() => void motorMode('enabled')}
                >
                  Enable motors
                </Button>
              ))}
            <Button size="small" disabled={transferBlocked} onClick={() => void transfer(null)}>
              Release
            </Button>
          </>
        )}
      </Box>
    </Box>
  );
}
