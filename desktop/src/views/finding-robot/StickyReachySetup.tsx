import PairStick from './PairStick';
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
  Typography,
} from '@mui/material';
import { canConnectSticky, parseStickyStatus, type StickyStatus } from '../../utils/stickyReachy';

type Props = {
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
  available,
  probeDaemon,
  connectExternal,
  disabled,
}: Props) {
  const [pairing, setPairing] = useState(false);
  const [open, setOpen] = useState(false);
  const [checking, setChecking] = useState(false);
  const [status, setStatus] = useState<StickyStatus | null>(null);
  const [daemonReady, setDaemonReady] = useState(false);
  const [message, setMessage] = useState('');
  const [allowSimulation, setAllowSimulation] = useState(false);
  const [service, setService] = useState<Service | null>(null);
  const [starting, setStarting] = useState(false);

  useEffect(() => {
    if (starting || (!open && launchHandled)) return;
    let closed = false;
    const refresh = async () => {
      const state = await invoke<Service>('sticky_service_status').catch(() => null);
      if (closed || !state) return;
      setService(state);
      if (!launchHandled && !state.configured && state.supported) {
        launchHandled = true;
        setPairing(true);
      }
    };
    void refresh();
    const timer = setInterval(() => {
      if (launchHandled && !open) clearInterval(timer);
      else void refresh();
    }, 1500);
    return () => {
      closed = true;
      clearInterval(timer);
    };
  }, [open, starting]);

  useEffect(() => {
    if (
      launchHandled ||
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
    void readStickyStatus()
      .then(current => {
        if (cancelled || launchHandled || !canConnectSticky(current, true) || current.simulated)
          return;
        launchHandled = true;
        return connectExternal();
      })
      .catch(() => {
        /* Keep manual connection available on a failed probe. */
      });
    return () => {
      cancelled = true;
    };
  }, [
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
          : 'Sticky Reachy service is unavailable. Start the Windows Sticky Reachy service and check the setup below.'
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
    const attempt = new AbortController();
    startup.current = attempt;
    setStarting(true);
    setService(previous => previous && { ...previous, phase: null, error: null });
    setMessage('');
    try {
      await invoke('start_sticky_service');
      while (!attempt.signal.aborted) {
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
            setPairing(false);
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
      setOpen(false);
      await connectExternal();
    }
  }

  return (
    <>
      {pairing && (
        <PairStick
          configured={!!service?.configured}
          starting={starting}
          phase={service?.phase}
          runError={message}
          close={() => {
            startup.current?.abort();
            setPairing(false);
            setOpen(false);
          }}
          connect={() => void startService()}
        />
      )}
      {service?.running && !available && !open && !pairing && !disabled && (
        <Typography variant="caption">Connecting to your StickS3…</Typography>
      )}
      {service?.error && !open && !pairing && !disabled && (
        <Typography variant="caption" color="warning.main">
          Connection failed. Open setup to retry.
        </Typography>
      )}
      <Button
        variant="outlined"
        disabled={disabled}
        onClick={() => {
          launchHandled = true;
          setOpen(true);
        }}
      >
        Sticky Reachy setup
      </Button>
      <Dialog
        open={open && !pairing}
        onClose={() => !checking && !starting && setOpen(false)}
        maxWidth="sm"
        fullWidth
      >
        <DialogTitle>Sticky Reachy setup</DialogTitle>
        <DialogContent>
          <Box sx={{ display: 'grid', gap: 1.5 }}>
            <Typography variant="body2">
              Use Reachy Mini Control with a wired Lite connected to StickS3 over Wi-Fi.
            </Typography>
            <Box component="ol" sx={{ pl: 3, my: 0 }}>
              <li>
                Power the Lite and connect its USB data cable through the powered dock to StickS3.
              </li>
              <li>Connect StickS3 and this PC to the same Wi-Fi network.</li>
              <li>
                After setup, the app opens controls automatically. Choose Take control when you want
                to operate the robot.
              </li>
            </Box>
            {service?.supported && !service.running && !starting && (
              <Button variant="contained" onClick={() => setPairing(true)}>
                {service.configured ? 'Update paired Stick Wi-Fi' : 'Set up a new StickS3'}
              </Button>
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
