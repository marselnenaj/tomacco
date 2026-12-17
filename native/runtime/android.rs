//! scrcpy 4.1 transport. The separately installed upstream server supplies OS pixels.
#![cfg_attr(not(test), deny(clippy::unwrap_used))]
use super::*;
use crate::devices;
use std::net::{Shutdown, TcpStream};

pub fn server_path(a: &Value) -> Result<PathBuf> {
    if !s(a, "server").is_empty() {
        return path(s(a, "server"), false, true);
    }
    let client = PathBuf::from(tc::find("scrcpy")?);
    let mut candidates = Vec::with_capacity(3);
    if let Some(dir) = client.parent() {
        candidates.push(dir.join("scrcpy-server"));
        candidates.push(dir.join("../share/scrcpy/scrcpy-server"));
    }
    candidates.push(PathBuf::from("/usr/share/scrcpy/scrcpy-server"));
    for candidate in candidates {
        if candidate.is_file() {
            return Ok(candidate.canonicalize()?);
        }
    }
    Err(Error::new(
        "scrcpy_server_missing",
        "The native Android view requires the scrcpy 4.1 server",
    )
    .remedy("Install scrcpy 4.1 or pass the server JAR path to runtime.start"))
}
struct Forward {
    device: String,
    port: u16,
    jar: String,
}
pub fn recover(state: &Value) -> Result<()> {
    let port = n(state, "adb_port");
    let scid = n(state, "scrcpy_id");
    if port == 0 || port > 65535 || scid > 0x7fff_ffff {
        return Ok(());
    }
    let mut command = devices::adb(s(state, "device"))?;
    command.extend(argv(&["forward", "--list"]));
    let current = tc::run(&command, 5, None, true)?;
    let expected = format!(
        "{} tcp:{port} localabstract:scrcpy_{scid:08x}",
        s(state, "device")
    );
    // A reused ADB port belongs to its new owner and must not be removed.
    if s(&current, "stdout")
        .lines()
        .any(|line| line.trim() == expected)
    {
        let _cleanup = Forward {
            device: s(state, "device").into(),
            port: port as u16,
            jar: format!("/data/local/tmp/tomacco-live-{scid:08x}.jar"),
        };
    }
    Ok(())
}
impl Drop for Forward {
    fn drop(&mut self) {
        if let Ok(mut command) = devices::adb(&self.device) {
            command.extend(argv(&[
                "forward",
                "--remove",
                &format!("tcp:{}", self.port),
            ]));
            let _ = tc::run(&command, 5, None, false);
        }
        if let Ok(command) = devices::shell(&self.device, &argv(&["rm", "-f", &self.jar])) {
            let _ = tc::run(&command, 5, None, false);
        }
    }
}
pub struct Android {
    control: TcpStream,
    video: TcpStream,
    shared: Shared,
    device: String,
    /// The launcher's package, read once, to tell the Home Screen from an app.
    launcher: Option<Option<String>>,
    _server: ManagedProcess,
    _forward: Forward,
}
impl Drop for Android {
    fn drop(&mut self) {
        let _ = self.control.shutdown(Shutdown::Both);
        let _ = self.video.shutdown(Shutdown::Both);
    }
}
pub fn connect(a: &Value, shared: Shared, dir: &Path) -> Result<Android> {
    let device = s(a, "device");
    let scid = (uuid::Uuid::new_v4().as_u128() as u32) & 0x7fff_ffff;
    let jar = format!("/data/local/tmp/tomacco-live-{scid:08x}.jar");
    let mut push = devices::adb(device)?;
    push.extend(vec![
        "push".into(),
        server_path(a)?.to_string_lossy().into_owned(),
        jar.clone(),
    ]);
    tc::run(&push, 20, None, true)?;
    let mut forward = devices::adb(device)?;
    forward.extend(argv(&[
        "forward",
        "tcp:0",
        &format!("localabstract:scrcpy_{scid:08x}"),
    ]));
    let response = tc::run(&forward, 10, None, true)?;
    let port = s(&response, "stdout")
        .trim()
        .parse::<u16>()
        .map_err(|_| Error::new("adb_forward", "ADB did not allocate a forwarding port"))?;
    let guard = Forward {
        device: device.into(),
        port,
        jar: jar.clone(),
    };
    shared
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .update(json!({"adb_port":port,"scrcpy_id":scid}))?;
    let args = vec![
        "env".into(),
        format!("CLASSPATH={jar}"),
        "app_process".into(),
        "/".into(),
        "com.genymobile.scrcpy.Server".into(),
        "4.1".into(),
        format!("scid={scid:08x}"),
        "tunnel_forward=true".into(),
        "audio=false".into(),
        "video_codec=h264".into(),
        format!("max_fps={}", n(a, "fps")),
        format!("video_bit_rate={}", n(a, "bit_rate")),
        "clipboard_autosync=false".into(),
        "video_codec_options=i-frame-interval=1".into(),
    ];
    let mut server = spawn(&devices::shell(device, &args)?, &dir.join("server.log"))?;
    let deadline = Instant::now() + Duration::from_secs(15);
    let mut video = loop {
        if shared
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .stopped
            .load(Ordering::Relaxed)
        {
            return Err(Error::new("runtime_stopped", "Connection was cancelled"));
        }
        if server.0.try_wait()?.is_some() {
            return Err(Error::new(
                "scrcpy_failed",
                format!(
                    "Android display server exited: {}",
                    fs::read_to_string(dir.join("server.log")).unwrap_or_default()
                ),
            )
            .remedy("Tomacco uses the scrcpy 4.1 wire protocol; install the matching server"));
        }
        if let Ok(mut stream) = TcpStream::connect(("127.0.0.1", port)) {
            stream.set_read_timeout(Some(Duration::from_millis(500)))?;
            let mut dummy = [255];
            if stream.read_exact(&mut dummy).is_ok() && dummy == [0] {
                break stream;
            }
        }
        if Instant::now() > deadline {
            return Err(Error::new(
                "scrcpy_timeout",
                "Android display server did not connect",
            ));
        }
        thread::sleep(Duration::from_millis(100));
    };
    // scrcpy sends its device/codec headers only after both sockets are accepted.
    let control = TcpStream::connect(("127.0.0.1", port))?;
    control.set_nodelay(true)?;
    control.set_write_timeout(Some(Duration::from_secs(2)))?;
    video.set_read_timeout(Some(Duration::from_secs(10)))?;
    let mut name = [0u8; 64];
    video.read_exact(&mut name)?;
    let mut codec = [0u8; 4];
    video.read_exact(&mut codec)?;
    if codec != *b"h264" {
        return Err(Error::new(
            "unsupported_codec",
            "Android did not negotiate H.264",
        ));
    }
    let device_name = String::from_utf8_lossy(&name)
        .trim_end_matches('\0')
        .to_owned();
    let mut header = [0u8; 12];
    video.read_exact(&mut header)?;
    if header[0] & 0x80 == 0 {
        return Err(Error::new(
            "scrcpy_protocol",
            "Expected scrcpy 4.1 display metadata",
        ));
    }
    let (width, height) = dimensions(&header)?;
    shared.lock().unwrap_or_else(|e| e.into_inner()).update(json!({"name":device_name,"width":width,"height":height,"codec":"h264","transport":"adb/scrcpy-4.1","packetization":"access-unit","fps_limit":n(a,"fps")}))?;
    // An idle Android display need not emit frames. Drop shuts down this socket.
    video.set_read_timeout(None)?;
    let mut reader = video.try_clone()?;
    let hub = shared.clone();
    thread::spawn(move || {
        let result = (|| -> Result<()> {
            loop {
                let mut header = [0u8; 12];
                reader.read_exact(&mut header)?;
                if header[0] & 0x80 != 0 {
                    let (width, height) = dimensions(&header)?;
                    hub.lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .update(json!({"width":width,"height":height}))?;
                    continue;
                }
                let flags = u64::from_be_bytes([
                    header[0], header[1], header[2], header[3], header[4], header[5], header[6],
                    header[7],
                ]);
                let size =
                    u32::from_be_bytes([header[8], header[9], header[10], header[11]]) as usize;
                if size == 0 || size > 16 * 1024 * 1024 {
                    return Err(Error::new(
                        "video_protocol",
                        "Invalid Android video packet length",
                    ));
                }
                let mut bytes = vec![0; size];
                reader.read_exact(&mut bytes)?;
                hub.lock().unwrap_or_else(|e| e.into_inner()).video(
                    bytes,
                    flags & (1 << 62) != 0,
                    flags & (1 << 61) != 0,
                );
            }
        })();
        let mut h = hub.lock().unwrap_or_else(|e| e.into_inner());
        if !h.stopped.load(Ordering::Relaxed) {
            if let Err(err) = result {
                let _ = h.update(json!({"error": err.message}));
            }
            h.stopped.store(true, Ordering::Relaxed);
        }
    });
    let mut drain = control.try_clone()?;
    thread::spawn(move || {
        let _ = std::io::copy(&mut drain, &mut std::io::sink());
    });
    Ok(Android {
        control,
        video,
        shared,
        device: device.into(),
        launcher: None,
        _server: server,
        _forward: guard,
    })
}
/// scrcpy's limit for one clipboard text, in bytes.
pub const PASTE_LIMIT: usize = (1 << 18) - 14;
/// A scrcpy SET_CLIPBOARD message that also presses paste. A nonzero
/// sequence asks the server to acknowledge once the clipboard is set.
pub fn clipboard_packet(sequence: u64, text: &str) -> Vec<u8> {
    let bytes = text.as_bytes();
    let mut packet = vec![9];
    packet.extend(sequence.to_be_bytes());
    packet.push(1);
    packet.extend((bytes.len() as u32).to_be_bytes());
    packet.extend(bytes);
    packet
}
/// Reads device messages until the clipboard acknowledgement of `sequence`.
fn await_clipboard_ack(stream: &mut impl Read, sequence: u64) -> Result<()> {
    loop {
        let mut kind = [0u8];
        stream.read_exact(&mut kind)?;
        match kind[0] {
            // Device clipboard text, which autosync off should not send.
            0 => {
                let mut length = [0u8; 4];
                stream.read_exact(&mut length)?;
                let length = u32::from_be_bytes(length) as u64;
                std::io::copy(&mut stream.take(length), &mut std::io::sink())?;
            }
            1 => {
                let mut value = [0u8; 8];
                stream.read_exact(&mut value)?;
                if u64::from_be_bytes(value) == sequence {
                    return Ok(());
                }
            }
            _ => {
                return Err(Error::new(
                    "scrcpy_protocol",
                    "Unexpected message from the Android control server",
                ));
            }
        }
    }
}
/// Pastes UTF-8 text into the focused field without a display session. A
/// control-only scrcpy server sets the device clipboard and presses paste;
/// `adb shell input text` cannot type characters outside ASCII.
pub fn paste(device: &str, text: &str) -> Result {
    if text.len() > PASTE_LIMIT {
        return Err(Error::new(
            "text_too_long",
            format!("Text through the clipboard is limited to {PASTE_LIMIT} bytes"),
        ));
    }
    let server = server_path(&json!({})).map_err(|error| {
        Error::new(
            "text_unsupported",
            "Text outside ASCII goes through the device clipboard, which needs the scrcpy 4.1 server",
        )
        .remedy("Configure scrcpy with settings.configure, or run testing.setup and use testing.action with fill")
        .details(error.value())
    })?;
    let sdk = tc::run(
        &devices::shell(device, &argv(&["getprop", "ro.build.version.sdk"]))?,
        10,
        None,
        true,
    )?;
    if s(&sdk, "stdout").trim().parse::<u64>().unwrap_or(0) < 24 {
        return Err(Error::new(
            "text_unsupported",
            "Pasting text outside ASCII needs Android 7 (API 24) or newer",
        )
        .remedy("Run testing.setup and use testing.action with fill"));
    }
    let scid = (uuid::Uuid::new_v4().as_u128() as u32) & 0x7fff_ffff;
    let jar = format!("/data/local/tmp/tomacco-paste-{scid:08x}.jar");
    let mut push = devices::adb(device)?;
    push.extend(vec![
        "push".into(),
        server.to_string_lossy().into_owned(),
        jar.clone(),
    ]);
    tc::run(&push, 20, None, true)?;
    let mut forward = devices::adb(device)?;
    forward.extend(argv(&[
        "forward",
        "tcp:0",
        &format!("localabstract:scrcpy_{scid:08x}"),
    ]));
    let response = tc::run(&forward, 10, None, true)?;
    let port = s(&response, "stdout")
        .trim()
        .parse::<u16>()
        .map_err(|_| Error::new("adb_forward", "ADB did not allocate a forwarding port"))?;
    let _forward = Forward {
        device: device.into(),
        port,
        jar: jar.clone(),
    };
    let logs = tempfile::tempdir()?;
    let log = logs.path().join("server.log");
    let args = vec![
        "env".into(),
        format!("CLASSPATH={jar}"),
        "app_process".into(),
        "/".into(),
        "com.genymobile.scrcpy.Server".into(),
        "4.1".into(),
        format!("scid={scid:08x}"),
        "tunnel_forward=true".into(),
        "video=false".into(),
        "audio=false".into(),
        "control=true".into(),
        "send_device_meta=false".into(),
        "clipboard_autosync=false".into(),
        "cleanup=false".into(),
    ];
    let mut server = spawn(&devices::shell(device, &args)?, &log)?;
    let deadline = Instant::now() + Duration::from_secs(15);
    let mut control = loop {
        if server.0.try_wait()?.is_some() {
            return Err(Error::new(
                "scrcpy_failed",
                format!(
                    "Android control server exited: {}",
                    fs::read_to_string(&log).unwrap_or_default()
                ),
            )
            .remedy("Tomacco uses the scrcpy 4.1 wire protocol; install the matching server"));
        }
        if let Ok(mut stream) = TcpStream::connect(("127.0.0.1", port)) {
            stream.set_read_timeout(Some(Duration::from_millis(500)))?;
            let mut dummy = [255];
            if stream.read_exact(&mut dummy).is_ok() && dummy == [0] {
                break stream;
            }
        }
        if Instant::now() > deadline {
            return Err(Error::new(
                "scrcpy_timeout",
                "Android control server did not connect",
            ));
        }
        thread::sleep(Duration::from_millis(100));
    };
    control.set_nodelay(true)?;
    control.set_write_timeout(Some(Duration::from_secs(5)))?;
    control.set_read_timeout(Some(Duration::from_secs(10)))?;
    let sequence = (uuid::Uuid::new_v4().as_u128() as u64) | 1;
    control.write_all(&clipboard_packet(sequence, text))?;
    await_clipboard_ack(&mut control, sequence).map_err(|error| {
        Error::new(
            "paste_unconfirmed",
            "Android did not confirm the clipboard text",
        )
        .details(error.value())
    })?;
    // The server injects paste asynchronously before it acknowledges; give the
    // event a moment to leave the server process before it is stopped.
    thread::sleep(Duration::from_millis(200));
    let _ = control.shutdown(Shutdown::Both);
    drop(server);
    Ok(json!({"delivered":true,"method":"clipboard","bytes":text.len()}))
}
fn dimensions(header: &[u8; 12]) -> Result<(u32, u32)> {
    let width = u32::from_be_bytes([header[4], header[5], header[6], header[7]]);
    let height = u32::from_be_bytes([header[8], header[9], header[10], header[11]]);
    if width == 0 || height == 0 || width > 16384 || height > 16384 {
        return Err(Error::new("video_protocol", "Invalid display dimensions"));
    }
    Ok((width, height))
}
/// What `dumpsys input_method` says about the keyboard and the edited field:
/// whether the soft keyboard is shown, and whether an editor (a field with a
/// non-zero inputType) is attached to the input method, which also holds
/// with a hardware keyboard that keeps the soft one hidden.
pub fn keyboard_state(dump: &str) -> (Option<bool>, Option<bool>) {
    let shown = dump
        .lines()
        .find_map(|line| line.trim().strip_prefix("mInputShown="))
        .map(|v| v.trim().starts_with("true"));
    let input_type =
        regex::Regex::new(r"inputType=(?:0x)?([0-9a-fA-F]+)").expect("valid inputType regex");
    let editor = dump
        .lines()
        .filter(|line| {
            line.contains("mCurAttribute")
                || line.contains("mCurEditorInfo")
                || line.contains("mEditorInfo")
        })
        .find_map(|line| {
            input_type.captures(line).and_then(|c| {
                u64::from_str_radix(&c[1], 16)
                    .ok()
                    .or_else(|| c[1].parse().ok())
            })
        })
        .map(|v| v != 0);
    (shown, editor)
}
/// The launcher's package from `cmd package resolve-activity --brief`.
pub fn launcher_package(output: &str) -> Option<String> {
    output
        .lines()
        .map(str::trim)
        .rfind(|line| line.contains('/'))
        .and_then(|line| line.split('/').next())
        .filter(|p| {
            !p.is_empty()
                && p.chars()
                    .all(|c| c.is_ascii_alphanumeric() || c == '.' || c == '_')
        })
        .map(String::from)
}
impl Android {
    fn shell(&self, args: &[&str], timeout: u64) -> Result<String> {
        crate::perf::shell_out(&self.device, args, timeout)
    }
    fn touch(&mut self, a: &Value, phase: u8) -> Result<()> {
        self.touch_pointer(0, number(a, "x"), number(a, "y"), phase)
    }
    /// One touch event of pointer `id`, at 0..1 of the display. scrcpy turns
    /// a down or up of a second pointer into ACTION_POINTER_DOWN/UP itself.
    fn touch_pointer(&mut self, id: u64, nx: f64, ny: f64, phase: u8) -> Result<()> {
        let h = self.shared.lock().unwrap_or_else(|e| e.into_inner());
        let width = n(&h.state, "width") as u16;
        let height = n(&h.state, "height") as u16;
        let x = (nx.clamp(0.0, 1.0) * f64::from(width.max(1) - 1)).round() as u32;
        let y = (ny.clamp(0.0, 1.0) * f64::from(height.max(1) - 1)).round() as u32;
        drop(h);
        let mut packet = vec![2, phase];
        packet.extend(id.to_be_bytes());
        packet.extend(x.to_be_bytes());
        packet.extend(y.to_be_bytes());
        packet.extend(width.to_be_bytes());
        packet.extend(height.to_be_bytes());
        packet.extend(
            (if phase == 1 || phase == 3 {
                0u16
            } else {
                65535u16
            })
            .to_be_bytes(),
        );
        packet.extend([0; 8]);
        self.control.write_all(&packet)?;
        Ok(())
    }
    fn key(&mut self, key: u32) -> Result<()> {
        for direction in [0, 1] {
            let mut packet = vec![0, direction];
            packet.extend(key.to_be_bytes());
            packet.extend([0; 8]);
            self.control.write_all(&packet)?;
        }
        Ok(())
    }
}
impl Device for Android {
    fn input(&mut self, a: &Value) -> Result {
        match s(a, "action") {
            "touch" => {
                require(a, &["x", "y", "phase"])?;
                self.touch(
                    a,
                    match s(a, "phase") {
                        "down" => 0,
                        "up" => 1,
                        "move" => 2,
                        _ => 3,
                    },
                )?;
            }
            "tap" => {
                require(a, &["x", "y"])?;
                self.touch(a, 0)?;
                self.touch(a, 1)?;
            }
            "swipe" => {
                require(a, &["x", "y", "x2", "y2"])?;
                let duration = number(a, "duration");
                let steps = (duration * 60.0).ceil().max(1.0) as u32;
                self.touch(a, 0)?;
                for i in 1..=steps {
                    let mut p = a.clone();
                    let t = f64::from(i) / f64::from(steps);
                    p["x"] = json!(number(a, "x") + (number(a, "x2") - number(a, "x")) * t);
                    p["y"] = json!(number(a, "y") + (number(a, "y2") - number(a, "y")) * t);
                    thread::sleep(Duration::from_secs_f64(duration / f64::from(steps)));
                    self.touch(&p, if i == steps { 1 } else { 2 })?;
                }
            }
            "key" => {
                require(a, &["key"])?;
                let key = match s(a, "key") {
                    "home" => 3,
                    "back" | "escape" => 4,
                    "up" => 19,
                    "down" => 20,
                    "left" => 21,
                    "right" => 22,
                    "enter" => 66,
                    "backspace" => 67,
                    "delete" => 112,
                    "tab" => 61,
                    "power" => 26,
                    "volume_up" => 24,
                    "volume_down" => 25,
                    "apps" => 187,
                    _ => return Err(Error::new("unsupported_key", "Unknown Android key")),
                };
                self.key(key)?;
            }
            "text" => {
                require(a, &["text"])?;
                // Android's input-text protocol is ASCII-only. Clipboard paste retains Unicode.
                self.control.write_all(&clipboard_packet(0, s(a, "text")))?;
            }
            "rotate" => self.control.write_all(&[11])?,
            "pinch" => {
                require(a, &["x", "y", "scale"])?;
                // Two fingers either side of the centre, moved apart (scale > 1)
                // or together, as separate scrcpy pointers 1 and 2.
                let (cx, cy) = (number(a, "x"), number(a, "y"));
                let scale = number(a, "scale").clamp(0.05, 20.0);
                let duration = a["duration"].as_f64().unwrap_or(0.3).clamp(0.05, 5.0);
                let (from, to) = if scale >= 1.0 {
                    (0.08, (0.08 * scale).min(0.45))
                } else {
                    (0.3, (0.3 * scale).max(0.02))
                };
                let steps = (duration * 60.0).ceil().max(2.0) as u32;
                self.touch_pointer(1, cx - from, cy, 0)?;
                self.touch_pointer(2, cx + from, cy, 0)?;
                for i in 1..=steps {
                    let t = f64::from(i) / f64::from(steps);
                    let d = from + (to - from) * t;
                    thread::sleep(Duration::from_secs_f64(duration / f64::from(steps)));
                    self.touch_pointer(1, cx - d, cy, 2)?;
                    self.touch_pointer(2, cx + d, cy, 2)?;
                }
                self.touch_pointer(1, cx - to, cy, 1)?;
                self.touch_pointer(2, cx + to, cy, 1)?;
            }
            "gesture" => {
                // A timestamped trace replayed live, contact by contact in
                // time order: scrcpy has no atomic multi-event submission.
                let contacts = super::check_gesture(a)?;
                let mut events: Vec<(u64, u64, f64, f64, u8)> = Vec::new();
                for (id, trace) in contacts.iter().enumerate() {
                    let last = trace.len() - 1;
                    for (i, (x, y, t)) in trace.iter().enumerate() {
                        let phase = if i == 0 {
                            0
                        } else if i == last {
                            1
                        } else {
                            2
                        };
                        events.push((*t, id as u64 + 1, *x, *y, phase));
                    }
                }
                events.sort_by_key(|e| e.0);
                let started = Instant::now();
                for (t, id, x, y, phase) in events {
                    let due = started + Duration::from_millis(t);
                    let now = Instant::now();
                    if due > now {
                        thread::sleep(due - now);
                    }
                    self.touch_pointer(id, x, y, phase)?;
                }
                return Ok(
                    json!({"delivered":true,"mode":"live","contacts":contacts.len(),
                    "elapsed_ms":started.elapsed().as_millis() as u64}),
                );
            }
            _ => {
                return Err(Error::new(
                    "unsupported_input",
                    "This action is not supported by the Android runtime",
                ));
            }
        }
        Ok(json!({"delivered":true}))
    }
    fn capture(&mut self, target: &Path) -> Result {
        let start = now();
        screencap(&self.device, target)?;
        artifact(target, start)
    }
    fn hierarchy(&mut self) -> Result {
        devices::handle("android.hierarchy", &json!({"device":self.device}))
    }
    fn geometry(&mut self) -> Result {
        // scrcpy sends a new display header whenever the display turns, and
        // the video thread records it: no adb call is needed.
        let h = self.shared.lock().unwrap_or_else(|e| e.into_inner());
        let (width, height) = (n(&h.state, "width") as u32, n(&h.state, "height") as u32);
        drop(h);
        Ok(
            json!({"width":width,"height":height,"orientation":super::derived_orientation(width, height),
            "rotation":Value::Null,"source":"scrcpy display header","coordinate_space":super::coordinate_space()}),
        )
    }
    fn context(&mut self) -> Result {
        let app = match self.shell(&["dumpsys", "window"], 15) {
            Ok(dump) => {
                let window = crate::screen_export::parse_window(&dump);
                match window.package {
                    Some(package) => {
                        if self.launcher.is_none() {
                            self.launcher = Some(
                                self.shell(
                                    &[
                                        "cmd",
                                        "package",
                                        "resolve-activity",
                                        "--brief",
                                        "-a",
                                        "android.intent.action.MAIN",
                                        "-c",
                                        "android.intent.category.HOME",
                                    ],
                                    15,
                                )
                                .ok()
                                .and_then(|o| launcher_package(&o)),
                            );
                        }
                        let home = self
                            .launcher
                            .as_ref()
                            .and_then(|l| l.as_ref().map(|l| *l == package));
                        json!({"available":true,"bundle_id":package,"name":Value::Null,"activity":window.activity,
                            "home_screen":home,"rotation":window.rotation,"source":"dumpsys window"})
                    }
                    None => super::unavailable("dumpsys window named no focused app"),
                }
            }
            Err(error) => super::unavailable(&format!("dumpsys window failed: {}", error.message)),
        };
        let (keyboard, focus) = match self.shell(&["dumpsys", "input_method"], 15) {
            Ok(dump) => {
                let (shown, editor) = keyboard_state(&dump);
                let keyboard = match shown {
                    Some(visible) => {
                        json!({"available":true,"visible":visible,"source":"dumpsys input_method (mInputShown)"})
                    }
                    None => super::unavailable("dumpsys input_method reported no mInputShown"),
                };
                let focus = match (editor, shown) {
                    (Some(attached), _) => {
                        json!({"available":true,"focused":attached,"source":"dumpsys input_method (editor inputType)"})
                    }
                    (None, Some(true)) => {
                        json!({"available":true,"focused":true,"source":"dumpsys input_method (keyboard shown)"})
                    }
                    _ => super::unavailable("dumpsys input_method reported no attached editor"),
                };
                (keyboard, focus)
            }
            Err(error) => {
                let reason = format!("dumpsys input_method failed: {}", error.message);
                (super::unavailable(&reason), super::unavailable(&reason))
            }
        };
        Ok(json!({"app":app,"keyboard":keyboard,"focus":focus}))
    }
    fn capabilities(&self) -> Value {
        json!({"transport":"adb/scrcpy-4.1","evidence":"device","capture":true,"hierarchy":true,
            "live_touch":true,"atomic_trace":false,"max_contacts":10,"pinch":true,"fill":false,
            "text":"clipboard paste (UTF-8)","rotate":"toggle","exact_scroll":true,
            "keys":["home","back","escape","enter","backspace","delete","tab","up","down","left","right","power","volume_up","volume_down","apps"],
            "note":"Touch streams live over scrcpy; a gesture trace is replayed with host timing, not submitted atomically. Pinch and multi-contact use scrcpy pointer ids and are not yet hardware-qualified here."})
    }
}

/// The device's screen as a PNG at `target`, through `adb exec-out screencap`,
/// within 10 seconds and without a job.
pub fn screencap(device: &str, target: &Path) -> Result<()> {
    let parent = target.parent().ok_or_else(|| {
        Error::new(
            "invalid_path",
            "Screenshot target must have a parent directory",
        )
    })?;
    fs::create_dir_all(parent)?;
    let temp = tempfile::Builder::new()
        .suffix(".png")
        .tempfile_in(parent)?;
    let mut args = devices::adb(device)?;
    args.extend(argv(&["exec-out", "screencap", "-p"]));
    let mut command = Command::new(&args[0]);
    command
        .args(&args[1..])
        .envs(tc::environment()?)
        .stdin(Stdio::null())
        .stdout(temp.reopen()?)
        .stderr(Stdio::null())
        .process_group(0);
    tc::parent_bound(&mut command);
    let mut child = ManagedProcess(command.spawn()?);
    let completion = tc::CompletionWait::new(&child.0);
    let deadline = Instant::now() + Duration::from_secs(10);
    loop {
        if let Some(status) = child.0.try_wait()? {
            if !status.success() {
                return Err(Error::new("capture_failed", "ADB screenshot failed"));
            }
            break;
        }
        if Instant::now() > deadline {
            return Err(Error::new("capture_timeout", "ADB screenshot timed out"));
        }
        completion.pause(deadline, Duration::from_millis(20));
    }
    let bytes = fs::read(temp.path())?;
    publish_png(target, &bytes)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn clipboard_packets_carry_utf8_paste_and_their_sequence() {
        let packet = clipboard_packet(7, "Grüße 👋");
        assert_eq!(packet[0], 9);
        assert_eq!(u64::from_be_bytes(packet[1..9].try_into().unwrap()), 7);
        assert_eq!(packet[9], 1, "paste after setting the clipboard");
        let length = u32::from_be_bytes(packet[10..14].try_into().unwrap()) as usize;
        assert_eq!(length, "Grüße 👋".len());
        assert_eq!(std::str::from_utf8(&packet[14..]).unwrap(), "Grüße 👋");
    }

    #[test]
    fn the_keyboard_and_editor_are_read_from_dumpsys_input_method() {
        let dump = "  mCurFocusedWindow=Window{1 u0 com.example/com.example.Main}\n  mCurAttribute=android.view.inputmethod.EditorInfo@1 inputType=0x20001 imeOptions=0x6\n  mInputShown=true\n";
        assert_eq!(keyboard_state(dump), (Some(true), Some(true)));
        let hidden = "  mCurAttribute=EditorInfo inputType=0x0\n  mInputShown=false\n";
        assert_eq!(keyboard_state(hidden), (Some(false), Some(false)));
        assert_eq!(keyboard_state("nothing here"), (None, None));
        assert_eq!(
            launcher_package(
                "priority=-1000 preferredOrder=0 match=0x108000\ncom.google.android.apps.nexuslauncher/.NexusLauncherActivity\n"
            ),
            Some("com.google.android.apps.nexuslauncher".into())
        );
        assert_eq!(launcher_package("No activity found"), None);
    }

    #[test]
    fn only_the_matching_acknowledgement_completes_a_paste() {
        let mut stream: Vec<u8> = vec![0, 0, 0, 0, 2, b'h', b'i', 1];
        stream.extend(3u64.to_be_bytes());
        stream.push(1);
        stream.extend(5u64.to_be_bytes());
        assert!(await_clipboard_ack(&mut stream.as_slice(), 5).is_ok());
        let mut stream: Vec<u8> = vec![1];
        stream.extend(3u64.to_be_bytes());
        assert!(await_clipboard_ack(&mut stream.as_slice(), 5).is_err());
        assert!(await_clipboard_ack(&mut [7u8].as_slice(), 5).is_err());
    }
}
