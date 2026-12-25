use log::info;
use pyo3::prelude::*;
use pyo3_stub_gen::derive::{gen_stub_pyclass, gen_stub_pymethods};

use std::{
    collections::{HashMap, VecDeque},
    fmt::Debug,
    sync::{Arc, Mutex},
    time::{Duration, Instant, SystemTime, UNIX_EPOCH},
};
use tokio::{
    sync::mpsc::{self, Sender},
    time,
};

use crate::ReachyMiniMotorController;
use crate::tcp_serial::is_relay;

#[gen_stub_pyclass]
#[pyclass]
#[derive(Debug, Clone, Copy)]
pub struct FullBodyPosition {
    #[pyo3(get)]
    pub body_yaw: f64,
    #[pyo3(get)]
    pub stewart: [f64; 6],
    #[pyo3(get)]
    pub antennas: [f64; 2],
    #[pyo3(get)]
    pub timestamp: f64, // seconds since UNIX epoch
}

/// Execute an operation with automatic retry on transient failures
///
/// Handles brief USB interruptions with fast retries
/// Fallback to control loop's slower retry mechanism for persistent issues
fn with_retry<T, F>(mut op: F, attempts: u64) -> Result<T, Box<dyn std::error::Error>>
where
    F: FnMut() -> Result<T, Box<dyn std::error::Error>>,
{
    const RETRY_DELAY_MS: u64 = 20;

    for attempt in 0..attempts {
        match op() {
            Ok(val) => {
                if attempt > 0 {
                    info!("Serial I/O recovered after {} retries", attempt);
                }
                return Ok(val);
            }
            Err(e) if attempt < attempts - 1 => {
                // Only retry on transient errors
                let is_transient = e
                    .downcast_ref::<std::io::Error>()
                    .map(|io_err| {
                        matches!(
                            io_err.kind(),
                            std::io::ErrorKind::TimedOut | std::io::ErrorKind::Interrupted
                        )
                    })
                    .unwrap_or(false);

                if is_transient {
                    std::thread::sleep(Duration::from_millis(RETRY_DELAY_MS));
                } else {
                    // Non-transient error, fail immediately
                    return Err(e);
                }
            }
            Err(e) => return Err(e),
        }
    }
    unreachable!()
}

#[gen_stub_pymethods]
#[pymethods]
impl FullBodyPosition {
    #[new]
    pub fn new(body_yaw: f64, stewart: Vec<f64>, antennas: Vec<f64>) -> Self {
        if stewart.len() != 6 || antennas.len() != 2 {
            panic!("Stewart platform must have 6 positions and antennas must have 2 positions.");
        }
        FullBodyPosition {
            body_yaw,
            stewart: [
                stewart[0], stewart[1], stewart[2], stewart[3], stewart[4], stewart[5],
            ],
            antennas: [antennas[0], antennas[1]],
            timestamp: SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap_or(Duration::from_secs(0))
                .as_secs_f64(),
        }
    }

    fn __repr__(&self) -> pyo3::PyResult<String> {
        Ok(format!(
            "FullBodyPosition(body_yaw={:.3}, stewart={:?}, antennas={:?}, timestamp={:.3})",
            self.body_yaw, self.stewart, self.antennas, self.timestamp
        ))
    }
}

pub struct ReachyMiniControlLoop {
    loop_handle: Arc<Mutex<Option<std::thread::JoinHandle<()>>>>,
    stop_signal: Arc<Mutex<bool>>,
    tx: Sender<Queued>,
    hold_on_gap: bool,
    motion_relay: bool,
    last_position: Arc<Mutex<Result<FullBodyPosition, MotorError>>>,
    last_torque: Arc<Mutex<Result<bool, MotorError>>>,
    last_control_mode: Arc<Mutex<Result<u8, MotorError>>>,
    last_stats: Option<(Duration, Arc<Mutex<ControlLoopStats>>)>,
    motor_name_id: HashMap<String, u8>,
}

#[derive(Debug, Clone)]
pub enum MotorCommand {
    SetAllGoalPositions {
        positions: FullBodyPosition,
    },
    SetStewartPlatformPosition {
        position: [f64; 6],
    },
    SetBodyRotation {
        position: f64,
    },
    SetAntennasPositions {
        positions: [f64; 2],
    },
    EnableTorque(),
    CheckRelayIdle { tx: std::sync::mpsc::Sender<bool> },
    EnableTorqueOnIds {
        ids: Vec<u8>,
    },
    DisableTorque(),
    DisableTorqueOnIds {
        ids: Vec<u8>,
    },
    SetStewartPlatformGoalCurrent {
        current: [i16; 6],
    },
    SetStewartPlatformOperatingMode {
        mode: u8,
    },
    SetAntennasOperatingMode {
        mode: u8,
    },
    SetBodyRotationOperatingMode {
        mode: u8,
    },
    EnableStewartPlatform {
        enable: bool,
    },
    EnableBodyRotation {
        enable: bool,
    },
    EnableAntennas {
        enable: bool,
    },
    ReadRawBytes {
        id: u8,
        addr: u8,
        length: u8,
        tx: std::sync::mpsc::Sender<Vec<u8>>,
    },
    WriteRawBytes {
        id: u8,
        addr: u8,
        data: Vec<u8>,
    },

    WriteRawPacket {
        packet: Vec<u8>,
        tx: std::sync::mpsc::Sender<Vec<u8>>,
    },
}

#[gen_stub_pyclass]
#[pyclass]
#[derive(Clone)]
pub struct ControlLoopStats {
    #[pyo3(get)]
    pub period: Vec<f64>,
    #[pyo3(get)]
    pub read_dt: Vec<f64>,
    #[pyo3(get)]
    pub write_dt: Vec<f64>,
}

#[pymethods]
impl ControlLoopStats {
    fn __repr__(&self) -> pyo3::PyResult<String> {
        Ok(format!(
            "ControlLoopStats(period=~{:.2?}ms, read_dt=~{:.2?} ms, write_dt=~{:.2?} ms)",
            self.period.iter().sum::<f64>() / self.period.len() as f64 * 1000.0,
            self.read_dt.iter().sum::<f64>() / self.read_dt.len() as f64 * 1000.0,
            self.write_dt.iter().sum::<f64>() / self.write_dt.len() as f64 * 1000.0,
        ))
    }
}

impl std::fmt::Debug for ControlLoopStats {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{}", self.__repr__().unwrap())
    }
}

#[derive(Debug, Clone)]
pub enum MotorError {
    MissingMotors(Vec<String>),
    CommunicationError(),
    NoPowerError(),
    VoltageRampUpTimeoutError(u16, Duration),
    PortNotFound(String),
    CouldNotOpenPort(String),
}

impl std::error::Error for MotorError {}
impl std::fmt::Display for MotorError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            MotorError::MissingMotors(names) => {
                write!(f, "Missing motors: {:?}!", names)
            }
            MotorError::CommunicationError() => {
                write!(
                    f,
                    "Motor communication error! Check connections and power supply."
                )
            }
            MotorError::NoPowerError() => {
                write!(
                    f,
                    "No motors detected. Check if the power supply is connected and turned on!"
                )
            }
            MotorError::PortNotFound(port) => {
                write!(
                    f,
                    "Check if your USB cable is connected. Could not find port: {}!",
                    port
                )
            }
            MotorError::CouldNotOpenPort(port) => {
                write!(
                    f,
                    "Could not open serial port: {}! Check permissions and if the port is already in use.",
                    port
                )
            }
            MotorError::VoltageRampUpTimeoutError(voltage, duration) => {
                write!(
                    f,
                    "Voltage did not ramp up to 5V ({}V) within {:?}!",
                    voltage, duration
                )
            }
        }
    }
}

impl ReachyMiniControlLoop {
    pub fn new(
        serialport: String,
        read_position_loop_period: Duration,
        stats_pub_period: Option<Duration>,
        read_allowed_retries: u64,
        voltage_rampup_timeout: Duration,
    ) -> Result<Self, MotorError> {
        let stop_signal = Arc::new(Mutex::new(false));
        let stop_signal_clone = stop_signal.clone();

        let motion_relay = crate::tcp_serial::is_motion_relay(&serialport);
        let (tx, rx) = mpsc::channel(if motion_relay { 24 } else { 100 });

        let last_stats = stats_pub_period.map(|period| {
            (
                period,
                Arc::new(Mutex::new(ControlLoopStats {
                    period: Vec::new(),
                    read_dt: Vec::new(),
                    write_dt: Vec::new(),
                })),
            )
        });
        let last_stats_clone = last_stats.clone();

        // Validate serial port based on operating system

        // On Unix-like systems, check if the port path exists
        #[cfg(not(windows))]
        if !is_relay(&serialport) && !std::path::Path::new(&serialport).exists() {
            return Err(MotorError::PortNotFound(serialport));
        }
        // On Windows, validate COM port format
        #[cfg(windows)]
        if !serialport.starts_with("COM") && !is_relay(&serialport) {
            return Err(MotorError::PortNotFound(serialport));
        }

        let mut c = ReachyMiniMotorController::with_stop(serialport.as_str(), Some(stop_signal.clone()))
            .map_err(|e| {
                log::warn!("Motor transport could not open: {e}");
                MotorError::CouldNotOpenPort(serialport.clone())
            })?;

        match c.check_missing_ids() {
            Ok(missing_ids) if missing_ids.len() == 9 => {
                return Err(MotorError::NoPowerError());
            }
            Ok(missing_ids) if !missing_ids.is_empty() => {
                let id_to_name: HashMap<u8, String> = c
                    .get_motor_name_id()
                    .iter()
                    .map(|(name, id)| (id.clone(), name.clone()))
                    .collect();

                let missing_motors: Vec<String> = missing_ids
                    .iter()
                    .map(|id| {
                        id_to_name
                            .get(id)
                            .unwrap_or(&format!("Unknown({})", id))
                            .clone()
                    })
                    .collect();
                return Err(MotorError::MissingMotors(missing_motors));
            }
            Ok(_) => {}
            Err(_) => return Err(MotorError::CommunicationError()),
        }

        // Wait until voltage is stable at 5V
        info!("Waiting for voltage to be stable at 5V...");
        let mut current_voltage = with_retry(|| c.read_all_voltages(), read_allowed_retries)
            .map_err(|_| MotorError::CommunicationError())?;
        let start_time = SystemTime::now();
        while current_voltage
            .iter()
            .any(|&v| v < 45 && start_time.elapsed().unwrap() < voltage_rampup_timeout)
        {
            std::thread::sleep(Duration::from_millis(100));
            current_voltage = with_retry(|| c.read_all_voltages(), read_allowed_retries)
                .map_err(|_| MotorError::CommunicationError())?;
        }
        if current_voltage.iter().any(|&v| v < 45) {
            return Err(MotorError::VoltageRampUpTimeoutError(
                current_voltage.iter().cloned().min().unwrap_or(0),
                voltage_rampup_timeout,
            ));
        }
        info!(
            "Voltage is stable at ~5V: {:?} (took {:?})",
            current_voltage,
            start_time.elapsed().unwrap()
        );

        let motor_name_id = c.get_motor_name_id();

        // Reboot all motors on error status
        if is_relay(&serialport) {
            // Remote startup must not reboot or otherwise mutate motors.
            c.reject_unexpected_faults().map_err(|_| MotorError::CommunicationError())?;
        } else {
            c.reboot(true, Duration::from_secs(1))
                .map_err(|_| MotorError::CommunicationError())?;
        }

        // Init last position by trying to read current positions
        // If the init fails, it probably means we have an hardware issue
        // so it's better to fail.
        let last_position = read_pos(&mut c, read_allowed_retries)?;
        let last_torque = with_retry(|| c.is_torque_enabled(), read_allowed_retries)
            .map_err(|_| MotorError::CommunicationError())?;
        let last_control_mode = with_retry(
            || c.read_stewart_platform_operating_mode(),
            read_allowed_retries,
        )
        .map_err(|_| MotorError::CommunicationError())?[0];

        let last_position = Arc::new(Mutex::new(Ok(last_position)));
        let last_position_clone = last_position.clone();

        let last_torque = Arc::new(Mutex::new(Ok(last_torque)));
        let last_torque_clone = last_torque.clone();
        let last_control_mode = Arc::new(Mutex::new(Ok(last_control_mode)));
        let last_control_mode_clone = last_control_mode.clone();

        let hold_on_gap = c.hold_on_gap;
        let loop_handle = std::thread::spawn(move || {
            run(
                c,
                stop_signal_clone,
                rx,
                last_position_clone,
                last_torque_clone,
                last_control_mode_clone,
                last_stats_clone,
                read_position_loop_period,
                read_allowed_retries,
            );
        });

        Ok(ReachyMiniControlLoop {
            loop_handle: Arc::new(Mutex::new(Some(loop_handle))),
            stop_signal,
            motion_relay,
            hold_on_gap,
            tx,
            last_position,
            last_torque,
            last_control_mode,
            last_stats,
            motor_name_id,
        })
    }

    pub fn close(&self) {
        if let Ok(mut stop) = self.stop_signal.lock() {
            *stop = true;
        }
        match self.loop_handle.lock() {
            Ok(mut opt_handle) => {
                if let Some(handle) = opt_handle.take() {
                    if let Err(e) = handle.join() {
                        log::error!("Failed to join control loop thread: {:?}", e);
                    }
                }
            }
            Err(poisoned) => {
                // If the mutex is poisoned, try to recover the handle
                let mut opt_handle = poisoned.into_inner();
                if let Some(handle) = opt_handle.take() {
                    if let Err(e) = handle.join() {
                        log::error!("Failed to join control loop thread (poisoned): {:?}", e);
                    }
                }
            }
        }
    }

    pub fn get_motor_name_id(&self) -> HashMap<String, u8> {
        self.motor_name_id.clone()
    }

    pub fn push_command(
        &self,
        command: MotorCommand,
    ) -> Result<(), mpsc::error::SendError<MotorCommand>> {
        if self.motion_relay {
            let active_hold = self.hold_on_gap && relay_goal(&command)
                && matches!(*self.last_torque.lock().unwrap(), Ok(true));
            return enqueue_relay(&self.tx, command, active_hold).map_err(|e| {
                // A closed receiver or lost control command is still fatal.
                *self.stop_signal.lock().unwrap() = true;
                e
            });
        }
        self.tx.blocking_send(Queued(command, None))
            .map_err(|mpsc::error::SendError(Queued(cmd, _))| mpsc::error::SendError(cmd))
    }

    pub fn get_last_position(&self) -> Result<FullBodyPosition, MotorError> {
        let guard = match self.last_position.lock() {
            Ok(guard) => guard,
            Err(poisoned) => {
                log::error!("last_position mutex was poisoned");
                poisoned.into_inner()
            }
        };
        match &*guard {
            Ok(pos) => Ok(*pos),
            Err(e) => Err(e.clone()),
        }
    }

    pub fn is_torque_enabled(&self) -> Result<bool, MotorError> {
        let guard = match self.last_torque.lock() {
            Ok(guard) => guard,
            Err(poisoned) => {
                log::error!("last_torque mutex was poisoned");
                poisoned.into_inner()
            }
        };
        match &*guard {
            Ok(enabled) => Ok(*enabled),
            Err(e) => Err(e.clone()),
        }
    }

    pub fn get_control_mode(&self) -> Result<u8, MotorError> {
        let guard = match self.last_control_mode.lock() {
            Ok(guard) => guard,
            Err(poisoned) => {
                log::error!("last_control_mode mutex was poisoned");
                poisoned.into_inner()
            }
        };

        match &*guard {
            Ok(mode) => Ok(*mode),
            Err(e) => Err(e.clone()),
        }
    }

    pub fn get_stats(&self) -> Result<Option<ControlLoopStats>, MotorError> {
        match self.last_stats {
            Some((_, ref stats)) => {
                let guard = match stats.lock() {
                    Ok(guard) => guard,
                    Err(poisoned) => {
                        log::error!("last_stats mutex was poisoned");
                        poisoned.into_inner()
                    }
                };
                Ok(Some(guard.clone()))
            }
            None => Ok(None),
        }
    }

    pub fn relay_idle(&self) -> Result<bool, MotorError> {
        if !self.motion_relay { return Err(MotorError::CommunicationError()); }
        let (tx, rx) = std::sync::mpsc::channel();
        self.push_command(MotorCommand::CheckRelayIdle { tx })
            .map_err(|_| MotorError::CommunicationError())?;
        rx.recv_timeout(Duration::from_secs(1)).map_err(|_| MotorError::CommunicationError())
    }

    pub fn async_read_raw_bytes(
        &self,
        id: u8,
        addr: u8,
        length: u8,
    ) -> Result<Vec<u8>, MotorError> {
        let (tx, rx) = std::sync::mpsc::channel();
        let command = MotorCommand::ReadRawBytes { id, addr, length, tx };
        self.push_command(command)
            .map_err(|_| MotorError::CommunicationError())?;
        rx.recv_timeout(Duration::from_secs(1))
            .map_err(|_| MotorError::CommunicationError())
    }

    pub fn async_write_raw_bytes(&self, id: u8, addr: u8, data: Vec<u8>) -> Result<(), MotorError> {
        let command = MotorCommand::WriteRawBytes { id, addr, data };
        self.push_command(command)
            .map_err(|_| MotorError::CommunicationError())?;
        Ok(())
    }

    pub fn async_read_pid_gains(&self, id: u8) -> Result<(u16, u16, u16), MotorError> {
        // https://emanual.robotis.com/docs/en/dxl/x/xl330-m288/#velocity-i-gain
        const DIP_GAIN_ADDR: u8 = 80;

        self.async_read_raw_bytes(id, DIP_GAIN_ADDR, 3 * 2)
            .and_then(|data| {
                if data.len() != 6 {
                    return Err(MotorError::CommunicationError());
                }
                let d_gain = u16::from_le_bytes([data[0], data[1]]);
                let i_gain = u16::from_le_bytes([data[2], data[3]]);
                let p_gain = u16::from_le_bytes([data[4], data[5]]);
                Ok((p_gain, i_gain, d_gain))
            })
    }

    pub fn async_write_pid_gains(
        &self,
        id: u8,
        p_gain: u16,
        i_gain: u16,
        d_gain: u16,
    ) -> Result<(), MotorError> {
        // https://emanual.robotis.com/docs/en/dxl/x/xl330-m288/#velocity-i-gain
        const DIP_GAIN_ADDR: u8 = 80;

        let mut data = Vec::with_capacity(6);
        data.extend_from_slice(&d_gain.to_le_bytes());
        data.extend_from_slice(&i_gain.to_le_bytes());
        data.extend_from_slice(&p_gain.to_le_bytes());

        self.async_write_raw_bytes(id, DIP_GAIN_ADDR, data)
    }
}

impl Drop for ReachyMiniControlLoop {
    fn drop(&mut self) {
        self.close();
    }
}

// A batch ends at its first control command. Form complete Pollen updates
// in publication order before replacing earlier goals. A trailing head from
// the next update must never replace the head of an already complete pose.
fn relay_goal(cmd: &MotorCommand) -> bool {
    use MotorCommand::*;
    matches!(cmd, SetAllGoalPositions { .. } | SetStewartPlatformPosition { .. }
        | SetBodyRotation { .. } | SetAntennasPositions { .. })
}

// Only confirmed active DXL/4 targets may expire here. Never give a pose
// that waited out a network stall a new timestamp at the TCP boundary.
#[derive(Debug)]
struct Queued(MotorCommand, Option<Instant>);

impl Queued {
    fn expired(&self) -> bool {
        self.1.is_some_and(|start| start.elapsed() >= Duration::from_millis(50))
    }
}

fn enqueue_relay(tx: &Sender<Queued>, cmd: MotorCommand, active_hold: bool)
    -> Result<(), mpsc::error::SendError<MotorCommand>>
{
    let disposable = active_hold && relay_goal(&cmd);
    // Leave room for control traffic even when a snapshot or resume blocks.
    // Do not wait on Python's publishing thread or replay the backlog.
    match tx.try_reserve() {
        Ok(_) if disposable && tx.capacity() < 3 => Ok(()),
        Ok(slot) => {
            slot.send(Queued(cmd, disposable.then(Instant::now)));
            Ok(())
        }
        Err(mpsc::error::TrySendError::Full(_)) if disposable => Ok(()),
        Err(_) => Err(mpsc::error::SendError(cmd)),
    }
}

fn append_relay(pending: &mut VecDeque<Queued>, item: Queued) {
    use MotorCommand::*;
    if item.expired() { return; }
    let Queued(mut cmd, mut since) = item;
    if let SetAntennasPositions { positions: antennas } = cmd
        && let [.., Queued(SetStewartPlatformPosition { position: stewart }, head),
                    Queued(SetBodyRotation { position: body_yaw }, body)] = pending.make_contiguous()
    {
        since = (*head).or(*body).or(since);
        cmd = SetAllGoalPositions { positions: FullBodyPosition {
            stewart: *stewart, body_yaw: *body_yaw, antennas,
            timestamp: SystemTime::now().duration_since(UNIX_EPOCH).unwrap_or_default().as_secs_f64(),
        }};
    }
    if matches!(cmd, SetAllGoalPositions { .. } | DisableTorque()) {
        // All earlier entries are unsent goals, never control commands.
        pending.clear();
    } else if relay_goal(&cmd) {
        // Keep standalone groups in their latest arrival order.
        pending.retain(|old| std::mem::discriminant(&old.0) != std::mem::discriminant(&cmd));
    }
    pending.push_back(Queued(cmd, since));
}

fn relay_batch(rx: &mut mpsc::Receiver<Queued>, pending: &mut VecDeque<Queued>) {
    pending.retain(|item| !item.expired());
    if pending.back().is_some_and(|item| !relay_goal(&item.0)) {
        return;
    }
    for _ in 0..rx.len() {
        let Ok(item) = rx.try_recv() else { break };
        let barrier = !relay_goal(&item.0);
        append_relay(pending, item);
        if barrier { break; }
    }
}

// One shared window for the two remaining parts. Repeated head updates
// cannot extend the wait or cause us to read through a control command.
async fn next_relay_pose(rx: &mut mpsc::Receiver<Queued>, pending: &mut VecDeque<Queued>) {
    use MotorCommand::*;
    let deadline = time::Instant::now() + Duration::from_millis(1);
    for _ in 0..2 {
        if !matches!(pending.make_contiguous(),
            [Queued(SetStewartPlatformPosition { .. }, _)] |
            [Queued(SetStewartPlatformPosition { .. }, _), Queued(SetBodyRotation { .. }, _)]) {
            break;
        }
        let Ok(Some(cmd)) = time::timeout_at(deadline, rx.recv()).await else { break };
        append_relay(pending, cmd);
    }
}

fn run(
    mut c: ReachyMiniMotorController,
    stop_signal: Arc<Mutex<bool>>,
    mut rx: mpsc::Receiver<Queued>,
    last_position: Arc<Mutex<Result<FullBodyPosition, MotorError>>>,
    last_torque: Arc<Mutex<Result<bool, MotorError>>>,
    last_control_mode: Arc<Mutex<Result<u8, MotorError>>>,
    last_stats: Option<(Duration, Arc<Mutex<ControlLoopStats>>)>,
    read_position_loop_period: Duration,
    read_allowed_retries: u64,
) {
    tokio::runtime::Runtime::new().unwrap().block_on(async {
        let mut interval = time::interval(read_position_loop_period);
        let motion_relay = c.uses_motion_relay();
        let mut pending = VecDeque::new();
        let mut writes = 0;
        if motion_relay {
            interval.set_missed_tick_behavior(time::MissedTickBehavior::Skip);
        }

        // Stats related variables. Buffered locally and swapped into the shared
        // stats at each publish so they describe only the last window (otherwise
        // they would grow unbounded for the lifetime of the loop).
        let mut stats_t0 = std::time::Instant::now();
        let mut period = Vec::new();
        let mut read_dt = Vec::new();
        let mut write_dt = Vec::new();

        let mut last_read_tick = std::time::Instant::now();

        loop {
            // A burst of overdue polls must never starve a pending write.
            // Bound the converse as well: sample feedback after three writes.
            let next = if motion_relay {
                relay_batch(&mut rx, &mut pending);
                if writes >= 3 && !matches!(pending.front(), Some(Queued(MotorCommand::DisableTorque(), _))) {
                    interval.reset();
                    None
                } else {
                    if pending.is_empty() {
                        tokio::select! {
                            biased;
                            Some(cmd) = rx.recv() => {
                                append_relay(&mut pending, cmd);
                                relay_batch(&mut rx, &mut pending);
                            },
                            _ = interval.tick() => (),
                        }
                    }
                    next_relay_pose(&mut rx, &mut pending).await;
                    pending.pop_front()
                }
            } else {
                tokio::select! {
                    cmd = rx.recv() => cmd,
                    _ = interval.tick() => None,
                }
            };
            if motion_relay && *stop_signal.lock().unwrap() {
                break;
            }
            match next {
                Some(item) => {
                    if item.expired() { continue; }
                    let command = item.0;
                    if motion_relay { writes += 1; }
                    let write_tick = std::time::Instant::now();
                    let result = handle_commands(&mut c, last_torque.clone(), last_control_mode.clone(), command, read_allowed_retries, &stop_signal);
                    if motion_relay {
                        if let Err(error) = &result {
                            drop(rx);
                            eprintln!("Sticky controller stopped after a command failed: {error}");
                            *last_torque.lock().unwrap() = Err(MotorError::CommunicationError());
                            *last_position.lock().unwrap() = Err(MotorError::CommunicationError());
                            break;
                        }
                    }
                    if result.is_ok() {
                        if last_stats.is_some() {
                            let elapsed = write_tick.elapsed().as_secs_f64();
                            write_dt.push(elapsed);
                        }
                    }
                }
                None => {
                    writes = 0;
                    let read_tick = std::time::Instant::now();
                    if last_stats.is_some() {
                        period.push(read_tick.duration_since(last_read_tick).as_secs_f64());
                        last_read_tick = read_tick;
                    }

                    match read_pos(&mut c, read_allowed_retries) {
                        Ok(positions) => {
                            let now = std::time::SystemTime::now()
                                .duration_since(std::time::UNIX_EPOCH)
                                .unwrap_or_else(|_| std::time::Duration::from_secs(0));
                            let last = FullBodyPosition {
                                body_yaw: positions.body_yaw,
                                stewart: positions.stewart,
                                antennas: positions.antennas,
                                timestamp: now.as_secs_f64(),
                            };
                            if let Ok(mut pos) = last_position.lock() {
                                *pos = Ok(last);
                            }
                        },
                        Err(e) => {
                            if let Ok(mut pos) = last_position.lock() {
                                *pos = Err(e);
                            }
                            if motion_relay {
                                *last_torque.lock().unwrap() = Err(MotorError::CommunicationError());
                                break;
                            }
                        },
                    }
                    if last_stats.is_some() {
                        let elapsed = read_tick.elapsed().as_secs_f64();
                        read_dt.push(elapsed);
                    }

                    if let Some((stats_pub_period, stats)) = &last_stats
                        && stats_t0.elapsed() > *stats_pub_period {
                            // Swap the buffered window into the shared stats,
                            // leaving the local buffers empty for the next one.
                            let mut s = stats.lock().unwrap();
                            s.period = std::mem::take(&mut period);
                            s.read_dt = std::mem::take(&mut read_dt);
                            s.write_dt = std::mem::take(&mut write_dt);
                            drop(s);
                            stats_t0 = std::time::Instant::now();
                    }
                }
            }

            if *stop_signal.lock().unwrap() {
                if motion_relay {
                    break;
                }
                // Drain the command channel before exiting
                loop {
                    if rx.is_empty() {
                        break;
                    }
                    if let Some(Queued(command, _)) = rx.recv().await {
                        let _ = handle_commands(&mut c, last_torque.clone(), last_control_mode.clone(), command, read_allowed_retries, &stop_signal);
                    }
                }
                break;
            }
        }
    })
}

fn handle_commands(
    controller: &mut ReachyMiniMotorController,
    last_torque: Arc<Mutex<Result<bool, MotorError>>>,
    last_control_mode: Arc<Mutex<Result<u8, MotorError>>>,
    command: MotorCommand,
    read_allowed_retries: u64,
    stop_signal: &Mutex<bool>,
) -> Result<(), Box<dyn std::error::Error>> {
    use MotorCommand::*;

    match command {
        SetAllGoalPositions { positions } => controller
            .set_all_goal_positions([
                positions.body_yaw,
                positions.stewart[0],
                positions.stewart[1],
                positions.stewart[2],
                positions.stewart[3],
                positions.stewart[4],
                positions.stewart[5],
                positions.antennas[0],
                positions.antennas[1],
            ])
            .map(|_| ()),
        SetStewartPlatformPosition { position } => controller
            .set_stewart_platform_position(position)
            .map(|_| ()),
        SetBodyRotation { position } => controller.set_body_rotation(position).map(|_| ()),
        SetAntennasPositions { positions } => {
            controller.set_antennas_positions(positions).map(|_| ())
        }
        CheckRelayIdle { tx } => {
            let _ = tx.send(controller.relay_idle()?);
            Ok(())
        }
        EnableTorque() => {
            let res = controller.enable_unless_stopped(|| *stop_signal.lock().unwrap());
            if res.is_ok()
                && let Ok(mut torque) = last_torque.lock()
            {
                *torque = Ok(true);
            }
            res.map(|_| ())
        }
        EnableTorqueOnIds { ids } => {
            let res = controller.enable_torque_on_ids(&ids);
            if res.is_ok()
                && let Ok(mut torque) = last_torque.lock()
            {
                *torque = Ok(true);
            }
            res.map(|_| ())
        }
        DisableTorque() => {
            let res = controller.disable_torque();
            if res.is_ok()
                && let Ok(mut torque) = last_torque.lock()
            {
                *torque = Ok(false);
            }
            res.map(|_| ())
        }
        DisableTorqueOnIds { ids } => {
            let res = controller.disable_torque_on_ids(&ids);
            if res.is_ok()
                && let Ok(mut torque) = last_torque.lock()
            {
                *torque = Ok(false);
            }
            res.map(|_| ())
        }
        SetStewartPlatformGoalCurrent { current } => controller
            .set_stewart_platform_goal_current(current)
            .map(|_| ()),
        SetStewartPlatformOperatingMode { mode } => {
            let res = controller.set_stewart_platform_operating_mode(mode);
            if res.is_ok()
                && let Ok(mut control_mode) = last_control_mode.lock()
            {
                *control_mode = Ok(mode);
            }
            res.map(|_| ())
        }
        SetAntennasOperatingMode { mode } => {
            controller.set_antennas_operating_mode(mode).map(|_| ())
        }
        SetBodyRotationOperatingMode { mode } => controller
            .set_body_rotation_operating_mode(mode)
            .map(|_| ()),
        EnableStewartPlatform { enable } => {
            controller.enable_stewart_platform(enable).map(|_| ())
        }
        EnableBodyRotation { enable } => controller.enable_body_rotation(enable).map(|_| ()),
        EnableAntennas { enable } => controller.enable_antennas(enable).map(|_| ()),
        ReadRawBytes { id, addr, length, tx } => {
            let data = with_retry(
                || controller.read_raw_bytes(id, addr, length),
                read_allowed_retries,
            )?;
            let _ = tx.send(data);
            Ok(())
        }
        WriteRawBytes { id, addr, data } => {
            controller.write_raw_bytes(id, addr, &data).map(|_| ())
        }
        WriteRawPacket { packet, tx } => {
            let response = controller.write_raw_packet(&packet)?;
            tx.send(response)?;
            Ok(())
        }
    }
}

pub fn read_pos(
    c: &mut ReachyMiniMotorController,
    read_allowed_retries: u64,
) -> Result<FullBodyPosition, MotorError> {
    with_retry(|| c.read_all_positions(), read_allowed_retries)
        .map(|positions| {
            let now = std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap_or_else(|_| std::time::Duration::from_secs(0));
            FullBodyPosition {
                body_yaw: positions[0],
                stewart: [
                    positions[1],
                    positions[2],
                    positions[3],
                    positions[4],
                    positions[5],
                    positions[6],
                ],
                antennas: [positions[7], positions[8]],
                timestamp: now.as_secs_f64(),
            }
        })
        .map_err(|error| {
            if c.uses_motion_relay() {
                eprintln!("Sticky position read failed: {error}");
            }
            MotorError::CommunicationError()
        })
}

#[cfg(test)]
mod relay_batch_tests {
    use super::{MotorCommand::*, *};

    #[test]
    fn active_hold_sheds_pose_backlog_but_keeps_disable() {
        let (tx, mut rx) = mpsc::channel(24);
        for i in 0..250 {
            let p = i as f64;
            enqueue_relay(&tx, SetStewartPlatformPosition { position: [p; 6] }, true).unwrap();
            enqueue_relay(&tx, SetBodyRotation { position: p }, true).unwrap();
            enqueue_relay(&tx, SetAntennasPositions { positions: [p; 2] }, true).unwrap();
        }
        assert_eq!(rx.len(), 21);
        enqueue_relay(&tx, DisableTorque(), true).unwrap();
        let mut batch = VecDeque::new();
        relay_batch(&mut rx, &mut batch);
        assert!(matches!(batch.pop_front(), Some(Queued(DisableTorque(), None))));
        assert!(batch.is_empty() && rx.is_empty());
        drop(rx);
        assert!(enqueue_relay(&tx, SetBodyRotation { position: 1. }, true).is_err());
    }

    #[test]
    fn resume_discards_old_local_targets_and_accepts_a_fresh_pose() {
        let (tx, mut rx) = mpsc::channel(24);
        let old = Some(Instant::now() - Duration::from_secs(5));
        let mut batch = VecDeque::from([Queued(SetBodyRotation { position: 1. }, old)]);
        tx.try_send(Queued(SetAntennasPositions { positions: [2.; 2] }, old)).unwrap();
        relay_batch(&mut rx, &mut batch);
        assert!(batch.is_empty());
        enqueue_relay(&tx, SetStewartPlatformPosition { position: [3.; 6] }, true).unwrap();
        enqueue_relay(&tx, SetBodyRotation { position: 3. }, true).unwrap();
        enqueue_relay(&tx, SetAntennasPositions { positions: [3.; 2] }, true).unwrap();
        relay_batch(&mut rx, &mut batch);
        assert!(matches!(batch.pop_front(), Some(Queued(SetAllGoalPositions { positions }, Some(_)))
            if positions.body_yaw == 3. && positions.stewart == [3.; 6] && positions.antennas == [3.; 2]));
        assert!(batch.is_empty());
    }

    #[test]
    fn legacy_preload_and_control_overload_still_fail() {
        let (tx, mut rx) = mpsc::channel(1);
        enqueue_relay(&tx, SetBodyRotation { position: 0. }, false).unwrap();
        assert!(enqueue_relay(&tx, SetBodyRotation { position: 2. }, false).is_err());
        assert!(enqueue_relay(&tx, EnableTorque(), true).is_err());
        assert!(matches!(rx.try_recv(), Ok(Queued(SetBodyRotation { position: 0. }, None))));
    }

    #[test]
    fn split_publication_does_not_mix_two_poses() {
        let (tx, mut rx) = mpsc::channel(24);
        let mut batch = VecDeque::new();
        enqueue_relay(&tx, SetStewartPlatformPosition { position: [1.; 6] }, false).unwrap();
        enqueue_relay(&tx, SetBodyRotation { position: 1. }, false).unwrap();
        enqueue_relay(&tx, SetAntennasPositions { positions: [1.; 2] }, false).unwrap();
        enqueue_relay(&tx, SetStewartPlatformPosition { position: [2.; 6] }, false).unwrap();
        relay_batch(&mut rx, &mut batch);
        assert!(matches!(batch.pop_front().map(|q| q.0), Some(SetAllGoalPositions { positions })
            if positions.stewart == [1.; 6] && positions.body_yaw == 1. && positions.antennas == [1.; 2]));
        enqueue_relay(&tx, SetBodyRotation { position: 2. }, false).unwrap();
        enqueue_relay(&tx, SetAntennasPositions { positions: [2.; 2] }, false).unwrap();
        relay_batch(&mut rx, &mut batch);
        assert!(matches!(batch.pop_front().map(|q| q.0), Some(SetAllGoalPositions { positions })
            if positions.stewart == [2.; 6] && positions.body_yaw == 2. && positions.antennas == [2.; 2]));
        assert!(batch.is_empty());
    }

    #[test]
    fn queued_whole_poses_collapse_and_disable_discards_unsent_targets() {
        let (tx, mut rx) = mpsc::channel(24);
        let mut batch = VecDeque::new();
        for p in [1., 2.] {
            enqueue_relay(&tx, SetAllGoalPositions { positions: FullBodyPosition {
                body_yaw: p, stewart: [p; 6], antennas: [p; 2], timestamp: p,
            }}, false).unwrap();
        }
        relay_batch(&mut rx, &mut batch);
        assert!(matches!(batch.front().map(|q| &q.0), Some(SetAllGoalPositions { positions })
            if positions.timestamp == 2.));
        assert_eq!(batch.len(), 1);
        enqueue_relay(&tx, SetBodyRotation { position: 3. }, false).unwrap();
        enqueue_relay(&tx, DisableTorque(), false).unwrap();
        enqueue_relay(&tx, SetBodyRotation { position: 4. }, false).unwrap();
        relay_batch(&mut rx, &mut batch);
        assert!(matches!(batch.pop_front().map(|q| q.0), Some(DisableTorque())));
        assert!(batch.is_empty());
        assert!(matches!(rx.try_recv().map(|q| q.0), Ok(SetBodyRotation { position: 4. })));
    }

    #[test]
    fn unfinished_groups_and_disable_stay_on_their_side_of_a_read() {
        let (tx, mut rx) = mpsc::channel(24);
        let (reply, _recv) = std::sync::mpsc::channel();
        let mut batch = VecDeque::new();
        enqueue_relay(&tx, SetStewartPlatformPosition { position: [1.; 6] }, false).unwrap();
        enqueue_relay(&tx, SetBodyRotation { position: 1. }, false).unwrap();
        enqueue_relay(&tx, CheckRelayIdle { tx: reply }, false).unwrap();
        enqueue_relay(&tx, SetAntennasPositions { positions: [2.; 2] }, false).unwrap();
        enqueue_relay(&tx, DisableTorque(), false).unwrap();
        relay_batch(&mut rx, &mut batch);
        assert!(matches!(batch.pop_front().map(|q| q.0), Some(SetStewartPlatformPosition { .. })));
        relay_batch(&mut rx, &mut batch);
        assert!(matches!(batch.pop_front().map(|q| q.0), Some(SetBodyRotation { position: 1. })));
        assert!(matches!(batch.pop_front().map(|q| q.0), Some(CheckRelayIdle { .. })));
        relay_batch(&mut rx, &mut batch);
        assert!(matches!(batch.pop_front().map(|q| q.0), Some(DisableTorque())));
        assert!(batch.is_empty());
    }

    #[test]
    fn coalesce_pose_without_crossing_enable_barrier() {
        let (tx, mut rx) = mpsc::channel(24);
        for p in [1., 2.] {
            enqueue_relay(&tx, SetStewartPlatformPosition { position: [p; 6] }, false).unwrap();
            enqueue_relay(&tx, SetBodyRotation { position: p }, false).unwrap();
            enqueue_relay(&tx, SetAntennasPositions { positions: [p; 2] }, false).unwrap();
        }
        enqueue_relay(&tx, EnableTorque(), false).unwrap();
        enqueue_relay(&tx, SetBodyRotation { position: 3. }, false).unwrap();
        let mut batch = VecDeque::new();
        relay_batch(&mut rx, &mut batch);
        assert!(matches!(batch.pop_front().map(|q| q.0), Some(SetAllGoalPositions { positions })
            if positions.stewart == [2.; 6] && positions.body_yaw == 2. && positions.antennas == [2.; 2]));
        assert!(matches!(batch.pop_front().map(|q| q.0), Some(EnableTorque())));
        assert!(batch.is_empty());
        assert!(matches!(rx.try_recv().map(|q| q.0), Ok(SetBodyRotation { position: 3. })));
    }

    #[test]
    fn live_pose_combines_once_and_does_not_fill_missing_groups() {
        tokio::runtime::Runtime::new().unwrap().block_on(async {
            let (tx, mut rx) = mpsc::channel(8);
            let head = SetStewartPlatformPosition { position: [1.; 6] };
            let mut batch = VecDeque::from([Queued(head.clone(), None)]);
            enqueue_relay(&tx, SetBodyRotation { position: 2. }, false).unwrap();
            enqueue_relay(&tx, SetAntennasPositions { positions: [3.; 2] }, false).unwrap();
            next_relay_pose(&mut rx, &mut batch).await;
            assert!(matches!(batch.pop_front().map(|q| q.0), Some(SetAllGoalPositions { positions })
                if positions.stewart == [1.; 6] && positions.body_yaw == 2. && positions.antennas == [3.; 2]));
            batch.push_back(Queued(head, None));
            enqueue_relay(&tx, DisableTorque(), false).unwrap();
            enqueue_relay(&tx, SetBodyRotation { position: 4. }, false).unwrap();
            next_relay_pose(&mut rx, &mut batch).await;
            assert!(matches!(batch.pop_front().map(|q| q.0), Some(DisableTorque())));
            assert!(batch.is_empty());
            assert!(matches!(rx.try_recv().map(|q| q.0), Ok(SetBodyRotation { position: 4. })));
        });
    }
}
