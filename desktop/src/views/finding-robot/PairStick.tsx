import { useState } from 'react';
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
  MenuItem,
  TextField,
  Typography,
} from '@mui/material';
import logo from '../../assets/sticky-reachy.png';

type Devices = { ports: string[]; interfaces: string[] };
export type PairAction = 'install' | 'reconfigure' | 'firmware';
type Props = {
  action: PairAction;
  close: () => void;
  connect: () => void;
  starting: boolean;
  phase?: string | null;
  runError: string;
};

export default function PairStick({ action, close, connect, starting, phase, runError }: Props) {
  const [step, setStep] = useState(1);
  const [freshlyVerified, setFreshlyVerified] = useState(false);
  const [operation, setOperation] = useState(action);
  const firmware = operation === 'firmware';
  const updating = operation === 'reconfigure';
  const [devices, setDevices] = useState<Devices>({ ports: [], interfaces: [] });
  const [port, setPort] = useState('');
  const [network, setNetwork] = useState('');
  const [ssid, setSsid] = useState('');
  const [password, setPassword] = useState('');
  const [confirmed, setConfirmed] = useState(false);
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState('');
  const size = (s: string) => new TextEncoder().encode(s).length;
  const valid =
    size(ssid) > 0 &&
    size(ssid) <= 32 &&
    size(password) >= 8 &&
    size(password) <= 63 &&
    !ssid.includes('\0') &&
    !password.includes('\0');

  const canWrite = confirmed && !!port && (firmware || (!!network && valid));

  async function advance() {
    if (busy || starting || (step === 2 && !canWrite)) return;
    if (step === 3) {
      setFreshlyVerified(false);
      connect();
      return;
    }
    setBusy(true);
    setError('');
    try {
      const writing = step === 2;
      const settings = !writing
        ? {}
        : firmware
          ? { port }
          : { port, interface: network, ssid, password };
      if (writing) {
        setPassword('');
        setConfirmed(false);
      }
      const result = await invoke<Devices & { ok?: boolean; error?: string }>('sticky_pair', {
        action: writing ? operation : 'list',
        settings,
      });
      if (result.error) {
        setError(result.error);
        return;
      }
      if (writing) {
        if (!result.ok) throw new Error();
        setFreshlyVerified(true);
        setStep(3);
      } else {
        if (!result.ports?.length || (!firmware && !result.interfaces?.length)) {
          setError(
            !result.ports?.length
              ? 'No Stick found. Try a USB data cable and repeat download mode.'
              : 'Connect your PC to the same local network you plan to use for the Stick.'
          );
          return;
        }
        setDevices(result);
        setPort(result.ports.length === 1 ? result.ports[0] : '');
        setNetwork(result.interfaces?.length === 1 ? result.interfaces[0] : '');
        setConfirmed(false);
        setStep(2);
      }
    } catch (reason) {
      setError(
        typeof reason === 'string'
          ? reason
          : step === 1
            ? 'Could not prepare setup. Check internet access and try again.'
            : 'Setup could not finish. Check the USB connection and try again.'
      );
    } finally {
      setBusy(false);
    }
  }

  return (
    <Dialog open fullWidth maxWidth="xs" onClose={() => !busy && close()}>
      <DialogTitle>
        {
          [
            '',
            'Connect your StickS3',
            firmware ? 'Update Stick firmware' : updating ? 'Update Wi-Fi' : 'Flash your StickS3',
            starting ? 'Starting Sticky Reachy' : 'Run Sticky Reachy',
          ][step]
        }
      </DialogTitle>
      <DialogContent>
        <Box sx={{ display: 'grid', gap: 1.5, pt: 0.5 }}>
          <Box sx={{ display: 'flex', gap: 1 }}>
            {['USB', firmware ? 'Firmware' : updating ? 'Wi-Fi' : 'Flash', 'Run'].map(
              (label, i) => (
                <Box key={label} sx={{ flex: 1 }}>
                  <Typography
                    variant="caption"
                    color={step === i + 1 ? 'primary.main' : 'text.secondary'}
                  >
                    {i + 1} · {label}
                  </Typography>
                  <LinearProgress
                    variant="determinate"
                    value={step > i ? 100 : 0}
                    sx={{ borderRadius: 2 }}
                  />
                </Box>
              )
            )}
          </Box>
          {step === 1 && (
            <>
              <img src={logo} alt="Sticky Reachy" width={112} style={{ justifySelf: 'center' }} />
              <Typography variant="body2">
                Remove the StickS3 from the robot dock. Connect it directly to this PC with a USB
                data cable.
              </Typography>
              <Typography variant="body2">
                Hold the power button until the green LED blinks, then release it to enter download
                mode.
              </Typography>
              <Typography variant="body2">
                {firmware
                  ? 'Use your paired StickS3. Finding the Stick checks USB ports without writing firmware.'
                  : 'Setup downloads USB tools, then guides you through Wi-Fi and the powered dock. Finding a Stick does not change its firmware.'}
              </Typography>
            </>
          )}
          {step === 2 && (
            <>
              <TextField
                select
                size="small"
                label="StickS3 USB port"
                value={port}
                onChange={e => {
                  setPort(e.target.value);
                  setConfirmed(false);
                }}
                disabled={busy}
              >
                {devices.ports.map(p => (
                  <MenuItem key={p} value={p}>
                    {p}
                  </MenuItem>
                ))}
              </TextField>
              {firmware ? (
                <Alert severity="info">
                  Install the firmware bundled with Sticky Reachy and keep your pairing and Wi-Fi
                  settings. Leave USB connected until verification finishes.
                </Alert>
              ) : (
                <>
                  <TextField
                    select
                    size="small"
                    label="PC network address"
                    value={network}
                    onChange={e => setNetwork(e.target.value)}
                    disabled={busy}
                  >
                    {devices.interfaces.map(p => (
                      <MenuItem key={p} value={p}>
                        {p}
                      </MenuItem>
                    ))}
                  </TextField>
                  <TextField
                    size="small"
                    label="2.4 GHz Wi-Fi name"
                    value={ssid}
                    disabled={busy}
                    autoComplete="off"
                    onChange={e => setSsid(e.target.value)}
                  />
                  <TextField
                    size="small"
                    type="password"
                    autoComplete="new-password"
                    label="Wi-Fi password"
                    value={password}
                    disabled={busy}
                    onChange={e => setPassword(e.target.value)}
                    helperText="Use a trusted WPA2 network. The password stays on the Stick."
                  />
                </>
              )}
              <FormControlLabel
                control={
                  <Checkbox
                    checked={confirmed}
                    disabled={busy || !port}
                    onChange={e => setConfirmed(e.target.checked)}
                  />
                }
                label={
                  firmware
                    ? `Update the firmware on my paired StickS3${port ? ' on ' + port : ''}.`
                    : updating
                      ? 'Update Wi-Fi on my paired StickS3.'
                      : 'I confirm this is my StickS3. Replace its current firmware and settings.'
                }
              />
            </>
          )}
          {step === 3 && (
            <>
              <Alert severity="success">
                {updating ? 'Wi-Fi settings verified.' : 'Flash complete. Firmware verified.'}
              </Alert>
              {starting ? (
                <>
                  <LinearProgress />
                  <Typography variant="body2" role="status">
                    {phase || 'Starting the local service…'}
                  </Typography>
                  <Typography variant="body2">
                    The first launch downloads the runtime and animations. Controls open
                    automatically when ready.
                  </Typography>
                </>
              ) : (
                <>
                  <Typography variant="body2">
                    Unplug the StickS3 from this PC. Put it back on the powered dock and connect the
                    Lite USB data cable.
                  </Typography>
                  <Typography variant="body2">
                    Keep this PC on the same network. Select Run Sticky Reachy to connect over
                    Wi-Fi. Motors stay off.
                  </Typography>
                  {!freshlyVerified && runError && (
                    <>
                      <Alert severity="warning">{runError}</Alert>
                      <Button
                        onClick={() => {
                          setOperation('reconfigure');
                          setConfirmed(false);
                          setStep(1);
                        }}
                      >
                        Change Wi-Fi over USB
                      </Button>
                    </>
                  )}
                </>
              )}
            </>
          )}
          {busy && (
            <Alert severity="info">
              {step === 1
                ? 'Preparing USB tools…'
                : step === 2
                  ? 'Writing and verifying. Keep USB connected and leave the app open.'
                  : 'Connecting to Sticky Reachy…'}
            </Alert>
          )}
          {error && <Alert severity="warning">{error}</Alert>}
        </Box>
      </DialogContent>
      <DialogActions>
        <Button
          disabled={busy}
          onClick={
            step === 2
              ? () => {
                  setPassword('');
                  setError('');
                  setStep(1);
                }
              : close
          }
        >
          {step === 2 ? 'Back' : 'Later'}
        </Button>
        <Button
          variant="contained"
          onClick={() => void advance()}
          disabled={busy || starting || (step === 2 && !canWrite)}
        >
          {
            [
              '',
              'Find StickS3',
              firmware ? 'Update Stick firmware' : updating ? 'Update Wi-Fi' : 'Flash StickS3',
              starting
                ? 'Starting…'
                : !freshlyVerified && runError
                  ? 'Retry connection'
                  : 'Run Sticky Reachy',
            ][step]
          }
        </Button>
      </DialogActions>
    </Dialog>
  );
}
