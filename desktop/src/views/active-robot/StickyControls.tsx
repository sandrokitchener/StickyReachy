import { STICKY_URL } from '../../config/stickyPort';
import { useCallback, useEffect, useRef, useState } from 'react';
import { Alert, Box, Button, Typography } from '@mui/material';
import { streamStickyCamera, type PreviewState } from '../../utils/stickyCamera';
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
      !control ||
      (mode === 'enabled' && (status.armed || status.transport_error || busy))
    )
      return;
    changing.current = true;
    setPending(true);
    setError('');
    try {
      const response = await fetch(`${STICKY_URL}/api/motors/set_mode/${mode}`, {
        method: 'POST',
        headers: mode === 'enabled' ? { 'X-Sticky-Action': 'enable' } : {},
        signal: AbortSignal.timeout(10000),
      });
      if (!response.ok) {
        const body = await response.json().catch(() => null);
        throw new Error(typeof body?.detail === 'string' ? body.detail : 'Check the Stick connection.');
      }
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
      {status?.motors_enabled && status.motion_paused === true && (
        <Alert severity="warning">Movement paused. Motors are still powered.</Alert>
      )}
      {status?.motors_enabled && !!status.passive_antennas && (
        <Typography variant="caption">
          {status.passive_antennas === 3
            ? 'Both antennas are unpowered.'
            : status.passive_antennas === 1
              ? 'Right antenna is unpowered.'
              : 'Left antenna is unpowered.'}
        </Typography>
      )}
      {status?.transport === 'sticks3' &&
        status.connected &&
        !status.transport_error &&
        control && (
          <Typography variant="caption">
            {status.motors_enabled
              ? 'Motors enabled. Press blue A to stop.'
              : status.armed
                ? 'Checking motor positions…'
                : 'Clear space around Reachy, then click Enable motors. Blue A stops motion.'}
          </Typography>
        )}
      <Box sx={{ display: 'flex', gap: 0.5, flexWrap: 'wrap' }}>
        {status?.transport === 'simulation' && control?.owner === null && (
          <Button size="small" disabled={transferBlocked} onClick={() => void transfer('desktop')}>
            Take control
          </Button>
        )}
        {control && (status?.transport === 'sticks3' || control.owner === 'desktop') && (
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
                  disabled={blocked || !!status.armed || !!status.transport_error}
                  onClick={() => void motorMode('enabled')}
                >
                  Enable motors
                </Button>
              ))}
            {control.owner === 'desktop' && (
              <Button size="small" disabled={transferBlocked} onClick={() => void transfer(null)}>
                Release
              </Button>
            )}
          </>
        )}
      </Box>
      {status?.transport === 'sticks3' && status.connected && control && (
        <StickyCamera state={status.camera_state} />
      )}
    </Box>
  );
}

function StickyCamera({ state }: { state?: string | null }) {
  if (!state)
    return (
      <Typography variant="caption">Camera preview requires updated Stick firmware.</Typography>
    );
  if (state === 'absent')
    return <Typography variant="caption">Camera not detected. Check the USB dock.</Typography>;
  if (state === 'no_mjpeg' || state === 'unavailable')
    return <Typography variant="caption">Camera preview unavailable on this device.</Typography>;
  return <CameraPreview busy={state === 'opening' || state === 'streaming'} />;
}

function CameraPreview({ busy }: { busy: boolean }) {
  const canvas = useRef<HTMLCanvasElement>(null);
  const [state, setState] = useState<PreviewState>('off');
  const open = state === 'connecting' || state === 'live';

  useEffect(() => {
    if (!open || !canvas.current) return;
    return streamStickyCamera(canvas.current, setState);
  }, [open]);

  return (
    <Box>
      <Box sx={{ display: 'flex', alignItems: 'center', gap: 1 }}>
        <Button
          size="small"
          aria-expanded={open}
          disabled={!open && busy}
          onClick={() => setState(open ? 'off' : 'connecting')}
        >
          {open ? 'Stop camera' : 'Show camera'}
        </Button>
        <Typography role="status" variant="caption" color="text.secondary">
          {!open && busy && 'Camera in use'}
          {state === 'connecting' && 'Preparing camera…'}
          {state === 'live' && '● Live'}
        </Typography>
      </Box>
      {open && (
        <canvas
          ref={canvas}
          role="img"
          aria-label="Live view from Reachy"
          style={{
            display: state === 'live' ? 'block' : 'none',
            width: '100%',
            maxWidth: 320,
            borderRadius: 8,
          }}
        />
      )}
      {state === 'failed' && (
        <Alert severity="warning">Camera unavailable. Check the connection and try again.</Alert>
      )}
    </Box>
  );
}
