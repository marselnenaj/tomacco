//! Ultra-low-latency Linux iOS Simulator runtime transport (`sim:<name>`):
//! - Direct `SIMFB` shared-memory frame ring (`mmap`) with `want_ns` pacing
//!   and lock-free seqlock reads (zero subprocesses, zero H.264 encode/decode)
//! - Direct `simhid.sock` Unix stream for sub-millisecond touch, multi-touch
//!   (`touch2`), hardware buttons, HID keys, and edge gestures
//! - Direct `SIMAX` accessibility bridge into Tomacco's unified `screen.*`
//!   hierarchy, `runtime.observe` context, and `runtime.actions`
use super::*;
use crate::{ios_sim, screen_tree, visual};
use std::{
    fs::OpenOptions,
    os::unix::fs::MetadataExt,
    time::{SystemTime, UNIX_EPOCH},
};

const SIMFB_MAGIC: u32 = u32::from_le_bytes(*b"SFBR");
const SIMFB_HEADER_BYTES: usize = 4096;
const SIMFB_SLOTS_OFFSET: usize = 64;
const SIMFB_SLOT_HDR_BYTES: usize = 32;
const SIMFB_WANT_NS_OFFSET: usize = 48;
const SIMFB_HELD_OFFSET: usize = 56;
const WANT_AHEAD_NS: u64 = 3_000_000_000;

pub fn requested(a: &Value) -> bool {
    s(a, "platform") == "ios" && s(a, "remote").is_empty() && ios_sim::is_sim_device(s(a, "device"))
}

pub fn validate(a: &Value) -> Result<()> {
    let name = ios_sim::device_name(s(a, "device"))?;
    ios_sim::require_binary()?;
    let _ = ios_sim::resolve_device_dir(&name)?;
    Ok(())
}

// ---------------------------------------------------------------------------
// Direct SIMFB shared-memory ring buffer reader (mmap + seqlock)
// ---------------------------------------------------------------------------

pub struct SimfbFrame {
    pub width: u32,
    pub height: u32,
    pub stride: u32,
    pub seq: u64,
    pub bgra: Vec<u8>,
}

pub struct SimfbRing {
    path: PathBuf,
    ptr: *mut u8,
    len: usize,
    writable: bool,
    dev_ino: (u64, u64),
    last_stamp: Option<Instant>,
}

unsafe impl Send for SimfbRing {}

impl Drop for SimfbRing {
    fn drop(&mut self) {
        self.unmap();
    }
}

impl SimfbRing {
    pub fn new(path: PathBuf) -> Self {
        Self {
            path,
            ptr: std::ptr::null_mut(),
            len: 0,
            writable: false,
            dev_ino: (0, 0),
            last_stamp: None,
        }
    }

    fn unmap(&mut self) {
        if !self.ptr.is_null() && self.len > 0 {
            unsafe {
                libc::munmap(self.ptr.cast(), self.len);
            }
        }
        self.ptr = std::ptr::null_mut();
        self.len = 0;
        self.writable = false;
        self.dev_ino = (0, 0);
    }

    fn ensure_mapped(&mut self) -> bool {
        let Ok(meta) = fs::metadata(&self.path) else {
            self.unmap();
            return false;
        };
        let len = meta.len() as usize;
        if len < SIMFB_HEADER_BYTES {
            self.unmap();
            return false;
        }
        let key = (meta.dev(), meta.ino());
        if !self.ptr.is_null() && self.dev_ino == key && self.len == len {
            return true;
        }
        self.unmap();
        let (file, writable) = match OpenOptions::new().read(true).write(true).open(&self.path) {
            Ok(f) => (f, true),
            Err(_) => match fs::File::open(&self.path) {
                Ok(f) => (f, false),
                Err(_) => return false,
            },
        };
        let prot = if writable {
            libc::PROT_READ | libc::PROT_WRITE
        } else {
            libc::PROT_READ
        };
        let ptr = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                len,
                prot,
                libc::MAP_SHARED,
                file.as_raw_fd(),
                0,
            )
        };
        if ptr == libc::MAP_FAILED {
            return false;
        }
        self.ptr = ptr.cast();
        self.len = len;
        self.writable = writable;
        self.dev_ino = key;
        self.last_stamp = None;
        true
    }

    fn bytes(&self) -> Option<&[u8]> {
        if self.ptr.is_null() || self.len < SIMFB_HEADER_BYTES {
            return None;
        }
        Some(unsafe { std::slice::from_raw_parts(self.ptr.cast_const(), self.len) })
    }

    /// Tell `simfb` a live reader wants 60 Hz presents for the next 3 seconds.
    pub fn stamp_want(&mut self) {
        if !self.ensure_mapped() || !self.writable {
            return;
        }
        if self
            .last_stamp
            .is_some_and(|t| t.elapsed() < Duration::from_millis(500))
        {
            return;
        }
        let now_ns = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos() as u64;
        let target_ns = now_ns.saturating_add(WANT_AHEAD_NS);
        unsafe {
            let slot = self.ptr.add(SIMFB_WANT_NS_OFFSET).cast::<u64>();
            std::ptr::write_volatile(slot, target_ns.to_le());
        }
        self.last_stamp = Some(Instant::now());
    }

    pub fn latest_seq(&mut self) -> Option<u64> {
        if !self.ensure_mapped() {
            return None;
        }
        let buf = self.bytes()?;
        if read_u32_le(buf, 0) != SIMFB_MAGIC {
            return None;
        }
        let seq = read_u64_le(buf, 32);
        (seq > 0).then_some(seq)
    }

    /// Lock-free seqlock snapshot of the newest published BGRA frame.
    pub fn read_latest(&mut self) -> Option<SimfbFrame> {
        if !self.ensure_mapped() {
            return None;
        }
        self.stamp_want();
        // If simfb was holding an unpublished frame during idle, wait briefly for release.
        let held = self
            .bytes()
            .map(|b| read_u64_le(b, SIMFB_HELD_OFFSET))
            .unwrap_or(0);
        if held != 0 {
            let start = Instant::now();
            let before = self.bytes().map(|b| read_u64_le(b, 32)).unwrap_or(0);
            while start.elapsed() < Duration::from_millis(120) {
                let now_seq = self.bytes().map(|b| read_u64_le(b, 32)).unwrap_or(0);
                let now_held = self
                    .bytes()
                    .map(|b| read_u64_le(b, SIMFB_HELD_OFFSET))
                    .unwrap_or(0);
                if now_seq != before || now_held == 0 {
                    break;
                }
                thread::sleep(Duration::from_millis(5));
            }
        }
        let buf = self.bytes()?;
        if read_u32_le(buf, 0) != SIMFB_MAGIC {
            return None;
        }
        let nslots = read_u32_le(buf, 8) as usize;
        let slot_bytes = read_u32_le(buf, 12) as usize;
        if nslots == 0 || nslots > 64 || slot_bytes == 0 {
            return None;
        }
        for _ in 0..4 {
            std::sync::atomic::fence(Ordering::Acquire);
            let latest = read_u32_le(buf, 40) as usize;
            if latest >= nslots {
                return None;
            }
            let slot_hdr = SIMFB_SLOTS_OFFSET + latest * SIMFB_SLOT_HDR_BYTES;
            if slot_hdr + SIMFB_SLOT_HDR_BYTES > SIMFB_HEADER_BYTES {
                return None;
            }
            let seq1 = read_u64_le(buf, slot_hdr);
            if seq1 == 0 {
                thread::sleep(Duration::from_millis(1));
                continue;
            }
            let w = read_u32_le(buf, slot_hdr + 16);
            let h = read_u32_le(buf, slot_hdr + 20);
            let stride = read_u32_le(buf, slot_hdr + 24);
            if w == 0 || h == 0 || w > 16384 || h > 16384 || stride < w * 4 {
                return None;
            }
            let data_off = SIMFB_HEADER_BYTES + latest * slot_bytes;
            let needed = stride as usize * h as usize;
            if data_off + needed > buf.len() || needed > slot_bytes {
                return None;
            }
            let mut bgra = vec![0u8; needed];
            bgra.copy_from_slice(&buf[data_off..data_off + needed]);
            std::sync::atomic::fence(Ordering::Acquire);
            let seq2 = read_u64_le(buf, slot_hdr);
            if seq1 == seq2 {
                return Some(SimfbFrame {
                    width: w,
                    height: h,
                    stride,
                    seq: seq1,
                    bgra,
                });
            }
        }
        None
    }
}

fn read_u32_le(buf: &[u8], off: usize) -> u32 {
    u32::from_le_bytes(buf[off..off + 4].try_into().unwrap())
}

fn read_u64_le(buf: &[u8], off: usize) -> u64 {
    u64::from_le_bytes(buf[off..off + 8].try_into().unwrap())
}

// ---------------------------------------------------------------------------
// Direct `simhid.sock` line protocol client
// ---------------------------------------------------------------------------

struct SimHid {
    path: PathBuf,
    sock: Option<UnixStream>,
}

impl SimHid {
    fn new(path: PathBuf) -> Self {
        Self { path, sock: None }
    }

    fn connect(&mut self) -> Result<&mut UnixStream> {
        if self.sock.is_none() {
            let resolved = fs::canonicalize(&self.path).unwrap_or_else(|_| self.path.clone());
            let stream = UnixStream::connect(&resolved).map_err(|e| {
                Error::new(
                    "ios_sim_hid_unavailable",
                    format!("Could not connect to simulator HID socket {}: {e}", resolved.display()),
                )
                .remedy("Confirm the simulator is booted and Xcode simulator parts are installed (ios.sim.setup_xcode)")
            })?;
            let _ = stream.set_write_timeout(Some(Duration::from_secs(3)));
            let _ = stream.set_read_timeout(Some(Duration::from_secs(3)));
            self.sock = Some(stream);
        }
        Ok(self.sock.as_mut().unwrap())
    }

    fn send_line(&mut self, line: &str) -> Result<()> {
        let payload = format!("{line}\n");
        for attempt in 0..2 {
            let res = self
                .connect()
                .and_then(|s| s.write_all(payload.as_bytes()).map_err(Error::from));
            if res.is_ok() {
                return Ok(());
            }
            self.sock = None;
            if attempt == 1 {
                return res;
            }
        }
        Ok(())
    }
}

/// Detect Apple's 4% edge zone for Home Indicator / Control Center / Back swipe.
pub fn edge_zone(x: f64, y: f64) -> &'static str {
    const BAND: f64 = 0.04;
    if y <= BAND {
        "top"
    } else if y >= 1.0 - BAND {
        "bottom"
    } else if x <= BAND {
        "left"
    } else if x >= 1.0 - BAND {
        "right"
    } else {
        "none"
    }
}

/// Map Tomacco's named key to a `simhid.sock` button or HID usage command.
pub fn format_key_commands(key: &str) -> Result<Vec<String>> {
    match key {
        "home" => Ok(vec!["button home down".into(), "button home up".into()]),
        "power" | "lock" => Ok(vec!["button lock down".into(), "button lock up".into()]),
        "volume_up" => Ok(vec!["button volup down".into(), "button volup up".into()]),
        "volume_down" => Ok(vec![
            "button voldown down".into(),
            "button voldown up".into(),
        ]),
        "menu" => Ok(vec!["button menu down".into(), "button menu up".into()]),
        "siri" => Ok(vec!["button siri down".into(), "button siri up".into()]),
        "action" => Ok(vec!["button action down".into(), "button action up".into()]),
        "mute" => Ok(vec!["button mute down".into(), "button mute up".into()]),
        "enter" => Ok(vec!["key down 0x28".into(), "key up 0x28".into()]),
        "escape" | "back" => Ok(vec!["key down 0x29".into(), "key up 0x29".into()]),
        "backspace" => Ok(vec!["key down 0x2a".into(), "key up 0x2a".into()]),
        "tab" => Ok(vec!["key down 0x2b".into(), "key up 0x2b".into()]),
        "delete" => Ok(vec!["key down 0x4c".into(), "key up 0x4c".into()]),
        "right" => Ok(vec!["key down 0x4f".into(), "key up 0x4f".into()]),
        "left" => Ok(vec!["key down 0x50".into(), "key up 0x50".into()]),
        "down" => Ok(vec!["key down 0x51".into(), "key up 0x51".into()]),
        "up" => Ok(vec!["key down 0x52".into(), "key up 0x52".into()]),
        _ => Err(Error::new(
            "unsupported_key",
            format!("Unsupported simulator key: {key}"),
        )),
    }
}

// ---------------------------------------------------------------------------
// Runtime `Device` implementation for `sim:<name>`
// ---------------------------------------------------------------------------

pub struct SimDevice {
    name: String,
    endpoints: ios_sim::DeviceEndpoints,
    ring: Option<SimfbRing>,
    hid: Option<SimHid>,
    shared: Shared,
    _heartbeat: Option<thread::JoinHandle<()>>,
}

pub fn connect(a: &Value, shared: Shared, _dir: &Path) -> Result<SimDevice> {
    let name = ios_sim::device_name(s(a, "device"))?;
    // Auto-thaw if frozen via cgroup v2 (<50 ms instant resume).
    if ios_sim::read_frozen_record(&name).is_some() {
        let _ = ios_sim::thaw_device(&name);
    }
    let endpoints = ios_sim::discover_endpoints(&name)?;
    let ring_path = endpoints.simfb_ring.clone().ok_or_else(|| {
        Error::new(
            "ios_sim_not_running",
            format!("Simulator '{name}' has no live SIMFB frame ring"),
        )
        .remedy("Boot the simulator first with ios.sim.start")
    })?;
    let mut ring = SimfbRing::new(ring_path.clone());
    ring.stamp_want();
    let frame = ring.read_latest();
    let (width, height) = frame
        .as_ref()
        .map(|f| (f.width, f.height))
        .unwrap_or((endpoints.width, endpoints.height));

    let profile_id = ios_sim::match_profile_id(&endpoints.model);
    let device_family = ios_sim::device_family(&endpoints.model);
    shared.lock().unwrap().update(json!({
        "transport": "x86sim/simfb",
        "codec": "simfb",
        "simfb_ring": ring_path,
        "simulator": true,
        "simulator_name": name,
        "device_family": device_family,
        "profile_id": profile_id,
        "profile_source": if profile_id.is_some() { "simulator-model" } else { "unknown" },
        "name": if endpoints.model.is_empty() { name.clone() } else { format!("{} · {}", endpoints.model, name) },
        "width": width,
        "height": height,
        "scale": endpoints.scale,
        "replay_ready": true,
    }))?;

    // Background keep-alive & frame counter watcher: stamps `want_ns` only while
    // desktop viewers are connected so backboardd drops to low-CPU idle otherwise.
    let hb_shared = shared.clone();
    let hb_path = ring_path;
    let heartbeat = thread::spawn(move || {
        let mut monitor = SimfbRing::new(hb_path);
        let mut last_seq = 0u64;
        loop {
            let (stopped, viewers) = {
                let h = hb_shared.lock().unwrap();
                (h.stopped.load(Ordering::Relaxed), h.viewers())
            };
            if stopped {
                break;
            }
            if viewers > 0 {
                monitor.stamp_want();
            }
            if let Some(seq) = monitor.latest_seq() {
                if seq != last_seq {
                    last_seq = seq;
                    let mut h = hb_shared.lock().unwrap();
                    h.state["packets"] = json!(seq);
                }
            }
            thread::sleep(Duration::from_millis(if viewers > 0 { 100 } else { 500 }));
        }
    });

    let hid = endpoints.simhid_sock.clone().map(SimHid::new);
    Ok(SimDevice {
        name,
        endpoints,
        ring: Some(ring),
        hid,
        shared,
        _heartbeat: Some(heartbeat),
    })
}

impl SimDevice {
    fn hid_mut(&mut self) -> Result<&mut SimHid> {
        if self.hid.is_none() {
            if let Ok(ep) = ios_sim::discover_endpoints(&self.name) {
                if let Some(sock) = ep.simhid_sock {
                    self.hid = Some(SimHid::new(sock));
                }
            }
        }
        self.hid.as_mut().ok_or_else(|| {
            Error::new(
                "ios_sim_hid_unavailable",
                format!("No simhid.sock found for simulator '{}'", self.name),
            )
            .remedy("Install Apple SimulatorHID from your Xcode.xip with ios.sim.setup_xcode and restart the simulator")
        })
    }

    fn send_touch(&mut self, phase: &str, x: f64, y: f64) -> Result<()> {
        let nx = x.clamp(0.0, 1.0);
        let ny = y.clamp(0.0, 1.0);
        let line = match phase {
            "down" => format!("touch down {nx:.5} {ny:.5} {}", edge_zone(nx, ny)),
            "move" => format!("touch move {nx:.5} {ny:.5}"),
            _ => format!("touch up {nx:.5} {ny:.5}"),
        };
        self.hid_mut()?.send_line(&line)
    }

    fn send_touch2(&mut self, phase: &str, x1: f64, y1: f64, x2: f64, y2: f64) -> Result<()> {
        let line = format!(
            "touch2 {phase} {:.5} {:.5} {:.5} {:.5}",
            x1.clamp(0.0, 1.0),
            y1.clamp(0.0, 1.0),
            x2.clamp(0.0, 1.0),
            y2.clamp(0.0, 1.0)
        );
        self.hid_mut()?.send_line(&line)
    }
}

impl Device for SimDevice {
    fn input(&mut self, a: &Value) -> Result {
        match s(a, "action") {
            "touch" => {
                require(a, &["x", "y", "phase"])?;
                self.send_touch(s(a, "phase"), number(a, "x"), number(a, "y"))?;
                Ok(json!({"delivered": true, "transport": "simhid"}))
            }
            "tap" => {
                require(a, &["x", "y"])?;
                let (x, y) = (number(a, "x"), number(a, "y"));
                self.send_touch("down", x, y)?;
                thread::sleep(Duration::from_millis(25));
                self.send_touch("up", x, y)?;
                Ok(json!({"delivered": true, "transport": "simhid"}))
            }
            "swipe" => {
                require(a, &["x", "y", "x2", "y2"])?;
                let (x1, y1, x2, y2) = (
                    number(a, "x"),
                    number(a, "y"),
                    number(a, "x2"),
                    number(a, "y2"),
                );
                let duration = a["duration"].as_f64().unwrap_or(0.25).clamp(0.05, 5.0);
                let steps = (duration * 60.0).ceil().max(2.0) as u32;
                self.send_touch("down", x1, y1)?;
                for i in 1..=steps {
                    let t = f64::from(i) / f64::from(steps);
                    let x = x1 + (x2 - x1) * t;
                    let y = y1 + (y2 - y1) * t;
                    thread::sleep(Duration::from_secs_f64(duration / f64::from(steps)));
                    self.send_touch(if i == steps { "up" } else { "move" }, x, y)?;
                }
                Ok(json!({"delivered": true, "transport": "simhid"}))
            }
            "pinch" => {
                require(a, &["x", "y", "scale"])?;
                let (cx, cy) = (number(a, "x"), number(a, "y"));
                let scale = number(a, "scale").clamp(0.05, 20.0);
                let duration = a["duration"].as_f64().unwrap_or(0.3).clamp(0.05, 5.0);
                let (from, to) = if scale >= 1.0 {
                    (0.08, (0.08 * scale).min(0.45))
                } else {
                    (0.3, (0.3 * scale).max(0.02))
                };
                let steps = (duration * 60.0).ceil().max(2.0) as u32;
                self.send_touch2("down", cx - from, cy, cx + from, cy)?;
                for i in 1..=steps {
                    let t = f64::from(i) / f64::from(steps);
                    let d = from + (to - from) * t;
                    thread::sleep(Duration::from_secs_f64(duration / f64::from(steps)));
                    self.send_touch2(
                        if i == steps { "up" } else { "move" },
                        cx - d,
                        cy,
                        cx + d,
                        cy,
                    )?;
                }
                Ok(json!({"delivered": true, "transport": "simhid"}))
            }
            "gesture" => {
                let contacts = super::check_gesture(a)?;
                let started = Instant::now();
                if contacts.len() == 2 {
                    let max_len = contacts[0].len().max(contacts[1].len());
                    for idx in 0..max_len {
                        let p1 = contacts[0][idx.min(contacts[0].len() - 1)];
                        let p2 = contacts[1][idx.min(contacts[1].len() - 1)];
                        let due = started + Duration::from_millis(p1.2.max(p2.2));
                        let now = Instant::now();
                        if due > now {
                            thread::sleep(due - now);
                        }
                        let phase = if idx == 0 {
                            "down"
                        } else if idx + 1 == max_len {
                            "up"
                        } else {
                            "move"
                        };
                        self.send_touch2(phase, p1.0, p1.1, p2.0, p2.1)?;
                    }
                } else {
                    for trace in &contacts {
                        let last = trace.len() - 1;
                        for (i, (x, y, t)) in trace.iter().enumerate() {
                            let due = started + Duration::from_millis(*t);
                            let now = Instant::now();
                            if due > now {
                                thread::sleep(due - now);
                            }
                            let phase = if i == 0 {
                                "down"
                            } else if i == last {
                                "up"
                            } else {
                                "move"
                            };
                            self.send_touch(phase, *x, *y)?;
                        }
                    }
                }
                Ok(json!({
                    "delivered": true,
                    "mode": "live",
                    "transport": "simhid",
                    "contacts": contacts.len(),
                    "elapsed_ms": started.elapsed().as_millis() as u64,
                }))
            }
            "key" => {
                require(a, &["key"])?;
                let cmds = format_key_commands(s(a, "key"))?;
                let hid = self.hid_mut()?;
                for (i, cmd) in cmds.iter().enumerate() {
                    if i > 0 {
                        thread::sleep(Duration::from_millis(20));
                    }
                    hid.send_line(cmd)?;
                }
                Ok(json!({"delivered": true, "transport": "simhid"}))
            }
            "rotate" => {
                self.hid_mut()?.send_line("rotate right")?;
                Ok(json!({"delivered": true, "transport": "simhid"}))
            }
            "text" | "fill" => {
                require(a, &["text"])?;
                let text = s(a, "text");
                if s(a, "action") == "fill" && a.get("x").is_some() && a.get("y").is_some() {
                    self.send_touch("down", number(a, "x"), number(a, "y"))?;
                    thread::sleep(Duration::from_millis(25));
                    self.send_touch("up", number(a, "x"), number(a, "y"))?;
                    thread::sleep(Duration::from_millis(80));
                }
                let mut args = vec!["--phone", &self.name, "type", text];
                if b(a, "clear") {
                    args.push("--clear");
                }
                if b(a, "submit") {
                    args.push("--submit");
                }
                ios_sim::run_x86sim(&args, 20, true, None)?;
                Ok(json!({"delivered": true, "transport": "x86sim-type"}))
            }
            other => Err(Error::new(
                "unsupported_input",
                format!("Unsupported simulator input action: {other}"),
            )),
        }
    }

    fn capture(&mut self, path: &Path) -> Result {
        if let Some(ring) = self.ring.as_mut() {
            if let Some(frame) = ring.read_latest() {
                let png = visual::encode_fast_bgra(
                    frame.width,
                    frame.height,
                    frame.stride as usize,
                    &frame.bgra,
                )?;
                if let Some(parent) = path.parent() {
                    fs::create_dir_all(parent)?;
                }
                fs::write(path, &png)?;
                let sha = digest(&png);
                {
                    let mut h = self.shared.lock().unwrap();
                    h.state["width"] = json!(frame.width);
                    h.state["height"] = json!(frame.height);
                }
                return Ok(json!({
                    "path": path,
                    "width": frame.width,
                    "height": frame.height,
                    "bytes": png.len(),
                    "sha256": sha,
                    "seq": frame.seq,
                    "source": "simfb-mmap",
                }));
            }
        }
        // Fallback to x86sim CLI screenshot if ring not yet populated.
        let out_str = path.to_string_lossy().into_owned();
        ios_sim::run_x86sim(
            &["--phone", &self.name, "screenshot", &out_str],
            20,
            true,
            None,
        )?;
        let data = fs::read(path)?;
        let (w, h) = crate::screen::png_size(path)?;
        Ok(json!({
            "path": path,
            "width": w,
            "height": h,
            "bytes": data.len(),
            "sha256": digest(&data),
            "source": "x86sim-cli",
        }))
    }

    fn hierarchy(&mut self) -> Result {
        let snap = ios_sim::snapshot_json(&self.name, true, false, false, false)?;
        let scale = self.endpoints.scale;
        let xml = screen_tree::simax_to_uiautomator(&snap, scale)?;
        Ok(json!({
            "xml": xml,
            "source": "simax",
            "rev": snap["rev"],
            "front": snap["front"],
        }))
    }

    fn geometry(&mut self) -> Result {
        let (width, height) = if let Some(ring) = self.ring.as_mut() {
            ring.read_latest()
                .map(|f| (f.width, f.height))
                .unwrap_or((self.endpoints.width, self.endpoints.height))
        } else {
            (self.endpoints.width, self.endpoints.height)
        };
        let scale = self.endpoints.scale;
        Ok(json!({
            "available": true,
            "source": "simfb",
            "width": width,
            "height": height,
            "points_width": (f64::from(width) / scale).round() as u32,
            "points_height": (f64::from(height) / scale).round() as u32,
            "scale": scale,
            "orientation": derived_orientation(width, height),
            "rotation": if width > height { 1 } else { 0 },
            "coordinate_space": coordinate_space(),
        }))
    }

    fn context(&mut self) -> Result {
        let Ok(snap) = ios_sim::snapshot_json(&self.name, true, false, false, false) else {
            return Ok(json!({
                "app": unavailable("SIMAX snapshot not ready"),
                "keyboard": unavailable("SIMAX snapshot not ready"),
                "focus": unavailable("SIMAX snapshot not ready"),
            }));
        };
        let front = snap["front"]
            .as_array()
            .and_then(|arr| arr.first())
            .and_then(Value::as_str)
            .unwrap_or("");
        let home_screen = front == "com.apple.springboard" || front.is_empty();
        let elements = snap["elements"].as_array();
        let has_key = elements.is_some_and(|els| els.iter().any(|e| e["role"] == "key"));
        let focused_el = elements.and_then(|els| els.iter().find(|e| e["focused"] == true));
        Ok(json!({
            "app": {
                "available": !front.is_empty(),
                "source": "simax",
                "bundle_id": front,
                "name": front.rsplit('.').next().unwrap_or(front),
                "home_screen": home_screen,
            },
            "keyboard": {
                "available": true,
                "source": "simax",
                "visible": has_key,
            },
            "focus": {
                "available": true,
                "source": "simax",
                "focused": focused_el.is_some(),
                "label": focused_el.and_then(|e| e["label"].as_str()),
                "role": focused_el.and_then(|e| e["role"].as_str()),
            },
        }))
    }

    fn capabilities(&self) -> Value {
        json!({
            "live_touch": true,
            "contacts": 2,
            "pinch": true,
            "fill": true,
            "rotate": true,
            "scancode": false,
            "keys": [
                "home", "power", "lock", "volume_up", "volume_down",
                "back", "escape", "enter", "backspace", "delete", "tab",
                "up", "down", "left", "right", "menu", "siri", "action", "mute"
            ],
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn edge_zone_prioritizes_top_and_bottom_corners() {
        assert_eq!(edge_zone(0.01, 0.01), "top");
        assert_eq!(edge_zone(0.5, 0.99), "bottom");
        assert_eq!(edge_zone(0.01, 0.5), "left");
        assert_eq!(edge_zone(0.99, 0.5), "right");
        assert_eq!(edge_zone(0.5, 0.5), "none");
    }

    #[test]
    fn simfb_ring_reads_latest_slot_and_stamps_want_ns() {
        let tmp = tempfile::tempdir().unwrap();
        let ring_path = tmp.path().join("test-simfb.ring");
        let w = 4u32;
        let h = 2u32;
        let stride = w * 4;
        let slot_bytes = (stride * h) as usize;
        let nslots = 2u32;
        let mut buf = vec![0u8; SIMFB_HEADER_BYTES + slot_bytes * nslots as usize];
        buf[0..4].copy_from_slice(&SIMFB_MAGIC.to_le_bytes());
        buf[4..8].copy_from_slice(&1u32.to_le_bytes());
        buf[8..12].copy_from_slice(&nslots.to_le_bytes());
        buf[12..16].copy_from_slice(&(slot_bytes as u32).to_le_bytes());
        buf[16..20].copy_from_slice(&w.to_le_bytes());
        buf[20..24].copy_from_slice(&h.to_le_bytes());
        buf[24..28].copy_from_slice(&stride.to_le_bytes());
        buf[32..40].copy_from_slice(&7u64.to_le_bytes()); // seq = 7
        buf[40..44].copy_from_slice(&1u32.to_le_bytes()); // latest = slot 1
        // Slot 1 header at offset 64 + 32 = 96
        let sh = SIMFB_SLOTS_OFFSET + SIMFB_SLOT_HDR_BYTES;
        buf[sh..sh + 8].copy_from_slice(&7u64.to_le_bytes());
        buf[sh + 16..sh + 20].copy_from_slice(&w.to_le_bytes());
        buf[sh + 20..sh + 24].copy_from_slice(&h.to_le_bytes());
        buf[sh + 24..sh + 28].copy_from_slice(&stride.to_le_bytes());
        // Pixel data in slot 1: blue=10, green=20, red=30, alpha=255
        let data_off = SIMFB_HEADER_BYTES + slot_bytes;
        for px in buf[data_off..data_off + slot_bytes].chunks_exact_mut(4) {
            px.copy_from_slice(&[10, 20, 30, 255]);
        }
        fs::write(&ring_path, &buf).unwrap();

        let mut ring = SimfbRing::new(ring_path.clone());
        let frame = ring.read_latest().expect("should read frame from ring");
        assert_eq!((frame.width, frame.height, frame.seq), (4, 2, 7));
        assert_eq!(&frame.bgra[0..4], &[10, 20, 30, 255]);

        // Verify want_ns was stamped into the file header.
        let updated = fs::read(&ring_path).unwrap();
        let want_ns = read_u64_le(&updated, SIMFB_WANT_NS_OFFSET);
        assert!(want_ns > 0);

        // Verify fast BGRA PNG encoder produces valid PNG with matching dimensions.
        let png = visual::encode_fast_bgra(
            frame.width,
            frame.height,
            frame.stride as usize,
            &frame.bgra,
        )
        .unwrap();
        let decoded = visual::decode(&png).unwrap();
        assert_eq!((decoded.width, decoded.height), (4, 2));
        // BGRA [10,20,30,255] -> RGBA [30,20,10,255]
        assert_eq!(&decoded.pixels[0..4], &[30, 20, 10, 255]);
    }
}
