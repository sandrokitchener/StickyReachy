import PairStick, { type PairAction } from './PairStick';
import { STICKY_PORT, STICKY_URL } from '../../config/stickyPort';
import { useEffect, useRef, useState } from 'react';
import { invoke } from '@tauri-apps/api/core';
import {
  Alert,
  Box,
  Button,
  Checkbox,
  Dialog,
  DialogActions,
  DialogContent,
  DialogTitle,
  FormControlLabel,
  LinearProgress,
  Typography,
} from '@mui/material';
import { canConnectSticky, parseStickyStatus, type StickyStatus } from '../../utils/stickyReachy';

type Props = {
  advanced: boolean;
  available: boolean;
  probeDaemon: () => Promise<boolean>;
  connectExternal: () => Promise<boolean>;
  disabled: boolean;
};

type Service = {
  phase: string | null;
  configured: boolean;
  supported: boolean;
  running: boolean;
  stopping: boolean;
  error: string | null;
};

async function readStickyStatus() {
  const response = await fetch(`${STICKY_URL}/api/sticky/status`, {
    signal: AbortSignal.timeout(3000),
  });
  if (!response.ok) throw new Error('Sticky Reachy service is unavailable.');
  const status = parseStickyStatus(await response.json());
  if (!status)
    throw new Error(
      `The service on port ${STICKY_PORT} is not a compatible Sticky Reachy service.`
    );
  return status;
}

// Do not reopen the robot after an intentional disconnect during this launch.
let launchHandled = false;

export default function StickyReachySetup({
  advanced,
  available,
  probeDaemon,
  connectExternal,
  disabled,
}: Props) {
  const [pairing, setPairing] = useState<PairAction | null>(null);
  const [open, setOpen] = useState(false);
  const [checking, setChecking] = useState(false);
  const [status, setStatus] = useState<StickyStatus | null>(null);
  const [daemonReady, setDaemonReady] = useState(false);
  const [message, setMessage] = useState('');
  const [allowSimulation, setAllowSimulation] = useState(false);
  const [service, setService] = useState<Service | null>(null);
  const [starting, setStarting] = useState(false);
  const [slow, setSlow] = useState(false);

  useEffect(() => {
    if (!service?.running || service.stopping || advanced || starting || launchHandled) {
      setSlow(false);
      return;
    }
    const timeout = setTimeout(() => setSlow(true), 75000);
    return () => clearTimeout(timeout);
  }, [service?.running, service?.stopping, advanced, starting]);

  useEffect(() => {
    if (starting || advanced) return;
    let closed = false;
    const refresh = async () => {
      const state = await invoke<Service>('sticky_service_status').catch(() => null);
      if (closed) return;
      if (!state) {
        setMessage('Could not check the local service. Reopen Sticky Reachy.');
        return;
      }
      setService(state);
      if (!launchHandled && !state.configured && state.supported) {
        launchHandled = true;
        setPairing('install');
      }
    };
    void refresh();
    const timer = setInterval(refresh, 1500);
    return () => {
      closed = true;
      clearInterval(timer);
    };
  }, [advanced, starting]);

  useEffect(() => {
    if (
      launchHandled ||
      advanced ||
      checking ||
      starting ||
      !available ||
      disabled ||
      open ||
      pairing ||
      !service?.running ||
      !service.configured ||
      service.stopping
    )
      return;
    let cancelled = false;
    const probe = async () => {
      try {
        const current = await readStickyStatus();
        if (cancelled || launchHandled) return;
        if (current.transport_error || current.simulated || current.transport !== 'sticks3') {
          setMessage(current.transport_error || 'Check the Stick connection in Settings.');
          return;
        }
        if (canConnectSticky(current, true)) {
          launchHandled = true;
          if (!(await connectExternal())) setMessage('Could not open controls. Check the dock and reconnect.');
          return;
        }
      } catch {
        if (cancelled) return;
      }
      if (!cancelled && !launchHandled) timer = setTimeout(probe, 1500);
    };
    let timer: ReturnType<typeof setTimeout> | undefined;
    void probe();
    return () => {
      clearTimeout(timer);
      cancelled = true;
    };
  }, [
    advanced,
    checking,
    starting,
    available,
    disabled,
    open,
    pairing,
    service?.running,
    service?.configured,
    service?.stopping,
    connectExternal,
  ]);

  async function check(): Promise<boolean> {
    setChecking(true);
    setStatus(null);
    setDaemonReady(false);
    setMessage('');
    try {
      const current = await readStickyStatus();
      setStatus(current);
      const ready = await probeDaemon();
      setDaemonReady(ready);
      if (current.transport === 'simulation' && !allowSimulation)
        setMessage('This service is simulated. Enable the simulation option to connect.');
      else if (!current.connected)
        setMessage(
          current.transport_error
            ? `${current.transport_error} Restart the Stick service to reconnect.`
            : 'StickS3 is disconnected. Check its Wi-Fi connection and the Lite USB cable.'
        );
      else if (current.mode !== 'interactive')
        setMessage('The relay is in read-only mode. Controls require interactive mode.');
      else if (!ready) setMessage('The Pollen daemon is not ready yet.');
      return canConnectSticky(current, ready, allowSimulation);
    } catch (error) {
      setMessage(
        error instanceof Error && error.message.startsWith('The service')
          ? error.message
          : 'Sticky Reachy service is unavailable. Check dock power and Wi-Fi, then reconnect.'
      );
      return false;
    } finally {
      setChecking(false);
    }
  }

  const startup = useRef<AbortController | null>(null);
  useEffect(() => () => startup.current?.abort(), []);

  async function startService() {
    if (startup.current) return;
    launchHandled = true;
    const attempt = new AbortController();
    startup.current = attempt;
    setStarting(true);
    setService(previous => previous && { ...previous, phase: null, error: null });
    setMessage('');
    try {
      await invoke('start_sticky_service');
      const deadline = Date.now() + 10 * 60 * 1000;
      while (!attempt.signal.aborted) {
        if (Date.now() >= deadline) {
          setMessage('Setup is taking longer than expected. Check internet access, dock power and Wi-Fi, then retry.');
          return;
        }
        const running = await invoke<Service>('sticky_service_status');
        if (attempt.signal.aborted) return;
        setService(running);
        if (running.error || !running.running || running.stopping) {
          setMessage(running.error ?? 'The Stick service stopped. Check the dock and retry.');
          return;
        }
        const current = await readStickyStatus().catch(() => null);
        if (current?.transport_error) {
          setMessage(current.transport_error);
          return;
        }
        if (
          current &&
          (current.simulated || current.transport !== 'sticks3' || current.mode !== 'interactive')
        ) {
          setMessage('A different service is using the Stick port. Close it and retry.');
          return;
        }
        if (current?.connected && (await probeDaemon())) {
          if (attempt.signal.aborted) return;
          if (await connectExternal()) {
            setOpen(false);
            setPairing(null);
          } else {
            setMessage('The Stick is online but controls could not open. Retry the connection.');
          }
          return;
        }
        await new Promise(resolve => setTimeout(resolve, 1000));
      }
    } catch (error) {
      setMessage(String(error));
    } finally {
      startup.current = null;
      setStarting(false);
    }
  }
  async function stopService() {
    launchHandled = true;
    setStatus(null);
    setDaemonReady(false);
    setMessage('');
    try {
      await invoke('stop_sticky_service');
      setService(await invoke<Service>('sticky_service_status'));
    } catch (error) {
      setMessage(String(error));
    }
  }

  async function connect() {
    if (await check()) {
      launchHandled = true;
      setOpen(false);
      if (!(await connectExternal())) setMessage('Could not open controls. Check the dock and reconnect.');
    }
  }

  if (advanced) return null;

  const waiting = starting || disabled || service?.stopping ||
    (!launchHandled && service?.running && !slow && !message && !service.error);
  const issue = message || service?.error;
  return (
    <>
      {pairing && (
        <PairStick
          action={pairing}
          starting={starting}
          phase={service?.phase}
          runError={message}
          close={() => {
            startup.current?.abort();
            setPairing(null);
            setOpen(false);
          }}
          connect={() => void startService()}
        />
      )}
      <Box sx={{ display: 'grid', gap: 1.5, maxWidth: 330, textAlign: 'center', mt: 2 }}>
        {issue && !open && !pairing && <Alert severity="warning">{issue}</Alert>}
        <Typography role="status" color="text.secondary" variant="body2">
          {service?.stopping ? 'Stopping…' : waiting ? service?.phase || 'Connecting to Reachy…'
            : !service ? 'Checking your setup…' : service.configured
              ? 'Power on Reachy and connect the Stick to the powered dock.'
              : 'Connect your StickS3 to this PC to get started.'}
        </Typography>
        {waiting && <LinearProgress />}
        {service?.supported && !waiting && (
          <Button variant="contained" onClick={() => {
            if (!service.configured) setPairing('install');
            else if (service.running) void connect();
            else void startService();
          }} disabled={checking}>
            {service.configured ? 'Reconnect' : 'Set up StickS3'}
          </Button>
        )}
        <Button disabled={disabled || starting} onClick={() => setOpen(true)}>
          Stick settings
        </Button>
      </Box>
      <Dialog
        open={open && !pairing}
        onClose={() => !checking && !starting && setOpen(false)}
        maxWidth="sm"
        fullWidth
      >
        <DialogTitle>Stick settings</DialogTitle>
        <DialogContent>
          <Box sx={{ display: 'grid', gap: 1.5 }}>
            <Typography variant="body2">
              Connect a wired Reachy Mini Lite over Wi-Fi.
            </Typography>
            <Box component="ol" sx={{ pl: 3, my: 0 }}>
              <li>
                Power the Lite and connect its USB data cable through the powered dock to StickS3.
              </li>
              <li>Connect StickS3 and this PC to the same Wi-Fi network.</li>
              <li>
                After setup, the controls open automatically. Click Enable motors when Reachy has room to move.
              </li>
            </Box>
            {service?.supported && !service.running && !service.stopping && !starting && (
              <>
                <Button
                  variant="contained"
                  onClick={() => setPairing(service.configured ? 'reconfigure' : 'install')}
                >
                  {service.configured ? 'Update paired Stick Wi-Fi' : 'Set up a new StickS3'}
                </Button>
                {service.configured && (
                  <Button variant="outlined" onClick={() => setPairing('firmware')}>
                    Update Stick firmware
                  </Button>
                )}
              </>
            )}
            {service?.supported && service.configured && (
              <Box sx={{ display: 'flex', gap: 1, alignItems: 'center' }}>
                {service.running ? (
                  <Button
                    onClick={() => void stopService()}
                    disabled={checking || starting || service.stopping}
                  >
                    {service.stopping ? 'Stopping service…' : 'Stop Stick service'}
                  </Button>
                ) : (
                  <Button onClick={() => void startService()} disabled={checking || starting}>
                    Start Stick service
                  </Button>
                )}
                {starting && <Typography variant="body2">Preparing the Stick service…</Typography>}
              </Box>
            )}
            <FormControlLabel
              control={
                <Checkbox
                  checked={allowSimulation}
                  onChange={e => {
                    setAllowSimulation(e.target.checked);
                    setStatus(null);
                    setDaemonReady(false);
                    setMessage('');
                  }}
                />
              }
              label="Allow Sticky simulation"
            />
            {(message || service?.error) && (
              <Alert severity="warning">{message || service?.error}</Alert>
            )}
            {status && (
              <Alert
                severity={
                  canConnectSticky(status, daemonReady, allowSimulation) ? 'success' : 'info'
                }
              >
                {status.transport === 'simulation' ? 'Sticky simulation' : 'Sticky relay'}{' '}
                {status.connected ? 'connected' : 'disconnected'} · {status.mode} · daemon{' '}
                {daemonReady ? 'ready' : 'not ready'}
              </Alert>
            )}
          </Box>
        </DialogContent>
        <DialogActions>
          <Button
            disabled={checking}
            onClick={() => {
              startup.current?.abort();
              setOpen(false);
            }}
          >
            Close
          </Button>
          <Button disabled={checking || starting} onClick={() => void check()}>
            Check connection
          </Button>
          <Button
            disabled={
              checking || starting || !canConnectSticky(status, daemonReady, allowSimulation)
            }
            onClick={() => void connect()}
          >
            Open controls
          </Button>
        </DialogActions>
      </Dialog>
    </>
  );
}
