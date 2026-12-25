use std::{collections::HashMap, time::Duration};

use log::warn;
use rustypot::servo::dynamixel::xl330;
use crate::tcp_serial::{TcpSerial, is_motion_relay, is_relay};

pub struct ReachyMiniMotorController {
    dph_v2: rustypot::DynamixelProtocolHandler,
    serial_port: Box<dyn serialport::SerialPort>,
    all_ids: [u8; 9],
    motion_relay: bool,
    motion_torque_enabled: bool,
    pub(crate) hold_on_gap: bool,
    passive: [bool; 2],
    feedback_slots: Option<crate::tcp_serial::PassiveSlots>,
}

const ANTENNAS_IDS: [u8; 2] = [17, 18]; // Right and Left antennas
const STEWART_PLATFORM_IDS: [u8; 6] = [11, 12, 13, 14, 15, 16];
const BODY_ROTATION_ID: u8 = 10;

// Keep measured feedback unchanged. Only the command slots are neutral.
// Firmware must independently observe the boundary and omit those IDs.
fn passive_preload(position: &mut [Vec<u8>], jitter: bool) -> [bool; 2] {
    let mut mask = [false; 2];
    for (slot, disabled) in position[7..9].iter_mut().zip(&mut mask) {
        let raw = i32::from_le_bytes(slot.as_slice().try_into().unwrap());
        if matches!(raw, -1 | 0 | 4095 | 4096) || (jitter && matches!(raw, 1 | 4094)) {
            *disabled = true;
            slot.copy_from_slice(&2048i32.to_le_bytes());
        }
    }
    mask
}

// Match the Stick's one-tick feedback tolerance. Three observations within
// one tick distinguish encoder jitter from successive one-tick movement.
fn stable_preload_positions<F>(mut read: F) -> Result<Vec<Vec<u8>>, Box<dyn std::error::Error>>
where
    F: FnMut() -> Result<Vec<Vec<u8>>, Box<dyn std::error::Error>>,
{
    let mut recent = [[0i32; 9]; 3];
    for attempt in 0..4 {
        let sample = read()?;
        if sample.len() != 9 || sample.iter().any(|value| value.len() != 4) {
            return Err("incomplete relay preload position".into());
        }
        let slot = attempt % recent.len();
        for (tick, bytes) in recent[slot].iter_mut().zip(&sample) {
            *tick = i32::from_le_bytes(bytes.as_slice().try_into().unwrap());
        }
        let [first, second, third] = &recent;
        if attempt >= recent.len() - 1
            && first.iter().zip(second).zip(third).all(|((&a, &b), &c)| {
                a.max(b).max(c).abs_diff(a.min(b).min(c)) <= 1
            })
        {
            return Ok(sample);
        }
    }
    Err("relay positions did not stabilize".into())
}

impl ReachyMiniMotorController {
    pub fn new(serialport: &str) -> Result<Self, Box<dyn std::error::Error>> {
        Self::with_stop(serialport, None)
    }

    pub(crate) fn with_stop(serialport: &str, stop: Option<std::sync::Arc<std::sync::Mutex<bool>>>)
        -> Result<Self, Box<dyn std::error::Error>>
    {
        let dph_v2 = rustypot::DynamixelProtocolHandler::v2();

        let mut feedback_slots = None;
        let mut hold_on_gap = false;
        let serial_port: Box<dyn serialport::SerialPort> = if is_relay(serialport) {
            let token = std::env::var("STICKS3_SERIAL_TOKEN")
                .map_err(|_| "STICKS3_SERIAL_TOKEN is required")?;
            let mut port = TcpSerial::connect(serialport, &token)?;
            port.stop_signal = stop;
            feedback_slots = port.passive_slots();
            hold_on_gap = port.holds_on_gap();
            Box::new(port)
        } else {
            serialport::new(serialport, 1_000_000)
                .timeout(Duration::from_millis(10)).open()?
        };

        let all_ids = [
            BODY_ROTATION_ID,
            STEWART_PLATFORM_IDS[0],
            STEWART_PLATFORM_IDS[1],
            STEWART_PLATFORM_IDS[2],
            STEWART_PLATFORM_IDS[3],
            STEWART_PLATFORM_IDS[4],
            STEWART_PLATFORM_IDS[5],
            ANTENNAS_IDS[0],
            ANTENNAS_IDS[1],
        ];

        Ok(Self {
            dph_v2,
            serial_port,
            all_ids,
            motion_relay: is_motion_relay(serialport),
            motion_torque_enabled: false,
            hold_on_gap,
            passive: [false; 2],
            feedback_slots,
        })
    }

    pub fn reject_unexpected_faults(&mut self) -> Result<(), Box<dyn std::error::Error>> {
        let errors = xl330::sync_read_hardware_error_status(&self.dph_v2, self.serial_port.as_mut(), &self.all_ids)?;
        if errors.iter().any(|&e| e != 0 && e != 1) { return Err("remote motor fault".into()); }
        Ok(())
    }
    pub fn get_motor_name_id(&self) -> HashMap<String, u8> {
        let mut motor_id_name = HashMap::new();
        motor_id_name.insert("body_rotation".to_string(), BODY_ROTATION_ID);
        motor_id_name.insert("stewart_1".to_string(), STEWART_PLATFORM_IDS[0]);
        motor_id_name.insert("stewart_2".to_string(), STEWART_PLATFORM_IDS[1]);
        motor_id_name.insert("stewart_3".to_string(), STEWART_PLATFORM_IDS[2]);
        motor_id_name.insert("stewart_4".to_string(), STEWART_PLATFORM_IDS[3]);
        motor_id_name.insert("stewart_5".to_string(), STEWART_PLATFORM_IDS[4]);
        motor_id_name.insert("stewart_6".to_string(), STEWART_PLATFORM_IDS[5]);
        motor_id_name.insert("right_antenna".to_string(), ANTENNAS_IDS[0]);
        motor_id_name.insert("left_antenna".to_string(), ANTENNAS_IDS[1]);
        motor_id_name
    }

    pub fn reboot(
        &mut self,
        on_error_status_only: bool,
        reboot_timeout: Duration,
    ) -> Result<(), Box<dyn std::error::Error>> {
        let mut error_status = Vec::new();

        if on_error_status_only {
            error_status = xl330::sync_read_hardware_error_status(
                &self.dph_v2,
                self.serial_port.as_mut(),
                &self.all_ids,
            )?;
        }

        let faulty_ids: Vec<u8> = if on_error_status_only {
            self.all_ids
                .iter()
                .zip(error_status.iter())
                // Ignore input voltage error (status == 1) for reboot decision.
                .filter_map(|(&id, &status)| {
                    if status != 0 && status != 1 {
                        Some(id)
                    } else {
                        None
                    }
                })
                .collect()
        } else {
            self.all_ids.to_vec()
        };

        let name2id = self.get_motor_name_id();
        let id2name: HashMap<u8, String> =
            name2id.into_iter().map(|(name, id)| (id, name)).collect();

        for id in &faulty_ids {
            let name = id2name.get(id).unwrap();
            warn!("Rebooting motor {} (id={})", name, id);
            self.dph_v2.reboot(self.serial_port.as_mut(), *id as u8)?;
        }

        let mut missing_ids = faulty_ids.clone();
        let start_time = std::time::Instant::now();
        while !missing_ids.is_empty() && start_time.elapsed() < reboot_timeout {
            std::thread::sleep(Duration::from_millis(100));
            missing_ids = missing_ids
                .into_iter()
                .filter(|id| {
                    let ping_result = self.dph_v2.ping(self.serial_port.as_mut(), *id);
                    match ping_result {
                        Ok(res) => !res,
                        Err(_) => true,
                    }
                })
                .collect();
        }
        for id in &missing_ids {
            let name = id2name.get(id).unwrap();
            warn!(
                "Motor {} (id={}) did not respond after reboot within timeout",
                name, id
            );
        }

        if missing_ids.is_empty() {
            Ok(())
        } else {
            let names = missing_ids
                .iter()
                .map(|id| id2name.get(id).unwrap().to_string())
                .collect::<Vec<String>>();
            Err(format!(
                "Some motors did not respond after reboot ({:?} - ids: {:?})",
                names, missing_ids
            )
            .into())
        }
    }

    pub fn check_missing_ids(&mut self) -> Result<Vec<u8>, Box<dyn std::error::Error>> {
        if self.motion_relay {
            let rows = self.dph_v2.sync_read(self.serial_port.as_mut(), &self.all_ids, 7, 1)?;
            if rows.len() != self.all_ids.len() { return Err("incomplete ID scan".into()); }
            return Ok(self.all_ids.iter().copied().zip(rows)
                .filter_map(|(id, row)| (row.as_slice() != [id]).then_some(id)).collect());
        }
        let mut missing_ids = Vec::new();

        for id in self.all_ids {
            if xl330::read_id(&self.dph_v2, self.serial_port.as_mut(), id).is_err() {
                missing_ids.push(id);
            }
        }

        Ok(missing_ids)
    }

    /// Read the current input voltage of all servos.
    /// Returns an array of 9 input voltages in the following order:
    /// [body_rotation, stewart_1, stewart_2, stewart_3, stewart_4, stewart_5, stewart_6, antenna_right, antenna_left]
    pub fn read_all_voltages(&mut self) -> Result<[u16; 9], Box<dyn std::error::Error>> {
        let volt = xl330::sync_read_present_input_voltage(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &self.all_ids,
        )?;
        
        volt.try_into()
            .map_err(|_| "Invalid voltage array length: expected 9 elements".into())
    }
        

    /// Read the current position of all servos.
    /// Returns an array of 9 positions in the following order:
    /// [body_rotation, stewart_1, stewart_2, stewart_3, stewart_4, stewart_5, stewart_6, antenna_right, antenna_left]
    pub fn read_all_positions(&mut self) -> Result<[f64; 9], Box<dyn std::error::Error>> {
        let pos = xl330::sync_read_present_position(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &self.all_ids,
        )?;
        
        pos.try_into()
            .map_err(|_| "Invalid position array length: expected 9 elements".into())
    }

    /// Set the goal position of all servos.
    /// The positions array must be in the following order:
    /// [body_rotation, stewart_1, stewart_2, stewart_3, stewart_4, stewart_5, stewart_6, antenna_right, antenna_left]
    pub fn set_all_goal_positions(
        &mut self,
        positions: [f64; 9],
    ) -> Result<(), Box<dyn std::error::Error>> {
        if self.motion_relay && !self.motion_torque_enabled {
            return Ok(());
        }
        let mut positions = positions;
        for (slot, disabled) in positions[7..].iter_mut().zip(self.passive) {
            if disabled { *slot = 0.0; }
        }
        xl330::sync_write_goal_position(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &self.all_ids,
            &positions,
        )?;

        Ok(())
    }

    pub fn set_antennas_positions(
        &mut self,
        positions: [f64; 2],
    ) -> Result<(), Box<dyn std::error::Error>> {
        if self.motion_relay && !self.motion_torque_enabled {
            return Ok(());
        }
        let mut positions = positions;
        for (slot, disabled) in positions[0..].iter_mut().zip(self.passive) {
            if disabled { *slot = 0.0; }
        }
        xl330::sync_write_goal_position(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &ANTENNAS_IDS,
            &positions,
        )?;

        Ok(())
    }

    pub fn set_stewart_platform_position(
        &mut self,
        position: [f64; 6],
    ) -> Result<(), Box<dyn std::error::Error>> {
        if self.motion_relay && !self.motion_torque_enabled {
            return Ok(());
        }
        xl330::sync_write_goal_position(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &STEWART_PLATFORM_IDS,
            &position,
        )?;

        Ok(())
    }
    pub fn set_body_rotation(&mut self, position: f64) -> Result<(), Box<dyn std::error::Error>> {
        if self.motion_relay && !self.motion_torque_enabled {
            return Ok(());
        }
        xl330::sync_write_goal_position(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &[BODY_ROTATION_ID],
            &[position],
        )?;

        Ok(())
    }

    pub fn is_torque_enabled(&mut self) -> Result<bool, Box<dyn std::error::Error>> {
        let xl_torque =
            xl330::sync_read_torque_enable(&self.dph_v2, self.serial_port.as_mut(), &self.all_ids)?;

        Ok(xl_torque.iter().all(|&x| x))
    }

    pub(crate) fn relay_idle(&mut self) -> Result<bool, Box<dyn std::error::Error>> {
        if !self.motion_relay { return Err("motion relay required".into()); }
        for address in [64, 98] {
            let rows = self.dph_v2.sync_read(self.serial_port.as_mut(), &self.all_ids, address, 1)?;
            if rows.len() != self.all_ids.len() || rows.iter().any(|v| v.as_slice() != [0]) {
                return Ok(false);
            }
        }
        Ok(true)
    }

    pub fn enable_torque(&mut self) -> Result<(), Box<dyn std::error::Error>> {
        self.enable_unless_stopped(|| false)
    }

    pub(crate) fn enable_unless_stopped(&mut self, stopped: impl Fn() -> bool) -> Result<(), Box<dyn std::error::Error>> {
        if !self.motion_relay {
            return self.set_torque(true);
        }
        if self.motion_torque_enabled {
            return Ok(());
        }
        // Pollen normally preloads in radians before calling enable_torque.
        // Preserve raw ticks and preload the whole pose in one Sync Write.
        let bus = self.serial_port.as_mut();
        if stopped() { return Err("controller stopped before motor preparation".into()); }
        bus.write_all(crate::tcp_serial::APP_ENABLE)?;
        let mut position = stable_preload_positions(|| {
            if stopped() { return Err("controller stopped before preload".into()); }
            Ok(self.dph_v2.sync_read(bus, &self.all_ids, 132, 4)?)
        })?;
        if stopped() { return Err("controller stopped before preload".into()); }
        if std::env::var("STICKS3_ANTENNA_ISOLATION").as_deref() == Ok("1") {
            let jitter = std::env::var("STICKS3_ANTENNA_JITTER").as_deref() == Ok("1");
            self.passive = passive_preload(&mut position, jitter);
            let slots = self.feedback_slots.as_ref().ok_or("missing local feedback channel")?;
            slots.replace(self.passive);
        }
        self.dph_v2.sync_write(bus, &self.all_ids, 116, &position)?;
        if stopped() { return Err("controller stopped before torque enable".into()); }
        self.set_torque(true)?;
        self.motion_torque_enabled = true;
        Ok(())
    }

    pub(crate) fn uses_motion_relay(&self) -> bool {
        self.motion_relay
    }

    pub fn enable_torque_on_ids(&mut self, ids: &[u8]) -> Result<(), Box<dyn std::error::Error>> {
        self.set_torque_on_ids(ids, true)
    }

    pub fn disable_torque(&mut self) -> Result<(), Box<dyn std::error::Error>> {
        self.motion_torque_enabled = false;
        self.set_torque(false)
    }

    pub fn disable_torque_on_ids(&mut self, ids: &[u8]) -> Result<(), Box<dyn std::error::Error>> {
        self.set_torque_on_ids(ids, false)
    }

    fn set_torque(&mut self, enable: bool) -> Result<(), Box<dyn std::error::Error>> {
        xl330::sync_write_torque_enable(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &self.all_ids,
            &[enable; 9],
        )?;

        Ok(())
    }

    fn set_torque_on_ids(
        &mut self,
        ids: &[u8],
        enable: bool,
    ) -> Result<(), Box<dyn std::error::Error>> {
        let enables = vec![enable; ids.len()];
        xl330::sync_write_torque_enable(&self.dph_v2, self.serial_port.as_mut(), ids, &enables)?;

        Ok(())
    }

    pub fn set_stewart_platform_goal_current(
        &mut self,
        current: [i16; 6],
    ) -> Result<(), Box<dyn std::error::Error>> {
        xl330::sync_write_goal_current(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &STEWART_PLATFORM_IDS,
            &current,
        )?;

        Ok(())
    }

    pub fn read_stewart_platform_current(
        &mut self,
    ) -> Result<[i16; 6], Box<dyn std::error::Error>> {
        let currents = xl330::sync_read_present_current(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &STEWART_PLATFORM_IDS,
        )?;

        currents.try_into()
            .map_err(|_| "Invalid current array length: expected 6 elements".into())
    }

    pub fn set_stewart_platform_operating_mode(
        &mut self,
        mode: u8,
    ) -> Result<(), Box<dyn std::error::Error>> {
        xl330::sync_write_operating_mode(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &STEWART_PLATFORM_IDS,
            &[mode; 6],
        )?;

        Ok(())
    }

    pub fn read_stewart_platform_operating_mode(
        &mut self,
    ) -> Result<[u8; 6], Box<dyn std::error::Error>> {
        let modes = xl330::sync_read_operating_mode(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &STEWART_PLATFORM_IDS,
        )?;

        modes.try_into()
            .map_err(|_| "Invalid mode array length: expected 6 elements".into())
    }

    pub fn set_antennas_operating_mode(
        &mut self,
        mode: u8,
    ) -> Result<(), Box<dyn std::error::Error>> {
        xl330::sync_write_operating_mode(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &ANTENNAS_IDS,
            &[mode; 2],
        )?;

        Ok(())
    }

    pub fn set_body_rotation_operating_mode(
        &mut self,
        mode: u8,
    ) -> Result<(), Box<dyn std::error::Error>> {
        xl330::sync_write_operating_mode(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &[BODY_ROTATION_ID],
            &[mode],
        )?;

        Ok(())
    }

    pub fn enable_body_rotation(&mut self, enable: bool) -> Result<(), Box<dyn std::error::Error>> {
        xl330::sync_write_torque_enable(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &[BODY_ROTATION_ID],
            &[enable],
        )?;

        Ok(())
    }

    pub fn enable_antennas(&mut self, enable: bool) -> Result<(), Box<dyn std::error::Error>> {
        xl330::sync_write_torque_enable(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &ANTENNAS_IDS,
            &[enable; 2],
        )?;

        Ok(())
    }

    pub fn enable_stewart_platform(
        &mut self,
        enable: bool,
    ) -> Result<(), Box<dyn std::error::Error>> {
        xl330::sync_write_torque_enable(
            &self.dph_v2,
            self.serial_port.as_mut(),
            &STEWART_PLATFORM_IDS,
            &[enable; 6],
        )?;

        Ok(())
    }

    pub fn read_raw_bytes(
        &mut self,
        id: u8,
        address: u8,
        length: u8,
    ) -> Result<Vec<u8>, Box<dyn std::error::Error>> {
        self.dph_v2
            .read(self.serial_port.as_mut(), id, address, length)
    }

    pub fn write_raw_bytes(
        &mut self,
        id: u8,
        address: u8,
        data: &[u8],
    ) -> Result<(), Box<dyn std::error::Error>> {
        self.dph_v2
            .write(self.serial_port.as_mut(), id, address, data)
    }

    pub fn write_raw_packet(&mut self, data: &[u8]) -> Result<Vec<u8>, std::io::Error> {
        self.serial_port.write_all(data)?;
        self.serial_port.flush()?;

        let mut n = self.serial_port.bytes_to_read()? as usize;
        let start = std::time::Instant::now();
        while n == 0 && start.elapsed() < Duration::from_millis(10) {
            std::thread::sleep(Duration::from_millis(5));
            n = self.serial_port.bytes_to_read()? as usize;
        }
        let mut buff = vec![0u8; n];
        self.serial_port.read_exact(&mut buff)?;

        Ok(buff)
    }
}

#[cfg(test)]
mod preload_stability_tests {
    use super::stable_preload_positions;

    #[test]
    fn passive_slots_are_antenna_only() {
        for tick in [-1i32, 0, 1, 4094, 4095, 4096] {
            let mut raw = vec![tick.to_le_bytes().to_vec(); 9];
            raw[8] = 4078i32.to_le_bytes().to_vec();
            if matches!(tick, 1 | 4094) {
                assert_eq!(super::passive_preload(&mut raw, false), [false, false]);
            }
            assert_eq!(super::passive_preload(&mut raw, true), [true, false]);
            assert_eq!(raw[0], tick.to_le_bytes());
            assert_eq!(raw[7], 2048i32.to_le_bytes());
            assert_eq!(raw[8], 4078i32.to_le_bytes());
        }
    }

    fn sample(value: i32) -> Vec<Vec<u8>> {
        vec![value.to_le_bytes().to_vec(); 9]
    }

    #[test]
    fn accepts_bounded_jitter_and_preserves_the_latest_raw_ticks() {
        let latest = sample(256);
        let mut reads = [latest.clone(), sample(255), latest.clone(), sample(255)].into_iter();
        assert_eq!(stable_preload_positions(|| Ok(reads.next().unwrap())).unwrap(), latest);
    }

    #[test]
    fn can_settle_on_the_fourth_observation() {
        let mut reads = [sample(10), sample(13), sample(12), sample(13)].into_iter();
        assert_eq!(stable_preload_positions(|| Ok(reads.next().unwrap())).unwrap(), sample(13));
    }

    #[test]
    fn rejects_moving_or_incomplete_without_more_than_four_reads() {
        let mut count = 0;
        assert!(stable_preload_positions(|| {
            count += 1;
            Ok(sample(count))
        }).is_err());
        assert_eq!(count, 4);
        assert!(stable_preload_positions(|| Ok(vec![vec![0; 4]; 8])).is_err());
    }
}
