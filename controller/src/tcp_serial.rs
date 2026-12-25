use ring::hmac;
use serialport::{ClearBuffer, DataBits, FlowControl, Parity, SerialPort, StopBits};
use std::{
    io::{self, Read, Write},
    net::{Ipv4Addr, Shutdown, SocketAddr, TcpStream},
    sync::{Arc, Mutex, atomic::{AtomicBool, AtomicU8, Ordering}},
    time::{Duration, Instant},
};

const READ_SCHEME: &str = "tcp://";
const MOTION_SCHEME: &str = "sticky-motion://";
pub(crate) const APP_ENABLE: &[u8] = b"STICKY-ARM";
const MOTION_HELLO: &[u8] = b"STICKY-DXL/3\n";
const MAX_COMMAND: usize = 59; // Sync Write of all nine goal positions.
const GOAL_SKIPPED: u8 = 0x16;
const MAX_CHALLENGE_DELAY: Duration = Duration::from_millis(25);
const TORQUE_ACK_TIMEOUT: Duration = Duration::from_millis(300);

pub fn is_motion_relay(locator: &str) -> bool {
    locator.starts_with(MOTION_SCHEME)
}

pub fn is_relay(locator: &str) -> bool {
    locator.starts_with(READ_SCHEME) || is_motion_relay(locator)
}

fn motion_target_allowed(address: SocketAddr, lan_target: Option<&str>) -> bool {
    if address.ip().is_loopback()
        || address == SocketAddr::from((Ipv4Addr::new(192, 168, 4, 1), 8081))
    {
        return true;
    }
    matches!(address, SocketAddr::V4(target) if target.ip().is_private() && target.port() == 8081)
        && lan_target.and_then(|target| target.parse::<SocketAddr>().ok()) == Some(address)
}

fn packet_crc(frame: &[u8]) -> [u8; 2] {
    let mut crc = 0u16;
    for &b in &frame[..frame.len()-2] {
        crc ^= u16::from(b) << 8;
        for _ in 0..8 { crc = if crc & 0x8000 != 0 { (crc << 1) ^ 0x8005 } else { crc << 1 }; }
    }
    crc.to_le_bytes()
}

fn valid_crc(frame: &[u8]) -> bool {
    packet_crc(frame) == frame[frame.len()-2..]
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum TorqueState {
    Initial,
    Active,
    Disabled,
}

fn torque_state(frame: &[u8]) -> Option<TorqueState> {
    if frame.len() != 32 || frame[4..12] != [0xfe, 25, 0, 0x83, 64, 0, 1, 0]
        || !(0..9).all(|i| frame[12 + 2*i] == 10 + i as u8 && frame[13 + 2*i] == frame[13])
        || !valid_crc(frame)
    {
        return None;
    }
    match frame[13] {
        0 => Some(TorqueState::Disabled),
        1 => Some(TorqueState::Active),
        _ => None,
    }
}

// Match Pollen's calibrated limits in ID order.
const LIMITS: [(u16, u16); 9] = [
        (0, 4095), (1502, 2958), (1138, 2844), (1502, 2958), (1138, 2594),
        (1252, 2958), (1138, 2594), (0, 4095), (0, 4095),
];

fn valid_goal(frame: &[u8]) -> bool {
    let first = match frame.len() {
        19 | 59 => 10,
        44 => 11,
        24 => 17,
        _ => return false,
    };
    if frame[4] != 0xfe || frame[7..12] != [0x83, 116, 0, 4, 0] || !valid_crc(frame) {
        return false;
    }
    frame[12..frame.len()-2].chunks_exact(5).enumerate().all(|(i, row)| {
        let id = first + i;
        let (lo, hi) = LIMITS[id - 10];
        row[0] == id as u8 && row[3..] == [0, 0]
            && (lo..=hi).contains(&u16::from_le_bytes([row[1], row[2]]))
    })
}

// A full raw torque-off sample can describe a tucked neck. Only the Stick
// can accept it, after matching its own position and existing goal registers.
fn sleep_sample(frame: &[u8]) -> Option<[u16; 6]> {
    // Do not try to identify a pose from the host's earlier encoder read.
    // Only bound the extra travel observed at rest. The Stick checks the
    // whole pose and the stored goals against its own fresh readings.
    if frame.len()!=MAX_COMMAND || frame[..12]!=[255,255,253,0,254,52,0,131,116,0,4,0]
        || !valid_crc(frame) { return None; }
    let mut held = [0;6];
    for (i, row) in frame[12..57].chunks_exact(5).enumerate() {
        let tick = u16::from_le_bytes([row[1],row[2]]);
        if row[0]!=10+i as u8 || row[3..]!=[0,0] || tick>4095 { return None; }
        if (1..=6).contains(&i) {
            let (lo,hi) = LIMITS[i];
            if !(lo..=hi).contains(&tick) && !matches!((i, tick),
                (1, 1405..=1501) | (2, 2845..=2872) | (5, 1241..=1251) | (6, 2595..=2703))
            { return None; }
            held[i-1]=tick;
        }
    }
    Some(held)
}

// While waking, an edge value tells the Stick to keep the already matched
// goal. Only an inward, in-range target releases that joint. Never convert
// another out-of-range command or edit a malformed frame.
fn held_goal(frame: &[u8], held: &[u16;6]) -> Option<[u8; MAX_COMMAND]> {
    if *held==[0;6] || frame.len()!=MAX_COMMAND || !valid_crc(frame) { return None; }
    let mut packet: [u8; MAX_COMMAND] = frame.try_into().ok()?;
    // Pollen's radians-to-ticks conversion truncates. Keep the exact neck
    // sample while the entire neck still requests that same pose.
    let stationary = held.iter().enumerate().all(|(j,&start)| {
        let k=18+5*j;
        let tick=i32::from_le_bytes(packet[k..k+4].try_into().unwrap());
        start!=0 && (tick==i32::from(start) || tick==i32::from(start)-1)
    });
    for (j,&start) in held.iter().enumerate() {
        if start==0 { continue; }
        let k=18+5*j;
        let tick=i32::from_le_bytes(packet[k..k+4].try_into().ok()?);
        let (lo,hi)=LIMITS[j+1];
        if tick < i32::from(lo.min(start))-1 || tick > i32::from(hi.max(start))+1 { return None; }
        if stationary || (start<lo && tick<i32::from(lo)) || (start>hi && tick>i32::from(hi)) {
            packet[k..k+4].copy_from_slice(&i32::from(start.clamp(lo,hi)).to_le_bytes());
        }
    }
    let crc=packet_crc(&packet);
    packet[57..].copy_from_slice(&crc);
    valid_goal(&packet).then_some(packet)
}

fn stale_read_eligible(frame: &[u8]) -> bool {
    if frame.len() < 14 || frame.len() > 23 || frame[9] != 0 || frame[11] != 0
        || frame[10] == 0 || frame[10] > 16 || u16::from(frame[8]) + u16::from(frame[10]) > 147 {
        return false;
    }
    if !valid_crc(frame) { return false; }
    match frame[7] {
        0x02 => frame.len() == 14 && (10..=18).contains(&frame[4]),
        0x82 if frame[4] == 0xfe && frame.len() >= 15 => {
            let mut mask = 0u16;
            for &id in &frame[12..frame.len()-2] {
                if !(10..=18).contains(&id) || mask & (1 << (id-10)) != 0 { return false; }
                mask |= 1 << (id-10);
            }
            true
        }
        _ => false,
    }
}

// Local loop mode. Each acknowledged goal carries the most recent complete
// nine-motor USB sample. Bound both outstanding goals and feedback age.
const LOCAL_HELLO: &[u8] = b"STICKY-DXL/L\n";
const POSITIONS: usize = 9 * 15;
const RECEIPT: usize = 9 + POSITIONS + 32;
const MAX_PENDING: usize = 32;
const MAX_SAMPLE_MS: i32 = 125; // leave 25 ms for challenge mapping uncertainty

// One socket can carry several independently armed cycles. Publish both
// antenna flags together before preload, after the previous receipts drain.
#[derive(Clone, Default)]
pub(crate) struct PassiveSlots(Arc<AtomicU8>);

impl PassiveSlots {
    pub(crate) fn replace(&self, mask: [bool; 2]) {
        self.0.store(u8::from(mask[0]) | (u8::from(mask[1]) << 1), Ordering::Release);
    }

    fn contains(&self, i: usize) -> bool {
        (7..=8).contains(&i) && self.0.load(Ordering::Acquire) & (1 << (i - 7)) != 0
    }
}

struct LocalLoop {
    passive: PassiveSlots,
    pending: std::collections::VecDeque<u32>,
    sample: [u8; POSITIONS],
    sampled: Option<u32>,
    offset: usize,
}

impl LocalLoop {
    fn new() -> Self {
        Self { passive: Default::default(), pending: Default::default(), sample: [0; POSITIONS], sampled: None, offset: POSITIONS }
    }

    fn accept(&mut self, packet: &[u8; RECEIPT], nonce: &[u8; 16], key: &hmac::Key) -> io::Result<()> {
        let bad = || io::Error::new(io::ErrorKind::InvalidData, "invalid Stick feedback");
        let mut data = [0u8; 19 + RECEIPT - 32];
        data[..3].copy_from_slice(b"FB3");
        data[3..19].copy_from_slice(nonce);
        data[19..].copy_from_slice(&packet[..RECEIPT-32]);
        hmac::verify(key, &data, &packet[RECEIPT-32..]).map_err(|_| bad())?;
        let sequence = u32::from_le_bytes(packet[1..5].try_into().unwrap());
        let sampled = u32::from_le_bytes(packet[5..9].try_into().unwrap());
        if self.pending.front() != Some(&sequence)
            || !matches!(packet[0], 0x06 | GOAL_SKIPPED)
            || self.sampled.is_some_and(|old| sampled.wrapping_sub(old) > i32::MAX as u32)
        {
            return Err(bad());
        }
        let train = &packet[9..9+POSITIONS];
        for (i, row) in train.chunks_exact(15).enumerate() {
            // Only a locally isolated antenna can report signed seam ticks.
            // Preserve the actual bytes. Outgoing targets still use valid_goal.
            let tick = i32::from_le_bytes(row[9..13].try_into().unwrap());
            let passive = self.passive.contains(i);
            if row[..8] != [255,255,253,0,10+i as u8,8,0,85]
                || row[8] & 0x7f != 0 || !valid_crc(row)
                || !((0..=4095).contains(&tick) || (passive && matches!(tick, -1 | 4096)))
            {
                return Err(bad());
            }
        }
        self.pending.pop_front();
        self.sampled = Some(sampled);
        self.sample.copy_from_slice(train);
        Ok(())
    }

    fn drain(&mut self, stream: &mut TcpStream, nonce: &[u8; 16], key: &hmac::Key,
             wait: Option<Instant>) -> io::Result<()> {
        let mut packet = [0; RECEIPT];
        while !self.pending.is_empty() {
            if let Some(deadline) = wait {
                let remaining = deadline.saturating_duration_since(Instant::now());
                if remaining.is_zero() {
                    return Err(io::Error::new(io::ErrorKind::TimedOut, "Stick feedback deadline"));
                }
                stream.set_read_timeout(Some(remaining))?;
            } else {
                // Leave fragmented replies on the socket for the next tick.
                stream.set_nonblocking(true)?;
                let peek = stream.peek(&mut packet);
                stream.set_nonblocking(false)?;
                match peek {
                    Ok(0) => return Err(io::Error::new(io::ErrorKind::UnexpectedEof, "relay closed")),
                    Ok(RECEIPT) => (),
                    Ok(_) => break,
                    Err(e) if e.kind()==io::ErrorKind::WouldBlock => break,
                    Err(e) => return Err(e),
                }
            }
            stream.read_exact(&mut packet)?;
            self.accept(&packet, nonce, key)?;
        }
        Ok(())
    }

    fn fresh(&self, now: u32) -> io::Result<()> {
        if self.sampled.is_some_and(|t| (-25..MAX_SAMPLE_MS).contains(&(now.wrapping_sub(t) as i32))) {
            Ok(())
        } else {
            Err(io::Error::new(io::ErrorKind::TimedOut, "Stick position feedback timed out"))
        }
    }
}

const HOLD_HELLO: &[u8] = b"STICKY-DXL/4\n";
const RESUME_HELLO: &[u8] = b"STICKY-DXL/R\n";

struct MotionSession {
    tucked: [u16;6],
    owner: Option<[u8; 16]>,
    local: Option<LocalLoop>,
    key: hmac::Key,
    nonce: [u8; 16],
    challenge_tick: u32,
    challenge_received: Instant,
    sequence: u32,
    torque: TorqueState,
}

impl MotionSession {
    fn authenticate(stream: &mut TcpStream, key: hmac::Key, local: bool,
                    hold: bool, owner: Option<[u8;16]>) -> io::Result<Option<Self>> {
        let start = Instant::now();
        let hello = if owner.is_some() { RESUME_HELLO } else if hold { HOLD_HELLO }
                    else if local { LOCAL_HELLO } else { MOTION_HELLO };
        stream.write_all(hello)?;
        let mut challenge = [0u8; 20];
        stream.read_exact(&mut challenge)?;
        let received = Instant::now();
        if received.duration_since(start) > MAX_CHALLENGE_DELAY {
            return Ok(None); // No proof or command sent. A new probe is safe.
        }

        let mut authentication = hmac::Context::with_key(&key);
        authentication.update(hello);
        authentication.update(&challenge);
        if let Some(id) = owner { authentication.update(&id); }
        stream.write_all(authentication.sign().as_ref())?;
        Ok(Some(Self {
            tucked: [0;6],
            key,
            nonce: challenge[..16].try_into().unwrap(),
            owner: owner.or_else(|| hold.then(|| challenge[..16].try_into().unwrap())),
            challenge_tick: u32::from_le_bytes(challenge[16..].try_into().unwrap()),
            challenge_received: received,
            sequence: 0,
            torque: TorqueState::Initial,
            local: local.then(LocalLoop::new),
        }))
    }

    // A refresh is read-only. Even if the gap started during a write,
    // discard that target and resume with the next live controller update.
    fn refresh(&mut self, stream: &mut TcpStream, poll: bool) -> io::Result<()> {
        let mut message = [0u8; 10+23+32];
        message[0] = 23;
        message[10..31].copy_from_slice(&[255,255,253,0,254,16,0,130,132,0,4,0,
                                          10,11,12,13,14,15,16,17,18]);
        let crc = packet_crc(&message[10..33]);
        message[31..33].copy_from_slice(&crc);
        let local = self.local.as_mut().unwrap();
        let deadline = Instant::now() + Duration::from_secs(2);
        loop {
            let remaining = deadline.saturating_duration_since(Instant::now());
            if remaining.is_zero() { return Err(io::ErrorKind::TimedOut.into()); }
            self.sequence = self.sequence.checked_add(1).ok_or(io::ErrorKind::ConnectionAborted)?;
            let tick = self.challenge_tick.wrapping_add(self.challenge_received.elapsed().as_millis() as u32);
            message[2..6].copy_from_slice(&self.sequence.to_le_bytes());
            message[6..10].copy_from_slice(&tick.to_le_bytes());
            let mut tag = hmac::Context::with_key(&self.key);
            tag.update(&self.nonce);
            tag.update(&message[..33]);
            message[33..].copy_from_slice(tag.sign().as_ref());
            stream.set_write_timeout(Some(remaining))?;
            stream.write_all(&message)?;
            local.pending.push_back(self.sequence);
            local.drain(stream, &self.nonce, &self.key, Some(deadline))?;
            let now = self.challenge_tick.wrapping_add(self.challenge_received.elapsed().as_millis() as u32);
            if local.fresh(now).is_ok() {
                if poll { local.offset = 0; }
                return Ok(());
            }
        }
    }

    fn write_command(
        &mut self,
        stream: &mut TcpStream,
        frame: &[u8],
        timeout: Duration,
    ) -> io::Result<usize> {
        let sleep = if self.owner.is_some() && self.torque!=TorqueState::Active &&
            frame.len()==MAX_COMMAND && !valid_goal(frame) &&
            std::env::var("STICKS3_SLEEP_HOLD").as_deref()==Ok("1") {
            sleep_sample(frame)
        } else { None };
        // rustypot emits exactly one DYNAMIXEL packet per write_all call.
        let prepare = frame == APP_ENABLE;
        if !prepare && (!(10..=MAX_COMMAND).contains(&frame.len())
            || !frame.starts_with(&[0xff, 0xff, 0xfd, 0x00])
            || usize::from(u16::from_le_bytes([frame[5], frame[6]])) + 7 != frame.len()
            || (frame.len() > 44 && !valid_goal(frame) && sleep.is_none()))
        {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "expected one complete DYNAMIXEL command",
            ));
        }
        let retryable = stale_read_eligible(frame);
        let active = self.local.is_some() && self.torque == TorqueState::Active;
        let goal = active && valid_goal(frame);
        let enable = self.local.is_some() && torque_state(frame) == Some(TorqueState::Active);
        if active {
            let local = self.local.as_mut().unwrap();
            if local.offset != POSITIONS {
                return Err(io::Error::new(io::ErrorKind::InvalidData, "unconsumed position sample"));
            }
            let poll = retryable && frame.len()==23 && frame[7..12]==[0x82,132,0,4,0]
                && frame[12..21]==[10,11,12,13,14,15,16,17,18];
            if poll || goal {
                local.drain(stream, &self.nonce, &self.key, None)?;
                let now = self.challenge_tick.wrapping_add(self.challenge_received.elapsed().as_millis() as u32);
                if self.owner.is_some() && (local.fresh(now).is_err() || local.pending.len() >= MAX_PENDING) {
                    self.refresh(stream, poll)?;
                    stream.set_read_timeout(Some(timeout))?;
                    stream.set_write_timeout(Some(timeout))?;
                    return Ok(frame.len());
                }
                local.fresh(now)?;
                if poll {
                    local.offset = 0;
                    return Ok(frame.len());
                }
                if local.pending.len() >= MAX_PENDING {
                    return Err(io::Error::new(io::ErrorKind::TimedOut, "Stick goal window full"));
                }
            } else if torque_state(frame) != Some(TorqueState::Disabled) && !retryable {
                return Err(io::Error::new(io::ErrorKind::InvalidInput, "invalid local loop request"));
            }
        }
        let torque_change = frame.get(7..12) == Some(&[0x83, 64, 0, 1, 0]);
        // Before the first acknowledged enable, firmware cannot actuate in this
        // session. Never relax acknowledgement timing again after that boundary.
        let read_timeout = if retryable && self.torque == TorqueState::Initial {
            timeout.max(Duration::from_millis(200))
        } else { timeout };
        let budget = if retryable { read_timeout.saturating_mul(2) } else if torque_change || prepare {
            timeout.max(TORQUE_ACK_TIMEOUT)
        } else { timeout };
        let deadline = Instant::now() + budget;
        let result = (|| {
            for attempt in 0..=usize::from(retryable) {
                if attempt > 0 {
                    // A new issue timestamp must advance, even on a fast loopback NAK.
                    std::thread::sleep(Duration::from_millis(1));
                }
                let remaining = deadline.saturating_duration_since(Instant::now());
                if remaining.is_zero() {
                    return Err(io::Error::new(io::ErrorKind::TimedOut, "relay acknowledgement deadline"));
                }
                self.sequence = self.sequence.checked_add(1).ok_or_else(|| {
                    io::Error::new(io::ErrorKind::ConnectionAborted, "relay sequence exhausted")
                })?;
                let elapsed = u32::try_from(self.challenge_received.elapsed().as_millis()).map_err(|_| {
                    io::Error::new(io::ErrorKind::ConnectionAborted, "relay clock mapping expired")
                })?;
                let issued = self.challenge_tick.wrapping_add(elapsed);
                let size = 10 + frame.len();
                let mut message = [0u8; 10 + MAX_COMMAND + 32];
                message[..2].copy_from_slice(&(frame.len() as u16).to_le_bytes());
                message[2..6].copy_from_slice(&self.sequence.to_le_bytes());
                message[6..10].copy_from_slice(&issued.to_le_bytes());
                message[10..size].copy_from_slice(frame);
                let mut tag = hmac::Context::with_key(&self.key);
                tag.update(&self.nonce);
                tag.update(&message[..size]);
                message[size..size + 32].copy_from_slice(tag.sign().as_ref());
                stream.set_write_timeout(Some(remaining.min(timeout)))?;
                stream.write_all(&message[..size + 32])?;
                if let Some(local) = self.local.as_mut() {
                    if goal || enable {
                        local.pending.push_back(self.sequence);
                        // The PC queues targets. Only the Stick determines
                        // actual USB delivery, expiry and lease renewal.
                        if goal { return Ok(frame.len()); }
                    }
                    // A disable is always sent before waiting for queued data.
                    local.drain(stream, &self.nonce, &self.key, Some(deadline))?;
                    if enable {
                        self.torque = TorqueState::Active;
                        return Ok(frame.len());
                    }
                }
                let remaining = deadline.saturating_duration_since(Instant::now());
                if remaining.is_zero() {
                    return Err(io::Error::new(io::ErrorKind::TimedOut, "relay acknowledgement deadline"));
                }
                let per_read = if torque_change || prepare { budget } else { read_timeout };
                stream.set_read_timeout(Some(remaining.min(per_read)))?;
                let mut acknowledgement = [0u8];
                stream.read_exact(&mut acknowledgement)?;
                match acknowledgement[0] {
                    0x06 => {
                        if let Some(held) = sleep { self.tucked = held; }
                        if torque_change {
                            self.torque = torque_state(frame).ok_or_else(|| {
                                io::Error::new(io::ErrorKind::InvalidData, "invalid torque acknowledgement")
                            })?;
                            if self.torque == TorqueState::Disabled {
                                self.tucked = [0; 6];
                                if let Some(local) = &mut self.local {
                                    local.passive.replace([false; 2]);
                                    local.sampled = None;
                                    local.offset = POSITIONS;
                                }
                            }
                        }
                        return Ok(frame.len());
                    },
                    // The Stick consumed this sequence without driving the motors.
                    // Complete the serial write once so the next target can replace it.
                    GOAL_SKIPPED if self.torque == TorqueState::Active && valid_goal(frame) => {
                        return Ok(frame.len());
                    }
                    0x15 if retryable && attempt == 0 => continue,
                    _ => return Err(io::Error::new(io::ErrorKind::PermissionDenied, "motion relay rejected command")),
                }
            }
            Err(io::Error::new(io::ErrorKind::PermissionDenied, "motion relay rejected command"))
        })();
        stream.set_read_timeout(Some(timeout))?;
        stream.set_write_timeout(Some(timeout))?;
        return result;
    }
}

pub struct TcpSerial {
    stream: TcpStream,
    timeout: Duration,
    name: String,
    motion: Option<MotionSession>,
    reported_failure: AtomicBool,
    pub(crate) stop_signal: Option<Arc<Mutex<bool>>>,
}
impl TcpSerial {
    pub(crate) fn holds_on_gap(&self) -> bool {
        self.motion.as_ref().is_some_and(|m| m.owner.is_some())
    }

    pub(crate) fn passive_slots(&self) -> Option<PassiveSlots> {
        self.motion.as_ref()?.local.as_ref().map(|local| local.passive.clone())
    }

    pub fn connect(locator: &str, token: &str) -> io::Result<Self> {
        let local = std::env::var("STICKS3_LOCAL_LOOP").as_deref() == Ok("3");
        Self::dial_mode(locator, token, local, local && std::env::var("STICKS3_HOLD").as_deref()==Ok("1"))
    }

    #[cfg(test)]
    fn connect_mode(locator: &str, token: &str, local: bool) -> io::Result<Self> {
        Self::dial_mode(locator,token,local,false)
    }

    fn dial_mode(locator: &str, token: &str, local: bool, hold: bool) -> io::Result<Self> {
        let motion_mode = is_motion_relay(locator);
        let minimum_token = if motion_mode { 32 } else { 1 };
        if !(minimum_token..=128).contains(&token.len())
            || token.bytes().any(|b| b <= 32 || b >= 127)
        {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "invalid relay token",
            ));
        }
        let addr: SocketAddr = locator
            .strip_prefix(if motion_mode {
                MOTION_SCHEME
            } else {
                READ_SCHEME
            })
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "invalid relay locator"))?
            .parse()
            .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "invalid relay address"))?;
        if motion_mode
            && !motion_target_allowed(addr, std::env::var("STICKS3_MOTION_TARGET").ok().as_deref())
        {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "motion relay requires the Stick AP, loopback, or an exact private LAN target on port 8081",
            ));
        }
        let dial = || -> io::Result<TcpStream> {
            let stream = TcpStream::connect_timeout(&addr, Duration::from_secs(3))?;
            stream.set_read_timeout(Some(Duration::from_secs(3)))?;
            stream.set_write_timeout(Some(Duration::from_secs(3)))?;
            stream.set_nodelay(true)?;
            Ok(stream)
        };
        let mut stream = dial()?;
        let motion = if motion_mode {
            if let Some(session) = MotionSession::authenticate(&mut stream, hmac::Key::new(hmac::HMAC_SHA256, token.as_bytes()), local, hold, None)? {
                Some(session)
            } else {
                drop(stream);
                stream = dial()?;
                Some(MotionSession::authenticate(&mut stream, hmac::Key::new(hmac::HMAC_SHA256, token.as_bytes()), local, hold, None)?.ok_or_else(|| {
                    io::Error::new(io::ErrorKind::TimedOut, "relay clock probe was too slow")
                })?)
            }
        } else {
            stream.write_all(format!("STICKY-DXL/1 {token}\n").as_bytes())?;
            None
        };
        let mut reply = [0u8; 3];
        stream.read_exact(&mut reply)?;
        if &reply != b"OK\n" {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                "relay authentication failed",
            ));
        }
        let timeout = Duration::from_millis(100);
        stream.set_read_timeout(Some(timeout))?;
        stream.set_write_timeout(Some(timeout))?;
        Ok(Self {
            stream,
            timeout,
            name: locator.to_string(),
            motion,
            reported_failure: AtomicBool::new(false),
            stop_signal: None,
        })
    }

    fn resume(&mut self, poll: bool) -> io::Result<()> {
        let prior = self.motion.as_ref().unwrap();
        let addr: SocketAddr = self.name.strip_prefix(MOTION_SCHEME).unwrap().parse().unwrap();
        let _ = self.stream.shutdown(Shutdown::Both);
        // Never replay an enable or a target. Only the old, still powered
        // USB session can accept RESUME. A new boot or a stop denies it.
        let mut stream = TcpStream::connect_timeout(&addr, Duration::from_secs(3))?;
        stream.set_nodelay(true)?;
        stream.set_read_timeout(Some(Duration::from_secs(3)))?;
        stream.set_write_timeout(Some(Duration::from_secs(3)))?;
        let mut session = MotionSession::authenticate(&mut stream, prior.key.clone(), true, true, prior.owner)?
            .ok_or(io::ErrorKind::TimedOut)?;
        let mut ack = [0;3];
        stream.read_exact(&mut ack)?;
        if &ack != b"OK\n" { return Err(io::ErrorKind::PermissionDenied.into()); }
        session.local.as_mut().unwrap().passive = prior.local.as_ref().unwrap().passive.clone();
        session.tucked = prior.tucked;
        session.torque = TorqueState::Active;
        session.refresh(&mut stream, poll)?;
        stream.set_read_timeout(Some(self.timeout))?;
        stream.set_write_timeout(Some(self.timeout))?;
        self.stream = stream;
        self.motion = Some(session);
        Ok(())
    }

    fn close_on_error<T>(&self, operation: &str, result: io::Result<T>) -> io::Result<T> {
        if let Err(error) = &result {
            if self.motion.is_some() && !self.reported_failure.swap(true, Ordering::Relaxed) {
                eprintln!("Sticky motor transport failed during {operation}: {error}");
            }
            let _ = self.stream.shutdown(Shutdown::Both);
        }
        result
    }
}
impl Read for TcpSerial {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        if let Some(local) = self.motion.as_mut().and_then(|m| m.local.as_mut()) {
            if local.offset < POSITIONS {
                let n = buf.len().min(POSITIONS-local.offset);
                buf[..n].copy_from_slice(&local.sample[local.offset..local.offset+n]);
                local.offset += n;
                return Ok(n);
            }
        }
        let result = self.stream.read(buf).and_then(|n| {
            if n == 0 && !buf.is_empty() {
                Err(io::Error::new(io::ErrorKind::UnexpectedEof, "relay closed"))
            } else {
                Ok(n)
            }
        });
        self.close_on_error("readback", result)
    }
}
impl Write for TcpSerial {
    fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
        if buf.is_empty() {
            return Ok(0);
        }
        if let Some(motion) = &mut self.motion {
            let adjusted = if motion.torque==TorqueState::Active && motion.tucked!=[0;6] {
                // Retire each exception on authenticated in-range feedback.
                if let Some(local)=motion.local.as_ref().filter(|q| q.sampled.is_some()) {
                    for (j,start) in motion.tucked.iter_mut().enumerate() {
                        let (lo,hi)=LIMITS[j+1];
                        let k=15*(j+1)+9;
                        let tick=i32::from_le_bytes(local.sample[k..k+4].try_into().unwrap());
                        // The edge alone can be a single encoder tick of noise.
                        let inside = if *start < lo { tick > i32::from(lo) } else { tick < i32::from(hi) };
                        if !(lo..=hi).contains(start) && inside && (i32::from(lo)..=i32::from(hi)).contains(&tick) {
                            *start=0;
                        }
                    }
                    if motion.tucked.iter().enumerate().all(|(j,&v)|
                        v==0 || (LIMITS[j+1].0..=LIMITS[j+1].1).contains(&v)) {
                        motion.tucked=[0;6];
                    }
                }
                held_goal(buf,&motion.tucked)
            } else { None };
            let buf = adjusted.as_ref().map_or(buf, |packet| packet.as_slice());
            let mut result = motion.write_command(&mut self.stream, buf, self.timeout);
            let poll = buf.len()==23 && buf[7..12]==[0x82,132,0,4,0] &&
                buf[12..21]==[10,11,12,13,14,15,16,17,18] && valid_crc(buf);
            if motion.owner.is_some() && motion.torque==TorqueState::Active && (poll || valid_goal(buf))
                && result.as_ref().is_err_and(|e| matches!(e.kind(),
                    io::ErrorKind::UnexpectedEof | io::ErrorKind::ConnectionAborted |
                    io::ErrorKind::TimedOut | io::ErrorKind::WouldBlock |
                    io::ErrorKind::ConnectionReset | io::ErrorKind::BrokenPipe)) {
                loop {
                    // Closing the controller must also end a reconnect loop.
                    // The caller cannot join this thread while the LAN is down.
                    if self.stop_signal.as_ref().is_some_and(|stop| *stop.lock().unwrap()) {
                        break;
                    }
                    result = self.resume(poll).map(|_| buf.len());
                    match &result {
                        Err(err) if matches!(err.kind(), io::ErrorKind::TimedOut |
                            io::ErrorKind::WouldBlock | io::ErrorKind::ConnectionRefused |
                            io::ErrorKind::NetworkUnreachable | io::ErrorKind::HostUnreachable |
                            io::ErrorKind::ConnectionReset | io::ErrorKind::ConnectionAborted |
                            io::ErrorKind::BrokenPipe) => std::thread::sleep(Duration::from_millis(250)),
                        _ => break,
                    }
                }
            }
            if result.is_err() {
                let operation = format!(
                    "command (instruction {:#04x}, address {})",
                    buf.get(7).copied().unwrap_or_default(),
                    buf.get(8).copied().unwrap_or_default(),
                );
                return self.close_on_error(&operation, result);
            }
            return result;
        }
        let result = self.stream.write(buf).and_then(|n| {
            if n == 0 && !buf.is_empty() {
                Err(io::Error::new(
                    io::ErrorKind::WriteZero,
                    "relay accepted no data",
                ))
            } else {
                Ok(n)
            }
        });
        self.close_on_error("write", result)
    }
    fn flush(&mut self) -> io::Result<()> {
        let result = self.stream.flush();
        self.close_on_error("flush", result)
    }
}
fn unsupported<T>() -> serialport::Result<T> {
    Err(serialport::Error::new(
        serialport::ErrorKind::Unknown,
        "unsupported on TCP relay",
    ))
}
impl SerialPort for TcpSerial {
    fn name(&self) -> Option<String> {
        Some(self.name.clone())
    }
    fn baud_rate(&self) -> serialport::Result<u32> {
        Ok(1_000_000)
    }
    fn data_bits(&self) -> serialport::Result<DataBits> {
        Ok(DataBits::Eight)
    }
    fn flow_control(&self) -> serialport::Result<FlowControl> {
        Ok(FlowControl::None)
    }
    fn parity(&self) -> serialport::Result<Parity> {
        Ok(Parity::None)
    }
    fn stop_bits(&self) -> serialport::Result<StopBits> {
        Ok(StopBits::One)
    }
    fn timeout(&self) -> Duration {
        self.timeout
    }
    fn set_baud_rate(&mut self, n: u32) -> serialport::Result<()> {
        if n == 1_000_000 {
            Ok(())
        } else {
            unsupported()
        }
    }
    fn set_data_bits(&mut self, n: DataBits) -> serialport::Result<()> {
        if n == DataBits::Eight {
            Ok(())
        } else {
            unsupported()
        }
    }
    fn set_flow_control(&mut self, n: FlowControl) -> serialport::Result<()> {
        if n == FlowControl::None {
            Ok(())
        } else {
            unsupported()
        }
    }
    fn set_parity(&mut self, n: Parity) -> serialport::Result<()> {
        if n == Parity::None {
            Ok(())
        } else {
            unsupported()
        }
    }
    fn set_stop_bits(&mut self, n: StopBits) -> serialport::Result<()> {
        if n == StopBits::One {
            Ok(())
        } else {
            unsupported()
        }
    }
    fn set_timeout(&mut self, n: Duration) -> serialport::Result<()> {
        if n.is_zero() || n > Duration::from_secs(3) {
            return unsupported();
        }
        self.stream.set_read_timeout(Some(n))?;
        self.stream.set_write_timeout(Some(n))?;
        self.timeout = n;
        Ok(())
    }
    fn write_request_to_send(&mut self, _: bool) -> serialport::Result<()> {
        unsupported()
    }
    fn write_data_terminal_ready(&mut self, _: bool) -> serialport::Result<()> {
        unsupported()
    }
    fn read_clear_to_send(&mut self) -> serialport::Result<bool> {
        unsupported()
    }
    fn read_data_set_ready(&mut self) -> serialport::Result<bool> {
        unsupported()
    }
    fn read_ring_indicator(&mut self) -> serialport::Result<bool> {
        unsupported()
    }
    fn read_carrier_detect(&mut self) -> serialport::Result<bool> {
        unsupported()
    }
    fn bytes_to_read(&self) -> serialport::Result<u32> {
        if let Some(local) = self.motion.as_ref().and_then(|m| m.local.as_ref()) {
            if local.offset < POSITIONS || !local.pending.is_empty() {
                return Ok((POSITIONS-local.offset) as u32);
            }
        }
        self.stream.set_nonblocking(true)?;
        let mut b = [0u8; 4096];
        let result = match self.stream.peek(&mut b) {
            Ok(0) => Err(io::Error::new(io::ErrorKind::UnexpectedEof, "relay closed")),
            Ok(n) => Ok(n as u32),
            Err(e) if e.kind() == io::ErrorKind::WouldBlock => Ok(0),
            Err(e) => Err(e),
        };
        self.stream.set_nonblocking(false)?;
        if self.motion.is_some() {
            return Ok(self.close_on_error("buffer inspection", result)?);
        }
        Ok(result?)
    }
    fn bytes_to_write(&self) -> serialport::Result<u32> {
        Ok(0)
    }
    fn clear(&self, _: ClearBuffer) -> serialport::Result<()> {
        unsupported()
    }
    fn try_clone(&self) -> serialport::Result<Box<dyn SerialPort>> {
        unsupported()
    }
    fn set_break(&self) -> serialport::Result<()> {
        unsupported()
    }
    fn clear_break(&self) -> serialport::Result<()> {
        unsupported()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::{net::TcpListener, thread};

    #[test]
    fn lan_motion_target_requires_a_private_endpoint_and_an_exact_pin() {
        let address = |value: &str| value.parse().unwrap();
        assert!(motion_target_allowed(
            address("10.0.4.22:8081"),
            Some("10.0.4.22:8081")
        ));
        assert!(!motion_target_allowed(address("10.0.4.22:8081"), None));
        assert!(!motion_target_allowed(
            address("10.0.4.22:8081"),
            Some("10.0.4.23:8081")
        ));
        assert!(!motion_target_allowed(
            address("10.0.4.22:8000"),
            Some("10.0.4.22:8000")
        ));
        assert!(!motion_target_allowed(
            address("198.51.100.1:8081"),
            Some("198.51.100.1:8081")
        ));
        assert!(motion_target_allowed(address("192.168.4.1:8081"), None));
        assert!(motion_target_allowed(address("127.0.0.1:50001"), None));
    }
    fn crc(data: &[u8]) -> u16 {
        let mut c = 0u16;
        for &b in data {
            c ^= (b as u16) << 8;
            for _ in 0..8 {
                c = if c & 0x8000 != 0 {
                    (c << 1) ^ 0x8005
                } else {
                    c << 1
                };
            }
        }
        c
    }
    fn reply(id: u8, data: &[u8]) -> Vec<u8> {
        let mut r = vec![255, 255, 253, 0, id, (4 + data.len()) as u8, 0, 0x55, 0];
        r.extend(data);
        let c = crc(&r);
        r.extend(c.to_le_bytes());
        r
    }
    #[test]
    fn authenticated_ping_and_read_keep_dxl_bytes() {
        let l = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = l.local_addr().unwrap();
        let h = thread::spawn(move || {
            let (mut s, _) = l.accept().unwrap();
            let mut line = Vec::new();
            loop {
                let mut b = [0];
                s.read_exact(&mut b).unwrap();
                if b[0] == b'\n' {
                    break;
                }
                line.push(b[0]);
            }
            assert_eq!(line, b"STICKY-DXL/1 toy");
            s.write_all(b"OK\n").unwrap();
            let mut ping = [0; 10];
            s.read_exact(&mut ping).unwrap();
            assert_eq!(&ping, &[255, 255, 253, 0, 17, 3, 0, 1, 31, 14]);
            s.write_all(&reply(17, &[0xa6, 0x04, 0x35])).unwrap();
            let mut req = [0; 14];
            s.read_exact(&mut req).unwrap();
            assert_eq!(req[7], 2);
            assert_eq!(req[8], 132);
            s.write_all(&reply(17, &3913i32.to_le_bytes())).unwrap();
        });
        let mut port = TcpSerial::connect(&format!("tcp://{addr}"), "toy").unwrap();
        assert_eq!(port.baud_rate().unwrap(), 1_000_000);
        let d = rustypot::DynamixelProtocolHandler::v2();
        assert!(d.ping(&mut port, 17).unwrap());
        let result =
            rustypot::servo::dynamixel::xl330::read_present_position(&d, &mut port, 17).unwrap();
        assert!(result.is_finite());
        h.join().unwrap();
    }
    #[test]
    fn rejects_bad_handshake_and_eof() {
        for response in [b"NO\n".as_slice(), b"".as_slice()] {
            let l = TcpListener::bind("127.0.0.1:0").unwrap();
            let a = l.local_addr().unwrap();
            let r = response.to_vec();
            let h = thread::spawn(move || {
                let (mut s, _) = l.accept().unwrap();
                let mut b = [0u8; 128];
                let _ = s.read(&mut b);
                s.write_all(&r).unwrap();
            });
            assert!(TcpSerial::connect(&format!("tcp://{a}"), "toy").is_err());
            h.join().unwrap();
        }
        assert!(TcpSerial::connect("tcp://127.0.0.1:1", "").is_err());
    }
    #[test]
    fn io_timeout_closes_session_instead_of_accepting_late_replies() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        let peer = thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            stream
                .set_read_timeout(Some(Duration::from_secs(2)))
                .unwrap();
            let mut hello = [0; b"STICKY-DXL/1 toy\n".len()];
            stream.read_exact(&mut hello).unwrap();
            assert_eq!(&hello, b"STICKY-DXL/1 toy\n");
            stream.write_all(b"OK\n").unwrap();
            assert_eq!(stream.read(&mut [0]).unwrap(), 0);
        });
        let mut port = TcpSerial::connect(&format!("tcp://{addr}"), "toy").unwrap();
        port.set_timeout(Duration::from_millis(35)).unwrap();
        assert!(port.read_exact(&mut [0]).is_err());
        assert!(port.write_all(b"late command").is_err());
        peer.join().unwrap();
    }

    #[test]
    fn motion_frames_bind_clock_sequence_and_payload_and_stop_on_rejection() {
        const TOKEN: &str = "fixture-motion-token-at-least-32-chars";
        const PING: [u8; 10] = [255, 255, 253, 0, 17, 3, 0, 1, 31, 14];
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        let peer = thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            stream
                .set_read_timeout(Some(Duration::from_secs(2)))
                .unwrap();
            let mut hello = [0u8; MOTION_HELLO.len()];
            stream.read_exact(&mut hello).unwrap();
            assert_eq!(&hello, MOTION_HELLO);
            let mut challenge = [0xa3; 20];
            challenge[16..].copy_from_slice(&1234u32.to_le_bytes());
            stream.write_all(&challenge).unwrap();
            let key = hmac::Key::new(hmac::HMAC_SHA256, TOKEN.as_bytes());
            let mut proof = [0u8; 32];
            stream.read_exact(&mut proof).unwrap();
            hmac::verify(&key, &[hello.as_slice(), &challenge].concat(), &proof).unwrap();
            stream.write_all(b"OK\n").unwrap();

            for sequence in [1u32, 2] {
                let mut packet = [0u8; 10 + PING.len() + 32];
                stream.read_exact(&mut packet).unwrap();
                assert_eq!(&packet[..2], &10u16.to_le_bytes());
                assert_eq!(&packet[2..6], &sequence.to_le_bytes());
                assert!(u32::from_le_bytes(packet[6..10].try_into().unwrap()) >= 1234);
                assert_eq!(&packet[10..20], &PING);
                hmac::verify(
                    &key,
                    &[&challenge[..16], &packet[..20]].concat(),
                    &packet[20..],
                )
                .unwrap();
                if sequence == 1 {
                    stream.write_all(&[0x06]).unwrap();
                    stream.write_all(&reply(17, &[0xa6, 0x04, 0x35])).unwrap();
                } else {
                    stream.write_all(&[0x15]).unwrap();
                }
            }
            assert_eq!(stream.read(&mut [0u8]).unwrap(), 0);
        });
        let mut port = TcpSerial::connect(&format!("sticky-motion://{addr}"), TOKEN).unwrap();
        let d = rustypot::DynamixelProtocolHandler::v2();
        assert!(d.ping(&mut port, 17).unwrap());
        assert!(port.write_all(&PING).is_err());
        assert!(port.write_all(&PING).is_err());
        peer.join().unwrap();
    }
    fn motion_fixture_server(stream: &mut TcpStream, token: &str) -> [u8;20] {
        let mut hello = [0u8; MOTION_HELLO.len()];
        stream.read_exact(&mut hello).unwrap();
        assert_eq!(&hello, MOTION_HELLO);
        let mut challenge = [0xa3; 20];
        challenge[16..].copy_from_slice(&1234u32.to_le_bytes());
        stream.write_all(&challenge).unwrap();
        let mut proof = [0u8; 32]; stream.read_exact(&mut proof).unwrap();
        hmac::verify(&hmac::Key::new(hmac::HMAC_SHA256, token.as_bytes()),
                     &[hello.as_slice(), &challenge].concat(), &proof).unwrap();
        stream.write_all(b"OK\n").unwrap(); challenge
    }
    #[test]
    fn slow_initial_challenge_is_reprobed_before_any_proof_or_command() {
        const TOKEN: &str = "fixture-motion-token-at-least-32-chars";
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        let peer = thread::spawn(move || {
            let (mut first, _) = listener.accept().unwrap();
            let mut hello = [0; MOTION_HELLO.len()];
            first.read_exact(&mut hello).unwrap();
            assert_eq!(&hello, MOTION_HELLO);
            thread::sleep(Duration::from_millis(40));
            first.write_all(&[1; 20]).unwrap();
            assert_eq!(first.read(&mut [0]).unwrap(), 0);
            let (mut next, _) = listener.accept().unwrap();
            motion_fixture_server(&mut next, TOKEN);
        });
        let port = TcpSerial::connect(&format!("sticky-motion://{addr}"), TOKEN).unwrap();
        assert_eq!(port.motion.unwrap().sequence, 0);
        peer.join().unwrap();
    }

    #[test]
    fn stale_read_reissues_once_with_fresh_sequence_and_mac() {
        const TOKEN: &str = "fixture-motion-token-at-least-32-chars";
        let listener=TcpListener::bind("127.0.0.1:0").unwrap(); let addr=listener.local_addr().unwrap();
        let peer=thread::spawn(move || {
            let (mut stream,_)=listener.accept().unwrap();
            stream.set_read_timeout(Some(Duration::from_secs(2))).unwrap();
            let challenge=motion_fixture_server(&mut stream,TOKEN);
            let mut first=[0u8;56]; let mut second=[0u8;56];
            stream.read_exact(&mut first).unwrap(); stream.write_all(&[0x15]).unwrap();
            stream.read_exact(&mut second).unwrap();
            assert_eq!(&first[10..24],&second[10..24]);
            assert_eq!(u32::from_le_bytes(first[2..6].try_into().unwrap()),1);
            assert_eq!(u32::from_le_bytes(second[2..6].try_into().unwrap()),2);
            assert!(u32::from_le_bytes(second[6..10].try_into().unwrap()) > u32::from_le_bytes(first[6..10].try_into().unwrap()));
            let key=hmac::Key::new(hmac::HMAC_SHA256,TOKEN.as_bytes());
            for frame in [&first,&second] { hmac::verify(&key,&[&challenge[..16],&frame[..24]].concat(),&frame[24..]).unwrap(); }
            stream.write_all(&[0x06]).unwrap();
        });
        let mut port=TcpSerial::connect(&format!("sticky-motion://{addr}"),TOKEN).unwrap();
        let read=[255,255,253,0,17,7,0,2,132,0,4,0,120,149];
        assert!(port.write_all(&read).is_ok()); peer.join().unwrap();
    }
    #[test]
    fn stale_write_and_second_stale_read_close_without_replay() {
        const TOKEN: &str = "fixture-motion-token-at-least-32-chars";
        for read_mode in [false,true] {
            let listener=TcpListener::bind("127.0.0.1:0").unwrap(); let addr=listener.local_addr().unwrap();
            let peer=thread::spawn(move || {
                let (mut stream,_)=listener.accept().unwrap();
                stream.set_read_timeout(Some(Duration::from_secs(2))).unwrap();
                motion_fixture_server(&mut stream,TOKEN);
                for _ in 0..if read_mode {2} else {1} {
                    let mut packet=[0u8;56]; stream.read_exact(&mut packet).unwrap();
                    stream.write_all(&[0x15]).unwrap();
                }
                assert_eq!(stream.read(&mut [0u8]).unwrap(),0);
            });
            let mut port=TcpSerial::connect(&format!("sticky-motion://{addr}"),TOKEN).unwrap();
            let frame=if read_mode {[255,255,253,0,17,7,0,2,132,0,4,0,120,149]}
                      else {[255,255,253,0,17,7,0,3,64,0,1,0,0,0]};
            assert!(port.write_all(&frame).is_err()); peer.join().unwrap();
        }
    }

    fn torque(on: bool) -> Vec<u8> {
        let mut frame = vec![255, 255, 253, 0, 254, 25, 0, 0x83, 64, 0, 1, 0];
        for id in 10..=18 {
            frame.extend([id, u8::from(on)]);
        }
        frame.extend(crc(&frame).to_le_bytes());
        frame
    }

    fn goal(ids: &[u8], ticks: i32) -> Vec<u8> {
        let len = 7 + ids.len() as u8 * 5;
        let mut frame = vec![255, 255, 253, 0, 254, len, 0, 0x83, 116, 0, 4, 0];
        for id in ids {
            frame.push(*id);
            frame.extend(ticks.to_le_bytes());
        }
        frame.extend(crc(&frame).to_le_bytes());
        frame
    }

    #[test]
    fn sleep_sample_is_not_an_active_goal() {
        let mut frame=goal(&[10,11,12,13,14,15,16,17,18],2048);
        for (j,raw) in [1499i32,2794,1776,2339,1247,2702].iter().enumerate() {
            frame[18+j*5..22+j*5].copy_from_slice(&raw.to_le_bytes());
        }
        let sum=packet_crc(&frame);
        frame[57..].copy_from_slice(&sum);
        assert!(!valid_goal(&frame));
        let held=sleep_sample(&frame).unwrap();
        assert_eq!(held,[1499,2794,1776,2339,1247,2702]);
        let hold=held_goal(&frame,&held).unwrap();
        assert!(valid_goal(&hold));
        assert_eq!(&hold[43..47],&2594i32.to_le_bytes());
        assert!(held_goal(&frame,&[0;6]).is_none());
        // A neck joint already back inside its calibrated range need not
        // match the original tucked sample while another is still outside.
        frame[18..22].copy_from_slice(&1512i32.to_le_bytes());
        frame[23..27].copy_from_slice(&2780i32.to_le_bytes());
        let sum=packet_crc(&frame);
        frame[57..].copy_from_slice(&sum);
        let settling = sleep_sample(&frame).unwrap();
        assert!(valid_goal(&held_goal(&frame,&settling).unwrap()));
        frame[43..47].copy_from_slice(&2800i32.to_le_bytes());
        assert!(sleep_sample(&frame).is_none());
        let sum=packet_crc(&frame);
        frame[57..].copy_from_slice(&sum);
        assert!(sleep_sample(&frame).is_none());
        assert!(held_goal(&frame,&held).is_none());
    }

    fn snapshot(seq: u32, tick: u32, token: &str) -> [u8; RECEIPT] {
        let mut packet = [0; RECEIPT];
        packet[0] = 6;
        packet[1..5].copy_from_slice(&seq.to_le_bytes());
        packet[5..9].copy_from_slice(&tick.to_le_bytes());
        for (i, row) in packet[9..9+POSITIONS].chunks_exact_mut(15).enumerate() {
            row[..13].copy_from_slice(&[255,255,253,0,10+i as u8,8,0,85,0,i as u8,8,0,0]);
            let sum = crc(&row[..13]);
            row[13..].copy_from_slice(&sum.to_le_bytes());
        }
        let key = hmac::Key::new(hmac::HMAC_SHA256, token.as_bytes());
        let mut tag = hmac::Context::with_key(&key);
        tag.update(b"FB3");
        tag.update(&[0xa3;16]);
        tag.update(&packet[..RECEIPT-32]);
        packet[RECEIPT-32..].copy_from_slice(tag.sign().as_ref());
        packet
    }

    #[test]
    fn signed_feedback_requires_matching_passive_antenna() {
        let key = hmac::Key::new(hmac::HMAC_SHA256, b"test");
        for (i, raw, ok) in [(7,4096i32,true),(7,-1,true),(7,4097,false),(7,-2,false),
                             (8,4096,false),(0,-1,false),(6,4096,false)] {
            let mut local = LocalLoop::new();
            local.pending.push_back(8);
            let mut packet = snapshot(8, 42, "test");
            let row = &mut packet[9+15*i..24+15*i];
            row[9..13].copy_from_slice(&raw.to_le_bytes());
            let sum = crc(&row[..13]);
            row[13..].copy_from_slice(&sum.to_le_bytes());
            let mut tag = hmac::Context::with_key(&key);
            tag.update(b"FB3");
            tag.update(&[0xa3;16]);
            tag.update(&packet[..RECEIPT-32]);
            packet[RECEIPT-32..].copy_from_slice(tag.sign().as_ref());
            assert!(local.accept(&packet, &[0xa3;16], &key).is_err());
            local.passive.replace([false,true]);
            local.passive.replace([true,false]);
            assert!(!local.passive.contains(8));
            assert_eq!(local.accept(&packet, &[0xa3;16], &key).is_ok(), ok);
            if ok { assert_eq!(local.sample[..], packet[9..9+POSITIONS]); }
        }
    }

    #[test]
    fn local_feedback_is_session_bound_ordered_and_expires() {
        let key = hmac::Key::new(hmac::HMAC_SHA256, b"test");
        let mut local = LocalLoop::new();
        local.pending.push_back(8);
        let good = snapshot(8, u32::MAX-20, "test");
        let nonce = [0xa3;16];
        assert!(local.accept(&good, &[42;16], &key).is_err());
        assert!(local.accept(&snapshot(9, 42, "test"), &nonce, &key).is_err());
        assert!(local.fresh(0).is_err());
        local.accept(&good, &nonce, &key).unwrap();
        assert!(local.fresh(80).is_ok());
        assert!(local.fresh(104).is_err());
        assert!(local.accept(&good, &nonce, &key).is_err());
    }

    #[test]
    fn holds_on_stale_feedback_then_rejoins_without_replaying_goals() {
        const TOKEN: &str = "fixture-motion-token-at-least-32-chars";
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        let ids = [10,11,12,13,14,15,16,17,18];
        let peer = thread::spawn(move || {
            for resume in [false,true] {
                let (mut s, _) = listener.accept().unwrap();
                s.set_read_timeout(Some(Duration::from_secs(3))).unwrap();
                let mut hello = [0; LOCAL_HELLO.len()];
                s.read_exact(&mut hello).unwrap();
                assert_eq!(&hello, if resume { RESUME_HELLO } else { HOLD_HELLO });
                let mut challenge = [0xa3;20];
                challenge[16..].copy_from_slice(&1234u32.to_le_bytes());
                s.write_all(&challenge).unwrap();
                let mut proof = [0;32];
                s.read_exact(&mut proof).unwrap();
                let mut data = [hello.as_slice(), &challenge].concat();
                if resume { data.extend([0xa3;16]); }
                let key = hmac::Key::new(hmac::HMAC_SHA256, TOKEN.as_bytes());
                hmac::verify(&key,&data,&proof).unwrap();
                s.write_all(b"OK\n").unwrap();
                if !resume {
                    let mut prepare = [0;52];
                    s.read_exact(&mut prepare).unwrap();
                    assert_eq!(&prepare[10..20], APP_ENABLE);
                    s.write_all(&[6]).unwrap();
                    let mut enable = [0;74];
                    s.read_exact(&mut enable).unwrap();
                    assert_eq!(enable[10..42],torque(true));
                    s.write_all(&snapshot(2,1234,TOKEN)).unwrap();
                }
                let mut query = [0;65];
                s.read_exact(&mut query).unwrap();
                assert_eq!(query[10+7],0x82);
                assert!(valid_crc(&query[10..33]));
                let seq = if resume {1} else {3};
                let tick = u32::from_le_bytes(query[6..10].try_into().unwrap());
                s.write_all(&snapshot(seq,tick,TOKEN)).unwrap();
                if resume {
                    let mut next = [0;101];
                    s.read_exact(&mut next).unwrap();
                    assert_eq!(next[10..69],goal(&ids,2050));
                }
            }
        });
        let mut port = TcpSerial::dial_mode(&format!("sticky-motion://{addr}"), TOKEN, true,true).unwrap();
        port.write_all(APP_ENABLE).unwrap();
        port.write_all(&torque(true)).unwrap();
        thread::sleep(Duration::from_millis(180));
        port.write_all(&goal(&ids,2048)).unwrap();
        thread::sleep(Duration::from_millis(40));
        // The peer has closed its half. No local shutdown or explicit reconnect.
        thread::sleep(Duration::from_millis(135));
        port.write_all(&goal(&ids,2049)).unwrap();
        port.write_all(&goal(&ids,2050)).unwrap();
        peer.join().unwrap();
        // After deliberate close, an unreachable peer must not cause another resume.
        port.stop_signal = Some(Arc::new(Mutex::new(true)));
        port.stream.shutdown(Shutdown::Both).ok();
        assert!(port.write_all(&goal(&ids,2051)).is_err());
    }

    #[test]
    fn local_positions_use_real_packets_while_goal_replies_are_delayed() {
        const TOKEN: &str = "fixture-motion-token-at-least-32-chars";
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        let ids = [10,11,12,13,14,15,16,17,18];
        let peer = thread::spawn(move || {
            let (mut s, _) = listener.accept().unwrap();
            s.set_nodelay(true).unwrap();
            s.set_read_timeout(Some(Duration::from_secs(2))).unwrap();
            let mut hello = [0; LOCAL_HELLO.len()];
            s.read_exact(&mut hello).unwrap();
            assert_eq!(&hello, LOCAL_HELLO);
            let mut challenge = [0xa3;20];
            challenge[16..].copy_from_slice(&1234u32.to_le_bytes());
            s.write_all(&challenge).unwrap();
            let mut proof = [0;32];
            s.read_exact(&mut proof).unwrap();
            hmac::verify(&hmac::Key::new(hmac::HMAC_SHA256, TOKEN.as_bytes()),
                         &[hello.as_slice(), &challenge].concat(), &proof).unwrap();
            s.write_all(b"OK\n").unwrap();
            let mut replies = Vec::new();
            // Withhold every active ACK until disable has arrived. No poll
            // may go onto the network or wait behind these replies.
            for seq in 1..=6u32 {
                let command = match seq {
                    1 => torque(true),
                    6 => torque(false),
                    _ => goal(&ids,2048),
                };
                let mut packet = vec![0;command.len()+42];
                s.read_exact(&mut packet).unwrap();
                assert_eq!(&packet[10..10+command.len()], command);
                assert_eq!(&packet[2..6], &seq.to_le_bytes());
                let response = snapshot(seq,1234,TOKEN);
                match seq {
                    1 => s.write_all(&response).unwrap(),
                    6 => { replies.push(6); s.write_all(&replies).unwrap(); }
                    _ => replies.extend(response),
                }
            }
        });
        let mut port = TcpSerial::connect_mode(&format!("sticky-motion://{addr}"), TOKEN, true).unwrap();
        let d = rustypot::DynamixelProtocolHandler::v2();
        port.write_all(&torque(true)).unwrap();
        for _ in 0..4 {
            port.write_all(&goal(&ids,2048)).unwrap();
            let rows = d.sync_read(&mut port,&ids,132,4).unwrap();
            assert_eq!(rows.len(),9);
            assert_eq!(rows[8],[8,8,0,0]);
        }
        port.write_all(&torque(false)).unwrap();
        peer.join().unwrap();
    }

    // Each step must consume exactly one sequence number and the next packet
    // must match the next requested command, even after a skipped goal.
    fn check_replies(steps: Vec<(Vec<u8>, u8)>, last_ok: bool) {
        const TOKEN: &str = "fixture-motion-token-at-least-32-chars";
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        let expected = steps.clone();
        let peer = thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            stream.set_read_timeout(Some(Duration::from_secs(2))).unwrap();
            motion_fixture_server(&mut stream, TOKEN);
            for (i, (command, reply)) in expected.iter().enumerate() {
                let mut packet = vec![0; command.len() + 42];
                stream.read_exact(&mut packet).unwrap();
                assert_eq!(&packet[2..6], &(i as u32 + 1).to_le_bytes());
                assert_eq!(&packet[10..10 + command.len()], command);
                stream.write_all(&[*reply]).unwrap();
            }
            assert_eq!(stream.read(&mut [0]).unwrap(), 0);
        });
        let mut port = TcpSerial::connect(&format!("sticky-motion://{addr}"), TOKEN).unwrap();
        for (i, (command, _)) in steps.iter().enumerate() {
            assert_eq!(port.write_all(command).is_ok(), i + 1 < steps.len() || last_ok);
        }
        drop(port);
        peer.join().unwrap();
    }

    #[test]
    fn invalid_full_goal_before_enable_is_never_sent() {
        const TOKEN: &str = "fixture-motion-token-at-least-32-chars";
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let addr = listener.local_addr().unwrap();
        let peer = thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            stream.set_read_timeout(Some(Duration::from_secs(2))).unwrap();
            motion_fixture_server(&mut stream, TOKEN);
            assert_eq!(stream.read(&mut [0]).unwrap(), 0);
        });
        let mut port = TcpSerial::connect(&format!("sticky-motion://{addr}"), TOKEN).unwrap();
        let full = goal(&[10, 11, 12, 13, 14, 15, 16, 17, 18], 4096);
        assert_eq!(port.write_all(&full).unwrap_err().kind(), io::ErrorKind::InvalidInput);
        peer.join().unwrap();
    }

    #[test]
    fn skipped_goal_advances_without_replay_for_each_active_group() {
        check_replies(vec![
            (torque(true), 0x06),
            (goal(&[11, 12, 13, 14, 15, 16], 2048), 0x16),
            (goal(&[10], 2048), 0x16),
            (goal(&[17, 18], 2048), 0x16),
            (goal(&[10, 11, 12, 13, 14, 15, 16, 17, 18], 2048), 0x16),
            (goal(&[10], 2049), 0x06),
            (torque(false), 0x06),
        ], true);
    }

    #[test]
    fn skip_rejected_before_enable_after_disable_and_on_non_goals() {
        let body = goal(&[10], 2048);
        let full = goal(&[10, 11, 12, 13, 14, 15, 16, 17, 18], 2048);
        check_replies(vec![(full.clone(), 0x06), (torque(true), 0x06)], true);
        check_replies(vec![(full, 0x16)], false);
        check_replies(vec![(body.clone(), 0x16)], false);
        check_replies(vec![
            (torque(true), 0x06), (torque(false), 0x06), (body.clone(), 0x16)
        ], false);
        let mut bad_crc = body.clone();
        bad_crc[13] ^= 1;
        let mut wrong_register = body[..body.len()-2].to_vec();
        wrong_register[8] = 112;
        wrong_register.extend(crc(&wrong_register).to_le_bytes());
        let mut wrong_width = body[..body.len()-2].to_vec();
        wrong_width[10] = 2;
        wrong_width.extend(crc(&wrong_width).to_le_bytes());
        for command in [
            torque(true), torque(false), bad_crc, wrong_register, wrong_width, goal(&[11], 2048),
            goal(&[18, 17], 2048), goal(&[10], -1), goal(&[10], 4096),
            goal(&[11, 12, 13, 14, 15, 16], 1000),
            vec![255,255,253,0,17,7,0,2,132,0,4,0,120,149],
        ] {
            check_replies(vec![(torque(true), 0x06), (command, 0x16)], false);
        }
        check_replies(vec![(torque(true), 0x06), (body, 0x15)], false);
    }

    #[test]
    fn idle_read_ack_tolerates_delay_but_active_read_fails_closed() {
        const TOKEN: &str = "fixture-motion-token-at-least-32-chars";
        let enable = torque(true);
        assert!(torque_state(&enable) == Some(TorqueState::Active));
        for active in [false,true] {
            let l=TcpListener::bind("127.0.0.1:0").unwrap(); let addr=l.local_addr().unwrap();
            let peer=thread::spawn(move || {
                let (mut stream,_)=l.accept().unwrap();
                stream.set_read_timeout(Some(Duration::from_secs(2))).unwrap();
                motion_fixture_server(&mut stream,TOKEN);
                if active {
                    let mut packet=[0u8;74]; stream.read_exact(&mut packet).unwrap();
                    stream.write_all(&[0x06]).unwrap();
                }
                let mut packet=[0u8;56]; stream.read_exact(&mut packet).unwrap();
                thread::sleep(Duration::from_millis(130));
                let _=stream.write_all(&[0x06]);
                let mut extra=[0u8]; assert_eq!(stream.read(&mut extra).unwrap_or(0),0);
            });
            let mut port=TcpSerial::connect(&format!("sticky-motion://{addr}"),TOKEN).unwrap();
            if active { port.write_all(&enable).unwrap(); }
            let read=[255,255,253,0,17,7,0,2,132,0,4,0,120,149];
            let result=port.write_all(&read);
            assert_eq!(result.is_ok(),!active);
            drop(port); peer.join().unwrap();
        }
    }

}
