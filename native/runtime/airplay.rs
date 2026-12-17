//! AirPlay screen mirroring from an iPhone over Wi-Fi. UxPlay receives the
//! mirror and hands its H.264 video, unchanged, to this session over a local
//! TCP socket; the desktop decodes it as it decodes the Simulator's stream.
#![cfg_attr(not(test), deny(clippy::unwrap_used))]
use super::*;
use std::io::Read;
use std::net::{Ipv4Addr, TcpListener};

/// The device name that asks runtime.start for the AirPlay receiver.
pub const DEVICE: &str = "airplay";
/// The name the iPhone lists under Screen Mirroring.
const RECEIVER: &str = "Tomacco";

fn err(message: impl Into<String>) -> Error {
    Error::new("airplay_runtime", message)
}
pub fn requested(a: &Value) -> bool {
    s(a, "platform") == "ios" && s(a, "remote").is_empty() && s(a, "device") == DEVICE
}
pub fn validate(_a: &Value) -> Result<()> {
    tc::find("uxplay")?;
    Ok(())
}

pub struct Airplay {
    _process: ManagedProcess,
    shared: Shared,
    control: Control,
}
/// The phone's pointer and keyboard over Bluetooth, apart from UxPlay.
struct Control {
    /// The Bluetooth pointer and keyboard that carry input, when BlueZ serves them.
    hid: Option<Box<dyn bluetooth::Link>>,
    /// Why BlueZ serves none.
    unavailable: String,
    /// Where the phone's pointer is, 0..1 of the picture.
    pointer: Option<Point>,
    /// When the last pointer report went out: every wait counts from it.
    sent: Option<Instant>,
    held: u8,
    /// When and where the held button went down.
    pressed: Option<(Instant, Point)>,
    /// Whether the held pointer has left the tap slop around that point.
    strayed: bool,
    /// The window's clock (ms) at the last point of the touch in progress.
    touch_t: Option<f64>,
    /// The picture's shape, for distances (see `scale`).
    scale: Point,
    /// The phone's subscriptions to the pointer when it last heard from us.
    subscriptions: u64,
}
// ---- Gesture tuning: every timing and distance of the pointer is here. ----
//
// The pointer is absolute (bluetooth::POINTER): it sits where the desktop's
// is, and iOS (AssistiveTouch) turns its button into a finger. What iOS does
// with it was measured by Jalrux's iphone-control on an iPhone 15 Pro with
// iOS 26.5.2 (MIT, https://github.com/Jalrux/iphone-control: hid.py for the
// Bluetooth pointer, geometry.py for what makes iOS read a swipe, a fling or
// a stop). The code below is Tomacco's own; the numbers and findings are
// cited where they are used.

/// A press lands where the pointer was before the report, so it rests at the
/// point this long first (hid.py SETTLE_MS: 50 ms was enough, 20 ms missed
/// one press in two).
const SETTLE: Duration = Duration::from_millis(60);
/// A tap's press to release (hid.py HOLD_MS). A click whose release is
/// already waiting when the press goes out is held this long too.
const HOLD: Duration = Duration::from_millis(50);
/// About one report per BLE connection event (hid.py PACE_MS); faster ones
/// queue up as lag.
const PACE: Duration = Duration::from_millis(8);
/// A scripted swipe moves the pointer this often (hid.py DRAG_STEP_MS).
const DRAG_STEP: Duration = Duration::from_millis(12);
/// The furthest a held pointer goes in one report, as a share of the
/// screen's longer side (see `reach`). A drag that jumps (the desktop sends
/// only its newest point while the link is busy, and a press first waits
/// SETTLE) is cut into steps of this size, so iOS sees a path and not a
/// finger that vanished here and appeared there. At PACE this is about 3
/// points per ms on a 852 point screen, the "brisk finger" geometry.py
/// replays the head of a swipe at (HEAD_SPEED 2.5 points per ms), and fast
/// enough that lifting at this speed flings.
const MAX_STEP: f64 = 0.03;
/// A finger that stood still this long before it lifts does not fling
/// (geometry.py REST_HOLD_MS, and the pause its scroll ends with). A release
/// follows the last move as long after it as it did on the desktop, up to
/// this; a longer rest changes nothing.
const REST: Duration = Duration::from_millis(120);
/// A press that stays within this of where it went down, as a share of the
/// screen's longer side, is a tap or a long press and gets HOLD (geometry.py
/// TAP_MAX_MOVE: 10 points, iOS's own touch slop).
const TAP_SLOP: f64 = 0.012;
/// A held tap keeps the time the mouse button was down, up to this, when the
/// press went out late: a long press must stay one.
const LONG_PRESS: Duration = Duration::from_millis(2000);
/// The longest scripted swipe, the hold before it and the rest after it, in
/// seconds. With SETTLE they stay well under the 25 s the runtime worker
/// waits for an input; the desktop, which gives up after 5 s
/// (nativeview.cpp m_inputTimeout), only sends the quarter-second back swipe.
const SWIPE_LIMIT: f64 = 5.0;
const SWIPE_HOLD_LIMIT: f64 = 1.0;
const SWIPE_REST_LIMIT: f64 = 1.0;
/// Back, as iOS apps take it: a swipe in from the left edge to 60 % of the
/// width in a quarter second, starting 1 to 2 points inside the edge where
/// WebDriverAgent's edge swipes start (geometry.py back_swipe).
const EDGE_INSET: f64 = 0.002;
const BACK_SWIPE_TO: f64 = 0.6;
const BACK_SWIPE: Duration = Duration::from_millis(250);
/// Home press to Home press that opens the App Switcher (hid.py HOME_TWICE_MS).
const HOME_TWICE: Duration = Duration::from_millis(120);
/// Consumer usages iOS acts on according to iphone-control (hid.py): Menu is
/// its Home button (AC Home, 0x223, does nothing), AC Search opens Spotlight,
/// and the Globe key held over C or N opens Control Center or Notification
/// Center. These are its findings and have not been tried from this receiver
/// yet; Home itself stays on Command-H, which has (see the "home" key).
const CONSUMER_HOME: u16 = 0x0040;
const CONSUMER_SEARCH: u16 = 0x0221;
const CONSUMER_GLOBE: u16 = 0x029D;

/// A point of the screen, 0..1 each way.
type Point = (f64, f64);
/// One pointer report, and how long after the report before it it goes out.
#[derive(Clone, Copy, Debug, PartialEq)]
struct Step {
    wait: Duration,
    at: Point,
    buttons: u8,
}
/// A coordinate from a request as a share of the screen.
fn unit(v: f64) -> f64 {
    if v.is_finite() {
        v.clamp(0.0, 1.0)
    } else {
        0.0
    }
}
/// How much of the screen's longer side each axis is, from the picture's
/// size: a portrait phone of 1179 x 2556 gives (0.46, 1). Points are shares
/// of the picture each way, but a finger's distance is the same in both, so
/// distances are measured through this. Without a size the screen is square.
fn scale(width: f64, height: f64) -> Point {
    let longer = width.max(height);
    if width >= 1.0 && height >= 1.0 && longer.is_finite() {
        (width / longer, height / longer)
    } else {
        (1.0, 1.0)
    }
}
/// How far apart two points are on a screen of `scale`, as the larger of the
/// two axes and a share of its longer side.
fn reach(a: Point, b: Point, scale: Point) -> f64 {
    ((a.0 - b.0).abs() * scale.0).max((a.1 - b.1).abs() * scale.1)
}
/// Presses at `at`: lifts a button still held where it is, moves there, lets
/// the pointer rest and presses at the same point, since a press lands where
/// the pointer was before its report (hid.py `_press`).
fn press_plan(pointer: Option<Point>, held: bool, at: Point) -> Vec<Step> {
    let mut steps = Vec::new();
    if let (true, Some(from)) = (held, pointer) {
        steps.push(Step {
            wait: PACE,
            at: from,
            buttons: 0,
        });
    }
    if pointer != Some(at) {
        steps.push(Step {
            wait: PACE,
            at,
            buttons: 0,
        });
    }
    steps.push(Step {
        wait: SETTLE,
        at,
        buttons: 1,
    });
    steps
}
/// The held pointer's way from `from` to `to` in `count` even steps, `pace`
/// apart; the last one is exactly `to`.
fn line(from: Point, to: Point, count: u32, pace: Duration) -> Vec<Step> {
    (1..=count)
        .map(|i| {
            let f = f64::from(i) / f64::from(count);
            let at = if i == count {
                to
            } else {
                (from.0 + (to.0 - from.0) * f, from.1 + (to.1 - from.1) * f)
            };
            Step {
                wait: pace,
                at,
                buttons: 1,
            }
        })
        .collect()
}
/// How many reports a held move of this length takes at MAX_STEP each.
fn strides(from: Point, to: Point, scale: Point) -> u32 {
    (reach(from, to, scale) / MAX_STEP).ceil() as u32
}
/// A live drag's next point: the held pointer goes there in steps no longer
/// than MAX_STEP, one per PACE. Nothing when it is there already, as iOS
/// drops a repeated report and a nudged one would only jitter.
fn glide(from: Point, to: Point, scale: Point) -> Vec<Step> {
    line(from, to, strides(from, to, scale), PACE)
}
/// Lifts the held pointer at `to`. A release report that also moved the
/// pointer would lift where it was before (hid.py `release`), losing the end
/// of a drag, so the pointer goes there held first and lifts at that same
/// point. `still` is how long the desktop's pointer had not moved when its
/// button came up; the release follows the last report by as much, up to
/// REST: lifted right after a move the finger flings, after a rest it stops
/// (geometry.py: iOS decides fling or not, next page or not, from the speed
/// over the last touches before the lift). `tap` says the pointer stayed
/// within TAP_SLOP, and `pressed_for` how long before the last report the
/// press went out: a tap is held HOLD at least, and as long as the button
/// was, so a quick click is no 8 ms press and a long press stays long.
fn lift_plan(
    from: Point,
    to: Point,
    scale: Point,
    tap: bool,
    pressed_for: Duration,
    still: Option<Duration>,
) -> Vec<Step> {
    let mut steps = glide(from, to, scale);
    let moving = !steps.is_empty();
    let pressed_for = pressed_for + PACE * steps.len() as u32;
    let (least, most) = if tap {
        (HOLD.saturating_sub(pressed_for), LONG_PRESS)
    } else {
        (PACE, REST)
    };
    let rest = if moving {
        PACE
    } else {
        still.unwrap_or(PACE).min(most)
    };
    steps.push(Step {
        wait: rest.max(least).max(PACE),
        at: to,
        buttons: 0,
    });
    steps
}
/// A scripted swipe after its press at `from`: `hold` still (a long press
/// before a drag), then to `to` in `duration` along a straight line at an
/// even speed, as XCTest and WebDriverAgent synthesize theirs, `rest` still,
/// and the lift there. A `rest` of REST or more ends without a fling, none
/// lifts at the swipe's speed. A swipe too fast for MAX_STEP takes longer
/// instead of jumping.
fn swipe_plan(
    from: Point,
    to: Point,
    scale: Point,
    duration: Duration,
    hold: Duration,
    rest: Duration,
) -> Vec<Step> {
    let timed = (duration.as_secs_f64() / DRAG_STEP.as_secs_f64()).round() as u32;
    let count = timed.max(strides(from, to, scale)).max(1);
    let mut steps = line(from, to, count, (duration / count).max(PACE));
    steps[0].wait = steps[0].wait.max(hold);
    steps.push(Step {
        wait: rest.max(PACE),
        at: to,
        buttons: 0,
    });
    steps
}

/// Decoded audio that may wait for UxPlay's audio sink, at most.
const AUDIO_BACKLOG_MS: u64 = 100;
/// Before UxPlay's audio sink, a queue that drops its oldest audio beyond
/// AUDIO_BACKLOG_MS. With -vsync no the sink plays unsynchronised
/// (sync=false, no timestamps) and never skips: audio that arrives late in a
/// burst, after a Wi-Fi stall or UxPlay's wait for a resent packet, was
/// played in full afterwards and its delay stayed for the rest of the mirror.
/// Ordinary jitter below the bound loses nothing, and the sink's own buffer
/// is unchanged (tests/airplay_audio_backlog_integration.py).
const AUDIO_QUEUE: &str =
    "queue max-size-buffers=0 max-size-bytes=0 max-size-time=100000000 leaky=downstream";

/// A new four-digit AirPlay PIN for one receiver session: the iPhone asks for
/// it before it may mirror, so a stranger on the same network cannot put a
/// picture in front of an agent that reads the screen. The desktop shows it.
fn new_pin() -> Result<String> {
    let mut bytes = [0u8; 4];
    fs::File::open("/dev/urandom")?.read_exact(&mut bytes)?;
    Ok(pin_from(u32::from_le_bytes(bytes)))
}
/// 1000 to 9999: UxPlay takes four digits, and one without a leading zero
/// reads the same everywhere it is shown.
fn pin_from(random: u32) -> String {
    (1000 + random % 9000).to_string()
}
/// What runtime.list and runtime.state give an agent: the session without
/// its AirPlay PIN, which is for the person at the desktop to type.
pub fn without_pin(value: &mut Value) {
    match value {
        Value::Object(fields) => {
            fields.remove("pin");
        }
        Value::Array(items) => items.iter_mut().for_each(without_pin),
        _ => {}
    }
}

/// UxPlay's options after its path.
fn uxplay_options(fps: u64, pipeline: &str, audio_sink: Option<&str>, pin: &str) -> Vec<String> {
    let fps = fps.to_string();
    let mut options = argv(&[
        "-n",
        RECEIVER,
        "-nh",
        // An iPhone must enter this PIN before it mirrors. Without -reg UxPlay
        // remembers no client, and without -key its identity is new each
        // start: every session asks again, with its own PIN.
        "-pin",
        pin,
        // The fixed ports a firewall rule can name: TCP 7000-7001, 7100, UDP 6000-6001, 7011.
        "-p",
        // With -vrtp UxPlay timestamps no video either way (video_renderer.c
        // sets sync only for its own sinks), so this decides audio alone: it
        // plays as it arrives instead of on the phone's clock.
        "-vsync",
        "no",
        "-fps",
        &fps,
        // An iPhone Air's own panel; the phone fits its picture into this size.
        "-s",
        "1260x2736@60",
        // The phone's own reports of the frame rate it sends, in the log.
        "-FPSdata",
    ]);
    if let Some(sink) = audio_sink {
        options.extend(argv(&["-as", sink]));
    }
    options.extend(argv(&["-vrtp", pipeline]));
    options
}
/// The startup file UxPlay reads itself: $UXPLAYRC, ~/.uxplayrc or ~/.config/uxplayrc.
fn uxplay_config() -> Option<String> {
    let home = std::env::var_os("HOME").map(PathBuf::from);
    std::env::var_os("UXPLAYRC")
        .map(PathBuf::from)
        .into_iter()
        .chain(
            home.iter()
                .flat_map(|h| [h.join(".uxplayrc"), h.join(".config/uxplayrc")]),
        )
        .find(|path| path.exists())
        .and_then(|path| fs::read_to_string(path).ok())
}
/// UxPlay's -as: its default sink behind AUDIO_QUEUE, unless the person's
/// UxPlay startup file chooses the sink, which then stays as they set it.
fn audio_sink(config: Option<&str>) -> Option<String> {
    let chosen = config.is_some_and(|text| {
        text.lines().any(|line| {
            !line.starts_with('#') && matches!(line.split_whitespace().next(), Some("as" | "-as"))
        })
    });
    (!chosen).then(|| format!("{AUDIO_QUEUE} ! autoaudiosink"))
}

pub fn connect(a: &Value, shared: Shared, dir: &Path) -> Result<Airplay> {
    validate(a)?;
    let listener = TcpListener::bind((Ipv4Addr::LOCALHOST, 0))?;
    let port = listener.local_addr()?.port();
    let fps = n(a, "fps").clamp(1, 60);
    // -vrtp replaces UxPlay's own decoder and window: the mirror's H.264 goes
    // to this session as an Annex-B byte stream, with SPS/PPS before each IDR.
    let pipeline = format!(
        "config-interval=1 ! rtph264depay ! h264parse config-interval=-1 ! video/x-h264,stream-format=byte-stream ! tcpclientsink host=127.0.0.1 port={port}"
    );
    let log = dir.join("uxplay.log");
    let audio = audio_sink(uxplay_config().as_deref());
    // UxPlay buffers its log when it is not a terminal; line buffering lets the
    // session read who connected while the mirror runs.
    let mut command = argv(&[&tc::find("stdbuf")?, "-oL", "-eL", &tc::find("uxplay")?]);
    let pin = new_pin()?;
    command.extend(uxplay_options(fps, &pipeline, audio.as_deref(), &pin));
    let process = spawn(&command, &log)?;
    // audio_backlog_ms is null when the person's UxPlay startup file picks the sink.
    shared.lock().unwrap_or_else(|e| e.into_inner()).update(json!({"name":"iPhone (AirPlay)","transport":"wifi/airplay","codec":"h264","receiver":RECEIVER,"mirroring":false,"mac_required":false,
        "pin":pin,"audio_backlog_ms":audio.as_ref().map(|_| AUDIO_BACKLOG_MS)}))?;
    // The session ends when UxPlay does, with its own reason, such as ports
    // another receiver holds.
    let pid = process.0.id();
    let watched = shared.clone();
    // Whether a phone mirrors here: each mirror that starts opens Bluetooth
    // pairing for a short window (bluetooth::PAIRING_WINDOW), not for as long
    // as it mirrors.
    let pairing = Arc::new(AtomicBool::new(false));
    let mirror_pairing = pairing.clone();
    let reason_log = log.clone();
    thread::spawn(move || {
        // UxPlay's video pipeline connects when it starts, before any phone
        // does: who mirrors is known only once its log names the phone.
        let mut seen = String::new();
        let mut mirrored = false;
        while Path::new(&format!("/proc/{pid}")).exists()
            && !fs::read_to_string(format!("/proc/{pid}/stat"))
                .unwrap_or_default()
                .contains(") Z ")
        {
            if watched
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .stopped
                .load(Ordering::Relaxed)
            {
                return;
            }
            let text = fs::read_to_string(&reason_log).unwrap_or_default();
            let latest = text
                .lines()
                .rev()
                .find(|l| l.contains("connection request from "))
                .unwrap_or("")
                .to_owned();
            if latest != seen {
                seen = latest;
                let _ = watched
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .update(identify(&reason_log));
            }
            // UxPlay keeps its video pipeline, and so this socket, open when the
            // phone stops mirroring: only its log tells.
            let now = mirroring(&text);
            if now != mirrored {
                mirrored = now;
                let mut hub = watched.lock().unwrap_or_else(|e| e.into_inner());
                let _ = hub.update(json!({"mirroring":now}));
                mirror_pairing.store(now, Ordering::Relaxed);
                // A mirror that starts with no window showing this session opens
                // the floating device window, as on a Mac.
                if now && hub.viewers() == 0 {
                    open_window(s(&hub.state, "session"));
                }
            }
            thread::sleep(Duration::from_millis(500));
        }
        let mut hub = watched.lock().unwrap_or_else(|e| e.into_inner());
        // A requested stop kills the owned process too. Do not race that
        // normal shutdown into a failed session using an older warning line.
        if !hub.stopped.load(Ordering::Relaxed) {
            let _ = hub.update(json!({"mirroring":false,"error":exit_reason(&reason_log)}));
            hub.stopped.store(true, Ordering::Relaxed);
        }
    });
    let hub = shared.clone();
    thread::spawn(move || {
        // UxPlay's pipeline connects once and stays through mirroring runs;
        // should it reconnect, the stream starts again with parameter sets.
        for stream in listener.incoming() {
            if hub
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .stopped
                .load(Ordering::Relaxed)
            {
                break;
            }
            let Ok(mut stream) = stream else { continue };
            // Any account on this computer can reach a loopback port; only
            // this user's UxPlay may put a picture into the session.
            if !from_this_user(&stream) {
                continue;
            }
            let mut units = Units::default();
            let mut buffer = vec![0; 256 * 1024];
            loop {
                match stream.read(&mut buffer) {
                    Ok(0) | Err(_) => break,
                    Ok(read) => {
                        for unit in units.push(&buffer[..read]) {
                            let (config, key) = flags(&unit);
                            hub.lock()
                                .unwrap_or_else(|e| e.into_inner())
                                .video(unit, config, key);
                        }
                    }
                }
            }
        }
    });
    // Input goes over Bluetooth; without it the mirror still shows.
    let control = match bluetooth::Hid::start(pairing, dir.join("bluetooth.log")) {
        Ok(hid) => {
            shared
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .update(json!({"bluetooth":{"status":"advertising","name":bluetooth::NAME}}))?;
            Control::new(Some(Box::new(hid)), String::new())
        }
        Err(e) => {
            shared
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .update(json!({"bluetooth":{"status":"unavailable","error":e.message}}))?;
            Control::new(None, e.message)
        }
    };
    Ok(Airplay {
        _process: process,
        shared,
        control,
    })
}

/// Whether the other end of a loopback TCP connection belongs to this user,
/// as /proc/net/tcp says: the socket whose local address is the peer's and
/// whose remote address is ours. Unknown is no.
fn from_this_user(stream: &std::net::TcpStream) -> bool {
    let (Ok(peer), Ok(local)) = (stream.peer_addr(), stream.local_addr()) else {
        return false;
    };
    let table = fs::read_to_string("/proc/net/tcp").unwrap_or_default();
    // SAFETY: `getuid` has no preconditions and always succeeds.
    let uid = unsafe { libc::getuid() };
    socket_owner(&table, peer, local) == Some(uid)
}
/// The uid of the IPv4 socket bound to `at` and connected to `to` in a
/// /proc/net/tcp table.
fn socket_owner(table: &str, at: std::net::SocketAddr, to: std::net::SocketAddr) -> Option<u32> {
    let hex = |address: std::net::SocketAddr| match address {
        std::net::SocketAddr::V4(v4) => Some(format!(
            "{:08X}:{:04X}",
            u32::from_le_bytes(v4.ip().octets()),
            v4.port()
        )),
        std::net::SocketAddr::V6(_) => None,
    };
    let (at, to) = (hex(at)?, hex(to)?);
    table.lines().skip(1).find_map(|line| {
        let fields: Vec<&str> = line.split_whitespace().collect();
        (fields.len() > 7 && fields[1] == at && fields[2] == to)
            .then(|| fields[7].parse().ok())
            .flatten()
    })
}

/// What UxPlay's log says about the phone that connected: its name and its
/// hardware identifier, which picks the model's frame.
fn identify(log: &Path) -> Value {
    let text = fs::read_to_string(log).unwrap_or_default();
    // Another phone after this one must not keep this one's frame.
    let mut found = json!({"name":"iPhone (AirPlay)","client":null,"product_type":null,"profile_id":null,"profile_source":null});
    let line = text
        .lines()
        .rev()
        .find(|l| l.contains("connection request from "));
    if let Some(line) = line {
        let rest = line.split("connection request from ").nth(1).unwrap_or("");
        if let (Some(open), Some(close)) = (rest.rfind(" ("), rest.rfind(')')) {
            if open < close {
                let product = &rest[open + 2..close];
                found["client"] = json!(rest[..open].trim());
                if iphone::valid_product_type(product) {
                    found["product_type"] = json!(product);
                    if let Some(profile) = iphone::profile_for(&crate::catalog::builtin(), product)
                    {
                        found["name"] = json!(format!("{} (AirPlay)", s(&profile, "name")));
                        found["profile_id"] = profile["id"].clone();
                        found["profile_source"] = json!("product-type");
                    }
                }
            }
        }
    }
    found
}

/// Opens the desktop's floating device window on this session, apart from
/// the session: closing the window leaves the receiver running.
fn open_window(session: &str) {
    use std::os::unix::process::CommandExt;
    if session.len() != 32 || !session.bytes().all(|c| c.is_ascii_hexdigit()) {
        return;
    }
    // A desktop that already runs takes the request: it shows the session in
    // its floating window. A second desktop would only find it and quit.
    if crate::preview::call(
        "configure",
        json!({"native":{"session":session,"mirror":true}}),
        "main",
        3,
    )
    .is_ok()
    {
        return;
    }
    let Ok(own) = crate::core::own_executable() else {
        return;
    };
    let desktop = own.with_file_name("tomacco");
    if !desktop.is_file() {
        return;
    }
    let mut command = std::process::Command::new(desktop);
    command
        .args([
            "--workspace",
            "runtime",
            "--device-only",
            "--session",
            session,
        ])
        .stdin(std::process::Stdio::null())
        .stdout(std::process::Stdio::null())
        .stderr(std::process::Stdio::null());
    // SAFETY: `pre_exec` invokes only async-signal-safe `libc::setsid`.
    unsafe {
        command.pre_exec(|| {
            libc::setsid();
            Ok(())
        });
    }
    if let Ok(mut child) = command.spawn() {
        thread::spawn(move || {
            let _ = child.wait();
        });
    }
}
/// Whether a phone mirrors now: the last start or stop UxPlay logged.
fn mirroring(log: &str) -> bool {
    log.lines()
        .rev()
        .find_map(|line| {
            if line.contains("raop_rtp_mirror starting mirroring") {
                Some(true)
            } else if line.contains("raop_rtp_mirror->running is no longer true")
                || line.contains("lost connection with client")
                || line.starts_with("Initialized server socket(s)")
            {
                Some(false)
            } else {
                None
            }
        })
        .unwrap_or(false)
}
/// Why UxPlay ended, from its last error line.
fn exit_reason(log: &Path) -> String {
    let text = fs::read_to_string(log).unwrap_or_default();
    match text.lines().rev().find(|l| l.contains("ERROR") || l.contains("GStreamer error")) {
        Some(line) if line.contains("socket 98") => {
            "The AirPlay ports are in use: another AirPlay receiver, such as UxPlay, is running"
                .into()
        }
        Some(line) if line.contains("feedback request") || line.contains("lost connection with client") =>
            "The iPhone stopped responding over Wi-Fi. Restart AirPlay, then select Tomacco again in Screen Mirroring.".into(),
        Some(line) => format!(
            "UxPlay stopped: {}",
            line.trim_start_matches(['*', ' ']).trim()
        ),
        None => "UxPlay stopped".into(),
    }
}

/// Cuts an Annex-B byte stream into NAL units, each with its start code.
#[derive(Default)]
struct Units {
    buffer: Vec<u8>,
}
impl Units {
    fn push(&mut self, data: &[u8]) -> Vec<Vec<u8>> {
        if self.buffer.len() + data.len() > 16 * 1024 * 1024 {
            // A unit this large is not video; start again at the next start code.
            self.buffer.clear();
        }
        self.buffer.extend_from_slice(data);
        let mut starts = Vec::new();
        let mut i = 0;
        while i + 3 <= self.buffer.len() {
            if self.buffer[i..i + 3] == [0, 0, 1] {
                starts.push(if i > 0 && self.buffer[i - 1] == 0 {
                    i - 1
                } else {
                    i
                });
                i += 3;
            } else {
                i += 1;
            }
        }
        let mut units = Vec::new();
        for pair in starts.windows(2) {
            units.push(self.buffer[pair[0]..pair[1]].to_vec());
        }
        match starts.last() {
            Some(&last) => {
                self.buffer.drain(..last);
            }
            None if self.buffer.len() > 3 => {
                let keep = self.buffer.len() - 3;
                self.buffer.drain(..keep);
            }
            None => (),
        }
        units
    }
}
/// Whether a unit is a parameter set (SPS or PPS) and whether it is an IDR picture.
fn flags(unit: &[u8]) -> (bool, bool) {
    let header = if unit.starts_with(&[0, 0, 0, 1]) {
        4
    } else {
        3
    };
    match unit.get(header).map(|b| b & 31) {
        Some(7 | 8) => (true, false),
        // An IDR picture can contain several type-5 slices. Only its first
        // slice starts a new GOP; clearing on every slice loses most of the
        // picture for a window that joins later. first_mb_in_slice is ue(v):
        // its value is zero exactly when its first bit is one.
        Some(5) => (false, unit.get(header + 1).is_some_and(|b| b & 0x80 != 0)),
        _ => (false, false),
    }
}

const NOT_PAIRED: &str = "Within two minutes after the iPhone starts to mirror to Tomacco, pair it under Settings > Bluetooth (to pair later, stop Screen Mirroring and choose Tomacco again), and turn on Settings > Accessibility > Touch > AssistiveTouch";

impl Control {
    fn new(hid: Option<Box<dyn bluetooth::Link>>, unavailable: String) -> Control {
        Control {
            hid,
            unavailable,
            pointer: None,
            sent: None,
            held: 0,
            pressed: None,
            strayed: false,
            touch_t: None,
            scale: (1.0, 1.0),
            subscriptions: 0,
        }
    }
    fn listening(&self) -> bool {
        self.hid.as_ref().is_some_and(|hid| hid.listening())
    }
    /// The phone stopped listening or listens anew, as after a Bluetooth
    /// reconnect: it let go of any button it held, and where its pointer is
    /// now is unknown. A button kept held here would turn every later plain
    /// move into a drag.
    fn forget(&mut self) {
        self.held = 0;
        self.pointer = None;
        self.pressed = None;
        self.strayed = false;
        self.touch_t = None;
    }
    /// Sends `steps`, each its wait after the report before it and never
    /// sooner than PACE, and keeps track of the pointer and its button.
    fn play(&mut self, steps: &[Step]) -> Result<bool> {
        let mut ok = true;
        for step in steps {
            let wait = step.wait.max(PACE);
            if let Some(gap) = self.sent.map(|t| t.elapsed()).filter(|e| *e < wait) {
                thread::sleep(wait - gap);
            }
            let hid = self.hid.as_mut().ok_or_else(|| {
                Error::new("airplay_runtime", "Bluetooth HID pointer not attached")
            })?;
            ok &= hid.point(step.at.0, step.at.1, step.buttons)?;
            let now = Instant::now();
            self.sent = Some(now);
            self.pointer = Some(step.at);
            if step.buttons == 0 {
                self.pressed = None;
            } else if self.held == 0 {
                self.pressed = Some((now, step.at));
                self.strayed = false;
            } else if self
                .pressed
                .is_some_and(|(_, origin)| reach(origin, step.at, self.scale) > TAP_SLOP)
            {
                self.strayed = true;
            }
            self.held = step.buttons;
        }
        Ok(ok)
    }
    /// Lifts the held pointer at `at`; `still` is how long the desktop's
    /// pointer had rested there (see `lift_plan`).
    fn lift(&mut self, at: Point, still: Option<Duration>) -> Result<bool> {
        let pressed_for = match (self.pressed, self.sent) {
            (Some((pressed, _)), Some(sent)) => sent.saturating_duration_since(pressed),
            _ => Duration::ZERO,
        };
        let from = self.pointer.unwrap_or(at);
        let tap = !self.strayed
            && self
                .pressed
                .is_none_or(|(_, origin)| reach(origin, at, self.scale) <= TAP_SLOP);
        self.touch_t = None;
        self.play(&lift_plan(from, at, self.scale, tap, pressed_for, still))
    }
    /// A whole swipe in one request: pressed at `from`, then `swipe_plan`.
    fn swipe(
        &mut self,
        from: Point,
        to: Point,
        duration: Duration,
        hold: Duration,
        rest: Duration,
    ) -> Result<bool> {
        let mut steps = press_plan(self.pointer, self.held != 0, from);
        steps.extend(swipe_plan(from, to, self.scale, duration, hold, rest));
        self.play(&steps)
    }
    fn input(&mut self, a: &Value) -> Result {
        let action = s(a, "action");
        let listening = self.listening();
        // Pointer moves without a button reach nobody before pairing; that is
        // no error, or every mouse move over the window would report it.
        if !listening {
            self.forget();
            if action == "touch" && ["hover", "move", "cancel"].contains(&s(a, "phase")) {
                return Ok(json!({"delivered":false}));
            }
            if self.hid.is_none() {
                return Err(err(format!(
                    "Control needs Bluetooth: {}",
                    self.unavailable
                )));
            }
            return Err(Error::new("bluetooth_not_paired", NOT_PAIRED));
        }
        let subscriptions = self
            .hid
            .as_ref()
            .map(|h| h.subscriptions())
            .unwrap_or_default();
        if subscriptions != self.subscriptions {
            self.subscriptions = subscriptions;
            self.forget();
        }
        // The desktop sends the picture's size with every pointer request.
        if a["width"].is_number() && a["height"].is_number() {
            self.scale = scale(number(a, "width"), number(a, "height"));
        }
        let delivered = match action {
            // The desktop's mouse, live: a press, the points of a drag and
            // the release, each as it happens. "t" is the desktop's clock in
            // ms when the mouse did it, which a request that had to wait
            // behind another one no longer tells by when it arrives.
            "touch" => {
                let at = (unit(number(a, "x")), unit(number(a, "y")));
                let t = a["t"].as_f64().filter(|t| t.is_finite());
                // How long the desktop's pointer had stood still at this point.
                let still = match (t, self.touch_t) {
                    (Some(now), Some(before)) if now >= before => {
                        Some(Duration::from_secs_f64(((now - before) / 1000.0).min(60.0)))
                    }
                    _ => None,
                };
                let held = self.held != 0;
                match s(a, "phase") {
                    "down" => {
                        self.touch_t = t;
                        self.play(&press_plan(self.pointer, held, at))?
                    }
                    "up" if held => self.lift(at, still)?,
                    // The pointer left the window: a held button lets go where
                    // the pointer is, without moving it on.
                    "cancel" if held => {
                        let here = self.pointer.unwrap_or(at);
                        self.lift(here, still)?
                    }
                    "cancel" => true,
                    // A pointer without a button presses nothing: it never
                    // carries one, and does not move a finger that is down.
                    "hover" if held => false,
                    // A drag: the held pointer follows in bounded steps.
                    "move" if held => {
                        self.touch_t = t;
                        self.play(&glide(self.pointer.unwrap_or(at), at, self.scale))?
                    }
                    // Plain moves come with every mouse move over the picture;
                    // play() paces them, and the desktop keeps only the
                    // newest one waiting, so the last position always lands.
                    _ => self.play(&[Step {
                        wait: PACE,
                        at,
                        buttons: 0,
                    }])?,
                }
            }
            "tap" => {
                let at = (unit(number(a, "x")), unit(number(a, "y")));
                let mut steps = press_plan(self.pointer, self.held != 0, at);
                steps.push(Step {
                    wait: HOLD,
                    at,
                    buttons: 0,
                });
                self.play(&steps)?
            }
            // A whole swipe in one request: from (x, y) to (x2, y2) in
            // `duration` seconds, after `hold` seconds still (a long press
            // before a drag) and with `rest` seconds still before the lift
            // (no fling).
            "swipe" => {
                let from = (unit(number(a, "x")), unit(number(a, "y")));
                let to = (unit(number(a, "x2")), unit(number(a, "y2")));
                let seconds = |key: &str, least: f64, most: f64| {
                    let asked = number(a, key);
                    Duration::from_secs_f64(if asked.is_finite() {
                        asked.clamp(least, most)
                    } else {
                        least
                    })
                };
                self.swipe(
                    from,
                    to,
                    seconds("duration", 0.05, SWIPE_LIMIT),
                    seconds("hold", 0.0, SWIPE_HOLD_LIMIT),
                    seconds("rest", 0.0, SWIPE_REST_LIMIT),
                )?
            }
            // Back is a gesture on an iPhone, not a key: the swipe in from
            // the left edge that iOS apps go back with.
            "key" if s(a, "key") == "back" => self.swipe(
                (EDGE_INSET, 0.5),
                (BACK_SWIPE_TO, 0.5),
                BACK_SWIPE,
                Duration::ZERO,
                Duration::ZERO,
            )?,
            "key" => {
                let hid = self
                    .hid
                    .as_mut()
                    .ok_or_else(|| Error::new("airplay_runtime", "Bluetooth HID not attached"))?;
                match s(a, "key") {
                    // iOS goes home on Command-H from a hardware keyboard, as
                    // tried from this receiver. The consumer Home key it
                    // ignored here was presumably AC Home (0x223), which
                    // iphone-control found dead too; the App Switcher below
                    // uses Menu (0x40), which it found to work.
                    "home" => hid.keys(0x08, 0x0B)?,
                    // The system gestures as keys, which do not depend on a
                    // drag starting on the right few points of an edge
                    // (measured by iphone-control, see the constants above).
                    "app_switcher" => {
                        let first = hid.consumer(CONSUMER_HOME)?;
                        thread::sleep(HOME_TWICE);
                        first && hid.consumer(CONSUMER_HOME)?
                    }
                    "control_center" => hid.chord(CONSUMER_GLOBE, 0x06)?,
                    "notifications" => hid.chord(CONSUMER_GLOBE, 0x11)?,
                    "spotlight" => hid.consumer(CONSUMER_SEARCH)?,
                    "volume_up" => hid.consumer(0x00E9)?,
                    "volume_down" => hid.consumer(0x00EA)?,
                    "enter" => hid.keys(0, 0x28)?,
                    "escape" => hid.keys(0, 0x29)?,
                    "backspace" => hid.keys(0, 0x2A)?,
                    "tab" => hid.keys(0, 0x2B)?,
                    "delete" => hid.keys(0, 0x4C)?,
                    "right" => hid.keys(0, 0x4F)?,
                    "left" => hid.keys(0, 0x50)?,
                    "down" => hid.keys(0, 0x51)?,
                    "up" => hid.keys(0, 0x52)?,
                    other => return Err(err(format!("The Bluetooth keyboard has no {other} key"))),
                }
            }
            // A physical key from the desktop: its Linux evdev code and the
            // held modifiers as the HID modifier byte (bit 0 left Ctrl to
            // bit 7 right GUI). The phone's own keyboard layout picks the
            // character, so a German board types z, y and umlauts when the
            // phone's hardware-keyboard layout is German too.
            "scancode" => {
                let hid = self
                    .hid
                    .as_mut()
                    .ok_or_else(|| Error::new("airplay_runtime", "Bluetooth HID not attached"))?;
                let modifiers = (a["modifiers"].as_u64().unwrap_or(0) & 0xFF) as u8;
                let usage = a["code"]
                    .as_u64()
                    .and_then(|code| u16::try_from(code).ok())
                    .and_then(bluetooth::evdev_usage);
                match usage {
                    // A modifier on its own goes as its modifier bit.
                    Some(usage @ 0xE0..=0xE7) => hid.keys(modifiers | 1 << (usage - 0xE0), 0)?,
                    Some(usage) => hid.keys(modifiers, usage)?,
                    // Keys the keyboard does not have, such as media keys:
                    // not worth an error for every press.
                    None => return Ok(json!({"delivered":false,"skipped_keys":1})),
                }
            }
            // fill taps the field first elsewhere; here the field the pointer
            // last pressed has the focus, so it types like text. Characters
            // go as US keys; the desktop sends typed keys as "scancode".
            "text" | "fill" => {
                let hid = self
                    .hid
                    .as_mut()
                    .ok_or_else(|| Error::new("airplay_runtime", "Bluetooth HID not attached"))?;
                let mut skipped = 0;
                let mut ok = true;
                for c in s(a, "text").chars() {
                    match bluetooth::usage(c) {
                        Some((key, shift)) => ok &= hid.keys(if shift { 0x02 } else { 0 }, key)?,
                        None => skipped += 1,
                    }
                }
                if skipped > 0 {
                    return Ok(json!({"delivered":ok,"skipped_characters":skipped}));
                }
                ok
            }
            other => {
                return Err(err(format!("AirPlay control has no {other} input")));
            }
        };
        Ok(json!({"delivered":delivered}))
    }
}

impl Airplay {
    fn note(&self, hid_listening: bool) {
        let mut hub = self.shared.lock().unwrap_or_else(|e| e.into_inner());
        if hub.state["bluetooth"]["listening"].as_bool() != Some(hid_listening) {
            let _ = hub.update(json!({"bluetooth":{"status":if hid_listening{"connected"}else{"advertising"},"name":bluetooth::NAME,"listening":hid_listening}}));
        }
    }
}

/// What AirPlay input can do: everything goes over the Bluetooth pointer and
/// keyboard, so without one BlueZ serves there is no input at all.
fn capabilities(bluetooth: bool) -> Value {
    let mut c = json!({"transport":"wifi/airplay","evidence":"device","capture":false,"hierarchy":false,
        "live_touch":true,"atomic_trace":false,"max_contacts":1,"pinch":false,"fill":"types into the focused field",
        "text":"US-layout keys","scancode":"Linux evdev key codes, typed through the phone's own hardware-keyboard layout",
        "rotate":false,"exact_scroll":"pointer drag",
        "keys":["home","back","app_switcher","control_center","notifications","spotlight","volume_up","volume_down","enter","escape","backspace","tab","delete","right","left","down","up"],
        "note":"A Bluetooth pointer with AssistiveTouch: one contact, live, once the phone is paired and listens (runtime.state bluetooth.listening). back is a swipe in from the left edge. app_switcher, control_center, notifications and spotlight are the consumer keys Jalrux's iphone-control found iOS to act on; they have not been tried from this receiver yet. Screenshots come from the desktop window, not this session; runtime.observe and screen.* on this session answer an error."});
    if !bluetooth {
        for key in ["live_touch", "fill", "text", "scancode", "exact_scroll"] {
            c[key] = json!(false);
        }
        c["max_contacts"] = json!(0);
        c["keys"] = json!([]);
        c["note"] = json!(
            "No input: AirPlay carries none, and Bluetooth is unavailable for this session (runtime.state bluetooth.error). Screenshots come from the desktop window, not this session; runtime.observe and screen.* on this session answer an error."
        );
    }
    c
}

impl Device for Airplay {
    fn input(&mut self, a: &Value) -> Result {
        if self.control.hid.is_some() {
            self.note(self.control.listening());
        }
        self.control.input(a)
    }
    fn capture(&mut self, _path: &Path) -> Result {
        Err(err("Capture the AirPlay mirror from the desktop window"))
    }
    fn hierarchy(&mut self) -> Result {
        Err(err("AirPlay mirroring has no accessibility tree"))
    }
    fn capabilities(&self) -> Value {
        capabilities(self.control.hid.is_some())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::AtomicU64;

    /// A pointer report: when, x, y, buttons.
    type Report = (Instant, f64, f64, u8);
    /// A Bluetooth link that records each pointer report with its time, and
    /// each key, consumer key and chord as text.
    #[derive(Clone, Default)]
    struct Fake {
        listening: Arc<AtomicBool>,
        subscriptions: Arc<AtomicU64>,
        reports: Arc<Mutex<Vec<Report>>>,
        keys: Arc<Mutex<Vec<String>>>,
    }
    impl bluetooth::Link for Fake {
        fn listening(&self) -> bool {
            self.listening.load(Ordering::Relaxed)
        }
        fn subscriptions(&self) -> u64 {
            self.subscriptions.load(Ordering::Relaxed)
        }
        fn point(&mut self, x: f64, y: f64, buttons: u8) -> Result<bool> {
            self.reports
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .push((Instant::now(), x, y, buttons));
            Ok(true)
        }
        fn keys(&mut self, modifiers: u8, key: u8) -> Result<bool> {
            self.keys
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .push(format!("key {modifiers:02x} {key:02x}"));
            Ok(true)
        }
        fn consumer(&mut self, usage: u16) -> Result<bool> {
            self.keys
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .push(format!("consumer {usage:04x}"));
            Ok(true)
        }
        fn chord(&mut self, usage: u16, key: u8) -> Result<bool> {
            self.keys
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .push(format!("chord {usage:04x} {key:02x}"));
            Ok(true)
        }
    }
    impl Fake {
        /// The phone subscribes (again), as on pairing or a reconnect.
        fn subscribe(&self) {
            self.subscriptions.fetch_add(1, Ordering::Relaxed);
            self.listening.store(true, Ordering::Relaxed);
        }
        fn take(&self) -> Vec<Report> {
            std::mem::take(&mut *self.reports.lock().unwrap_or_else(|e| e.into_inner()))
        }
        fn points(&self) -> Vec<(f64, f64, u8)> {
            self.take()
                .into_iter()
                .map(|(_, x, y, b)| (x, y, b))
                .collect()
        }
        fn typed(&self) -> Vec<String> {
            std::mem::take(&mut *self.keys.lock().unwrap_or_else(|e| e.into_inner()))
        }
    }
    fn control() -> (Control, Fake) {
        let fake = Fake::default();
        fake.subscribe();
        (
            Control::new(Some(Box::new(fake.clone())), String::new()),
            fake,
        )
    }
    fn touch(phase: &str, x: f64, y: f64) -> Value {
        json!({"action":"touch","phase":phase,"x":x,"y":y})
    }
    const MS: fn(u64) -> Duration = Duration::from_millis;
    /// A square screen, on which a share of the picture is a distance.
    const SQUARE: Point = (1.0, 1.0);
    /// What every sequence of pointer reports must keep to for iOS to read
    /// it: a press and a release never move the pointer, a press waits for
    /// the pointer to settle, a held pointer never jumps, and nothing goes
    /// faster than the link. Gives the time from the first report to the last.
    fn checked(start: Option<Point>, steps: &[Step]) -> Duration {
        let (mut at, mut held, mut total) = (start, false, Duration::ZERO);
        for (i, step) in steps.iter().enumerate() {
            let down = step.buttons != 0;
            assert!(step.wait >= PACE, "step {i} goes before the link is ready");
            assert!(step.at.0.is_finite() && step.at.1.is_finite(), "step {i}");
            assert!(
                (0.0..=1.0).contains(&step.at.0) && (0.0..=1.0).contains(&step.at.1),
                "step {i} is off the screen"
            );
            if down != held {
                assert_eq!(
                    Some(step.at),
                    at,
                    "step {i}: a press or release moved the pointer"
                );
            }
            if down && !held {
                assert!(
                    step.wait >= SETTLE,
                    "step {i}: pressed before the pointer settled"
                );
            }
            if down && held {
                assert!(
                    reach(at.unwrap(), step.at, SQUARE) <= MAX_STEP + 1e-9,
                    "step {i}: the held pointer jumped"
                );
            }
            (at, held) = (Some(step.at), down);
            if i > 0 {
                total += step.wait;
            }
        }
        assert!(!held, "the button is still down at the end");
        total
    }
    /// The same rules for what reached the fake link, from where it started.
    fn followed(start: Option<Point>, points: &[(f64, f64, u8)]) {
        let steps: Vec<Step> = points
            .iter()
            .enumerate()
            .map(|(i, &(x, y, buttons))| {
                let pressed = buttons != 0 && (i == 0 || points[i - 1].2 == 0);
                Step {
                    wait: if pressed { SETTLE } else { PACE },
                    at: (x, y),
                    buttons,
                }
            })
            .collect();
        checked(start, &steps);
    }

    #[test]
    fn a_button_held_when_the_phone_stopped_listening_is_not_held_after_it_listens_again() {
        let (mut c, fake) = control();
        c.input(&touch("down", 0.2, 0.2)).unwrap();
        // The Bluetooth link drops mid-drag; the release cannot reach the phone.
        fake.listening.store(false, Ordering::Relaxed);
        assert_eq!(
            c.input(&touch("up", 0.3, 0.3)).unwrap_err().code,
            "bluetooth_not_paired"
        );
        fake.subscribe();
        fake.take();
        // A plain mouse move afterwards moves the pointer, with no button.
        assert_eq!(
            c.input(&touch("hover", 0.6, 0.6)).unwrap()["delivered"],
            true
        );
        assert_eq!(fake.points(), vec![(0.6, 0.6, 0)]);
        // The same after a reconnect between two inputs, seen only by the new subscription.
        c.input(&touch("down", 0.6, 0.6)).unwrap();
        fake.subscribe();
        fake.take();
        c.input(&touch("hover", 0.7, 0.7)).unwrap();
        assert_eq!(fake.points(), vec![(0.7, 0.7, 0)]);
    }

    #[test]
    fn after_a_reconnect_a_press_moves_and_settles_first() {
        let (mut c, fake) = control();
        c.input(&touch("hover", 0.4, 0.4)).unwrap();
        thread::sleep(SETTLE);
        fake.take();
        // Resting where the pointer is, a press goes out at once.
        c.input(&touch("down", 0.4, 0.4)).unwrap();
        c.input(&touch("up", 0.4, 0.4)).unwrap();
        let tap = fake.take();
        assert_eq!(
            tap.iter().map(|r| (r.1, r.2, r.3)).collect::<Vec<_>>(),
            vec![(0.4, 0.4, 1), (0.4, 0.4, 0)]
        );
        // A click whose release came at once is still held HOLD.
        assert!(tap[1].0 - tap[0].0 >= HOLD);
        thread::sleep(SETTLE);
        // The phone reconnected: where its pointer is is unknown.
        fake.subscribe();
        c.input(&touch("down", 0.4, 0.4)).unwrap();
        let reports = fake.take();
        assert_eq!(reports.len(), 2);
        assert_eq!((reports[0].3, reports[1].3), (0, 1));
        assert!(reports[1].0 - reports[0].0 >= SETTLE);
    }

    #[test]
    fn a_hover_never_carries_a_button() {
        let (mut c, fake) = control();
        c.input(&touch("down", 0.2, 0.2)).unwrap();
        fake.take();
        // Hover while a finger is down neither drags it nor lifts it.
        assert_eq!(
            c.input(&touch("hover", 0.8, 0.8)).unwrap()["delivered"],
            false
        );
        assert!(fake.points().is_empty());
        c.input(&touch("move", 0.3, 0.3)).unwrap();
        c.input(&touch("up", 0.3, 0.3)).unwrap();
        let drag = fake.points();
        assert_eq!(drag.last(), Some(&(0.3, 0.3, 0)));
        assert_eq!(drag[drag.len() - 2], (0.3, 0.3, 1));
        assert!(drag[..drag.len() - 1].iter().all(|p| p.2 == 1));
        followed(Some((0.2, 0.2)), &[&[(0.2, 0.2, 1)], &drag[..]].concat());
    }

    #[test]
    fn the_last_of_quick_mouse_moves_reaches_the_phone() {
        let (mut c, fake) = control();
        for i in 1..=4 {
            c.input(&touch("hover", 0.1 * i as f64, 0.5)).unwrap();
        }
        let reports = fake.take();
        // None is dropped for coming within PACE of the one before; each waits.
        let xs: Vec<f64> = reports.iter().map(|r| r.1).collect();
        assert_eq!(xs, vec![0.1, 0.2, 0.30000000000000004, 0.4]);
        for pair in reports.windows(2) {
            assert!(pair[1].0 - pair[0].0 >= PACE);
        }
        assert!(reports.iter().all(|r| r.3 == 0));
    }

    #[test]
    fn a_drag_ends_where_the_mouse_let_go_and_a_cancel_lifts_in_place() {
        let (mut c, fake) = control();
        c.input(&touch("down", 0.5, 0.8)).unwrap();
        c.input(&touch("move", 0.5, 0.6)).unwrap();
        // The release comes at a point the last move did not reach.
        c.input(&touch("up", 0.5, 0.4)).unwrap();
        let drag = fake.points();
        assert_eq!(drag[..2], [(0.5, 0.8, 0), (0.5, 0.8, 1)]);
        // The jumps are cut into steps the phone follows, through the move's point.
        assert!(drag.contains(&(0.5, 0.6, 1)));
        assert_eq!(drag[drag.len() - 2..], [(0.5, 0.4, 1), (0.5, 0.4, 0)]);
        followed(None, &drag);
        c.input(&touch("down", 0.5, 0.4)).unwrap();
        c.input(&touch("move", 0.5, 0.2)).unwrap();
        fake.take();
        // Leaving the window lifts the finger where it is.
        c.input(&touch("cancel", 0.9, 0.9)).unwrap();
        assert_eq!(fake.points(), vec![(0.5, 0.2, 0)]);
        assert_eq!(
            c.input(&touch("cancel", 0.9, 0.9)).unwrap()["delivered"],
            true
        );
        assert!(fake.points().is_empty());
        // A swipe ends on its last step: one release, no extra move.
        c.input(&json!({"action":"swipe","x":0.5,"y":0.8,"x2":0.5,"y2":0.2,"duration":0.05}))
            .unwrap();
        let swipe = fake.points();
        assert_eq!(swipe.last(), Some(&(0.5, 0.2, 0)));
        assert_eq!(swipe[swipe.len() - 2], (0.5, 0.2, 1));
        assert_eq!(swipe.iter().filter(|r| r.2 == 1).count(), swipe.len() - 2);
        followed(Some((0.5, 0.2)), &swipe);
    }

    #[test]
    fn a_release_after_a_rest_waits_as_long_as_the_mouse_did() {
        let (mut c, fake) = control();
        let stamped = |phase: &str, y: f64, t: f64| json!({"action":"touch","phase":phase,"x":0.5,"y":y,"t":t});
        c.input(&stamped("down", 0.8, 1000.0)).unwrap();
        c.input(&stamped("move", 0.5, 1100.0)).unwrap();
        fake.take();
        // The mouse rested 300 ms before it let go: the phone sees REST, no fling.
        c.input(&stamped("up", 0.5, 1400.0)).unwrap();
        let lift = fake.take();
        assert_eq!(lift.len(), 1);
        assert_eq!(lift[0].3, 0);
        // Let go right after the move: the lift follows at once and flings.
        c.input(&stamped("down", 0.8, 2000.0)).unwrap();
        c.input(&stamped("move", 0.5, 2100.0)).unwrap();
        let before = fake.take().last().unwrap().0;
        c.input(&stamped("up", 0.5, 2102.0)).unwrap();
        let lift = fake.take();
        assert!(lift[0].0 - before < REST);
    }

    #[test]
    fn system_keys_and_physical_keys_go_out_as_the_phone_takes_them() {
        let (mut c, fake) = control();
        let key =
            |c: &mut Control, name: &str| c.input(&json!({"action":"key","key":name})).unwrap();
        key(&mut c, "home");
        key(&mut c, "app_switcher");
        key(&mut c, "control_center");
        key(&mut c, "notifications");
        key(&mut c, "spotlight");
        assert_eq!(
            fake.typed(),
            [
                "key 08 0b",
                "consumer 0040",
                "consumer 0040",
                "chord 029d 06",
                "chord 029d 11",
                "consumer 0221"
            ]
        );
        // Back is the swipe in from the left edge.
        key(&mut c, "back");
        let back = fake.points();
        assert_eq!(back[..2], [(EDGE_INSET, 0.5, 0), (EDGE_INSET, 0.5, 1)]);
        assert_eq!(back.last(), Some(&(BACK_SWIPE_TO, 0.5, 0)));
        followed(None, &back);
        // Physical keys: Z on a German board is evdev KEY_Y, and the phone's
        // layout makes it a z; Shift and AltGr go as modifier bits.
        let scancode = |c: &mut Control, code: u64, modifiers: u64| {
            c.input(&json!({"action":"scancode","code":code,"modifiers":modifiers}))
                .unwrap()
        };
        scancode(&mut c, 21, 0);
        scancode(&mut c, 16, 0x40);
        scancode(&mut c, 42, 0);
        assert_eq!(fake.typed(), ["key 00 1c", "key 40 14", "key 02 00"]);
        // A key the keyboard does not have is skipped, not an error.
        assert_eq!(scancode(&mut c, 113, 0)["skipped_keys"], 1);
        assert!(fake.typed().is_empty());
    }

    #[test]
    fn a_tap_presses_where_the_pointer_rests_and_holds() {
        // From elsewhere: move, settle, press, hold, release, all at the point.
        let mut tap = press_plan(Some((0.1, 0.1)), false, (0.5, 0.5));
        tap.push(Step {
            wait: HOLD,
            at: (0.5, 0.5),
            buttons: 0,
        });
        assert_eq!(tap.iter().map(|s| s.buttons).collect::<Vec<_>>(), [0, 1, 0]);
        assert_eq!(checked(Some((0.1, 0.1)), &tap), SETTLE + HOLD);
        // The pointer is there already: no move, which iOS would drop anyway.
        let there = press_plan(Some((0.5, 0.5)), false, (0.5, 0.5));
        assert_eq!(
            there,
            [Step {
                wait: SETTLE,
                at: (0.5, 0.5),
                buttons: 1
            }]
        );
        // Unknown pointer, as after the start: it is moved first.
        assert_eq!(press_plan(None, false, (0.5, 0.5)).len(), 2);
        // A button still held lets go where it is before the new press.
        let again = press_plan(Some((0.2, 0.2)), true, (0.5, 0.5));
        assert_eq!(
            again[0],
            Step {
                wait: PACE,
                at: (0.2, 0.2),
                buttons: 0
            }
        );
        assert_eq!(again.len(), 3);
        // Requests may carry anything for a coordinate.
        assert_eq!(
            (
                unit(-1.0),
                unit(0.25),
                unit(7.0),
                unit(f64::NAN),
                unit(f64::INFINITY)
            ),
            (0.0, 0.25, 1.0, 0.0, 0.0)
        );
    }

    #[test]
    fn a_drag_that_jumps_is_cut_into_steps_the_phone_can_follow() {
        // A point a little further: one report.
        assert_eq!(
            glide((0.5, 0.5), (0.51, 0.52), SQUARE),
            [Step {
                wait: PACE,
                at: (0.51, 0.52),
                buttons: 1
            }]
        );
        // The same point again: nothing, not a repeat.
        assert!(glide((0.5, 0.5), (0.5, 0.5), SQUARE).is_empty());
        // A flick that arrived as one jump over most of the screen.
        let jump = glide((0.5, 0.9), (0.4, 0.1), SQUARE);
        assert_eq!(jump.len(), 27);
        assert_eq!(jump.last().unwrap().at, (0.4, 0.1));
        let start = Step {
            wait: PACE,
            at: (0.5, 0.9),
            buttons: 1,
        };
        for (a, b) in std::iter::once(&start).chain(&jump).zip(&jump) {
            assert!(reach(a.at, b.at, SQUARE) <= MAX_STEP + 1e-9);
            // Straight and even: each step goes the same way.
            assert!(((b.at.1 - a.at.1) - (0.1 - 0.9) / 27.0).abs() < 1e-9);
            assert!(((b.at.0 - a.at.0) - (0.4 - 0.5) / 27.0).abs() < 1e-9);
        }
        // Corner to corner stays well inside what the desktop waits for.
        let whole = glide((0.0, 0.0), (1.0, 1.0), SQUARE);
        assert!(PACE * whole.len() as u32 <= MS(300), "{}", whole.len());
    }

    #[test]
    fn distances_are_a_fingers_on_a_screen_of_any_shape() {
        // An iPhone 15 Pro's picture: 393 x 852 points at 3 pixels each.
        let phone = scale(1179.0, 2556.0);
        assert!((phone.0 - 393.0 / 852.0).abs() < 1e-9 && phone.1 == 1.0);
        assert_eq!(scale(2556.0, 1179.0).0, 1.0);
        // No size, as from a script: square.
        assert_eq!(
            (
                scale(0.0, 0.0),
                scale(f64::NAN, 5.0),
                scale(f64::INFINITY, 5.0)
            ),
            (SQUARE, SQUARE, SQUARE)
        );
        // 10 points are the tap slop either way: 2.5 % of the width, 1.2 % of the height.
        assert!(reach((0.5, 0.5), (0.5 + 9.0 / 393.0, 0.5), phone) <= TAP_SLOP);
        assert!(reach((0.5, 0.5), (0.5 + 11.0 / 393.0, 0.5), phone) > TAP_SLOP);
        assert!(reach((0.5, 0.5), (0.5, 0.5 + 9.0 / 852.0), phone) <= TAP_SLOP);
        assert!(reach((0.5, 0.5), (0.5, 0.5 + 11.0 / 852.0), phone) > TAP_SLOP);
        // A page swipe across the width takes as many reports as the same
        // finger travel down the screen, not as many as the whole height.
        assert_eq!(glide((0.9, 0.5), (0.1, 0.5), phone).len(), 13);
        assert_eq!(glide((0.5, 0.9), (0.5, 0.1), phone).len(), 27);
        // The desktop's picture size reaches the planner.
        let (mut c, fake) = control();
        c.input(
            &json!({"action":"touch","phase":"down","x":0.9,"y":0.5,"width":1179,"height":2556}),
        )
        .unwrap();
        fake.take();
        c.input(
            &json!({"action":"touch","phase":"move","x":0.1,"y":0.5,"width":1179,"height":2556}),
        )
        .unwrap();
        assert_eq!(fake.take().len(), 13);
    }

    #[test]
    fn a_release_lifts_where_the_pointer_is_and_keeps_the_fling_or_the_stop() {
        let lifted = |from, to, tap, pressed_for, still| {
            let mut steps = press_plan(Some(from), false, from);
            steps.extend(lift_plan(from, to, SQUARE, tap, pressed_for, still));
            checked(Some(from), &steps);
            steps
        };
        let at = (0.5, 0.5);
        // A quick click whose release was already waiting: held HOLD.
        assert_eq!(
            lifted(at, at, true, MS(0), Some(MS(3)))
                .last()
                .unwrap()
                .wait,
            HOLD
        );
        assert_eq!(lifted(at, at, true, MS(0), None).last().unwrap().wait, HOLD);
        // Part of HOLD has passed since the press went out.
        assert_eq!(
            lifted(at, at, true, MS(30), Some(MS(0)))
                .last()
                .unwrap()
                .wait,
            MS(20)
        );
        // A long press that went out late keeps the button's time, bounded.
        assert_eq!(
            lifted(at, at, true, MS(0), Some(MS(700)))
                .last()
                .unwrap()
                .wait,
            MS(700)
        );
        assert_eq!(
            lifted(at, at, true, MS(0), Some(MS(60_000)))
                .last()
                .unwrap()
                .wait,
            LONG_PRESS
        );
        // A drag let go while moving: the lift follows the last move at once.
        let far = (0.5, 0.2);
        assert_eq!(
            lifted(far, far, false, MS(200), Some(MS(4)))
                .last()
                .unwrap()
                .wait,
            PACE
        );
        assert_eq!(
            lifted(far, far, false, MS(200), None).last().unwrap().wait,
            PACE
        );
        // The mouse paused before letting go: as long as it did, up to REST.
        assert_eq!(
            lifted(far, far, false, MS(200), Some(MS(40)))
                .last()
                .unwrap()
                .wait,
            MS(40)
        );
        assert_eq!(
            lifted(far, far, false, MS(200), Some(MS(900)))
                .last()
                .unwrap()
                .wait,
            REST
        );
        // Let go somewhere else than the last move: the pointer goes there
        // held, in bounded steps, and lifts at that same point at speed.
        let steps = lift_plan(
            (0.5, 0.5),
            (0.5, 0.2),
            SQUARE,
            false,
            MS(200),
            Some(MS(900)),
        );
        assert_eq!(steps.len(), 11);
        assert!(steps[..10].iter().all(|s| s.buttons == 1));
        assert_eq!(steps[9].at, (0.5, 0.2));
        assert_eq!(
            steps[10],
            Step {
                wait: PACE,
                at: (0.5, 0.2),
                buttons: 0
            }
        );
        // A tap let go a hair aside still gets its HOLD.
        let steps = lift_plan((0.5, 0.5), (0.505, 0.5), SQUARE, true, MS(10), Some(MS(1)));
        assert_eq!(steps.len(), 2);
        assert_eq!(steps[1].wait, HOLD - MS(10) - PACE);
    }

    #[test]
    fn a_scripted_swipe_is_a_straight_timed_path() {
        let swipe = |from, to, ms, hold, rest| {
            let mut steps = press_plan(None, false, from);
            let plan = swipe_plan(from, to, SQUARE, MS(ms), MS(hold), MS(rest));
            steps.extend(plan.clone());
            (checked(None, &steps), plan)
        };
        // The back swipe: 250 ms from the left edge, one report per DRAG_STEP.
        let (total, plan) = swipe((0.0, 0.5), (0.6, 0.5), 250, 0, 0);
        assert_eq!(plan.len(), 22);
        assert_eq!(plan[20].at, (0.6, 0.5));
        assert_eq!(plan[21].buttons, 0);
        // press settle + 21 moves + lift, within a few ms of what was asked.
        let moving = total - SETTLE - PACE;
        assert!(moving >= MS(240) && moving <= MS(250), "{moving:?}");
        // Even speed: every step as far as the one before.
        for pair in plan[..21].windows(2) {
            assert!((pair[1].at.0 - pair[0].at.0 - 0.6 / 21.0).abs() < 1e-9);
            assert_eq!(pair[1].wait, pair[0].wait);
        }
        // Too fast for a finger: it takes the time bounded steps need.
        let (total, plan) = swipe((0.5, 1.0), (0.5, 0.0), 50, 0, 0);
        assert_eq!(plan.len(), 35);
        assert!(total >= SETTLE + PACE * 34);
        // A long press before the drag, and a rest before the lift.
        let (_, plan) = swipe((0.3, 0.3), (0.3, 0.6), 240, 600, 150);
        assert_eq!(plan[0].wait, MS(600));
        assert_eq!(plan[1].wait, MS(12));
        assert_eq!(plan.last().unwrap().wait, MS(150));
        // The longest one played still answers well before the runtime
        // worker's 25 s.
        let limit = Duration::from_secs_f64;
        let mut longest = press_plan(None, false, (0.0, 0.0));
        longest.extend(swipe_plan(
            (0.0, 0.0),
            (1.0, 1.0),
            SQUARE,
            limit(SWIPE_LIMIT),
            limit(SWIPE_HOLD_LIMIT),
            limit(SWIPE_REST_LIMIT),
        ));
        assert!(checked(None, &longest) < MS(7500));
        // No distance: a press held for the duration, then let go.
        let (_, plan) = swipe((0.5, 0.5), (0.5, 0.5), 100, 0, 0);
        assert!(plan.iter().all(|s| s.at == (0.5, 0.5)));
        assert_eq!(plan.last().unwrap().buttons, 0);
    }

    #[test]
    fn the_new_inputs_pass_the_runtime_input_schema() {
        let session = "0123456789abcdef0123456789abcdef";
        for input in [
            json!({"action":"touch","phase":"down","x":0.5,"y":0.998,"t":1234.5,"width":1179,"height":2556}),
            json!({"action":"swipe","x":0.002,"y":0.5,"x2":0.6,"y2":0.5,"duration":0.25,"hold":0.6,"rest":0.15}),
            json!({"action":"scancode","code":21,"modifiers":0x40}),
            json!({"action":"key","key":"back"}),
            json!({"action":"key","key":"app_switcher"}),
            json!({"action":"key","key":"control_center"}),
            json!({"action":"key","key":"notifications"}),
            json!({"action":"key","key":"spotlight"}),
        ] {
            let mut a = input.clone();
            a["session"] = json!(session);
            crate::api::arguments("runtime.input", &a)
                .unwrap_or_else(|e| panic!("{input}: {}", e.message));
            field::check(&a).unwrap();
        }
        // Out of range stays refused.
        let refused = json!({"session":session,"action":"scancode","code":4096});
        assert!(crate::api::arguments("runtime.input", &refused).is_err());
        let refused =
            json!({"session":session,"action":"swipe","x":0,"y":0,"x2":1,"y2":1,"rest":3});
        assert!(crate::api::arguments("runtime.input", &refused).is_err());
    }

    #[test]
    fn without_bluetooth_no_input_is_advertised() {
        let none = capabilities(false);
        assert_eq!(none["live_touch"], false);
        assert_eq!(none["max_contacts"], 0);
        assert_eq!(none["keys"], json!([]));
        assert_eq!(none["text"], false);
        assert_eq!(none["scancode"], false);
        assert_eq!(none["fill"], false);
        let served = capabilities(true);
        assert_eq!(served["live_touch"], true);
        assert_eq!(served["max_contacts"], 1);
        assert_eq!(served["rotate"], false);
        assert_eq!(served["keys"].as_array().unwrap().len(), 17);
        assert!(served["scancode"].is_string());
        let mut c = Control::new(None, "Bluetooth is off".into());
        assert_eq!(
            c.input(&touch("hover", 0.5, 0.5)).unwrap()["delivered"],
            false
        );
        let e = c.input(&touch("down", 0.5, 0.5)).unwrap_err();
        assert_eq!(e.message, "Control needs Bluetooth: Bluetooth is off");
    }

    #[test]
    fn uxplay_bounds_the_audio_backlog_unless_its_startup_file_picks_the_sink() {
        assert!(AUDIO_QUEUE.contains(&format!("max-size-time={}", AUDIO_BACKLOG_MS * 1_000_000)));
        assert!(AUDIO_QUEUE.contains("leaky=downstream"));
        let sink = audio_sink(None).unwrap();
        assert_eq!(sink, format!("{AUDIO_QUEUE} ! autoaudiosink"));
        assert_eq!(
            audio_sink(Some("# as pulsesink\nfps 30\n")).as_deref(),
            Some(sink.as_str())
        );
        assert_eq!(audio_sink(Some("nh\nas pipewiresink\n")), None);
        assert_eq!(audio_sink(Some("-as 0\n")), None);
        let options = uxplay_options(60, "PIPE", Some(&sink), "4821");
        let at = |o: &str| options.iter().position(|v| v == o).unwrap();
        assert_eq!(options[at("-as") + 1], sink);
        // Video stays unsynchronised and last; the other options are as before.
        assert_eq!(options[at("-vsync") + 1], "no");
        assert_eq!(&options[options.len() - 2..], ["-vrtp", "PIPE"]);
        assert_eq!(&options[..6], ["-n", RECEIVER, "-nh", "-pin", "4821", "-p"]);
        assert!(!uxplay_options(60, "PIPE", None, "4821").contains(&"-as".to_string()));
    }
    #[test]
    fn only_this_users_process_may_feed_the_video_socket() {
        let table = "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n\
   0: 0100007F:9C40 0100007F:1F90 01 00000000:00000000 00:00000000 00000000  1000        0 1 1 0000000000000000 20 4 30 10 -1\n\
   1: 0100007F:9C41 0100007F:1F90 01 00000000:00000000 00:00000000 00000000  1001        0 2 1 0000000000000000 20 4 30 10 -1\n";
        let ours: std::net::SocketAddr = "127.0.0.1:8080".parse().unwrap();
        let first: std::net::SocketAddr = "127.0.0.1:40000".parse().unwrap();
        let second: std::net::SocketAddr = "127.0.0.1:40001".parse().unwrap();
        assert_eq!(socket_owner(table, first, ours), Some(1000));
        assert_eq!(socket_owner(table, second, ours), Some(1001));
        assert_eq!(socket_owner(table, ours, first), None);
        // A real loopback connection of this process is its own.
        let listener = TcpListener::bind((Ipv4Addr::LOCALHOST, 0)).unwrap();
        let client = std::net::TcpStream::connect(listener.local_addr().unwrap()).unwrap();
        let (accepted, _) = listener.accept().unwrap();
        assert!(from_this_user(&accepted));
        drop(client);
    }
    #[test]
    fn a_phone_needs_the_session_pin_to_mirror_and_an_agent_never_reads_it() {
        // UxPlay never runs without a PIN, and remembers no client between
        // sessions (no -reg, no fixed -key).
        let options = uxplay_options(30, "PIPE", None, "1234");
        let at = options.iter().position(|v| v == "-pin").unwrap();
        assert_eq!(options[at + 1], "1234");
        assert!(
            !options
                .iter()
                .any(|o| o == "-reg" || o == "-key" || o == "-pw")
        );
        // Four digits without a leading zero, across the whole random range.
        for random in [0, 1, 8999, 9000, 9999, u32::MAX] {
            let pin = pin_from(random);
            assert_eq!(pin.len(), 4, "{pin}");
            assert!(
                (1000..=9999).contains(&pin.parse::<u32>().unwrap()),
                "{pin}"
            );
        }
        let first = new_pin().unwrap();
        assert!((1000..=9999).contains(&first.parse::<u32>().unwrap()));
        // The desktop sees the PIN; runtime.list and runtime.state answers to
        // an agent leave it out.
        let mut sessions =
            json!([{"session":"a","pin":"1234","receiver":"Tomacco"},{"session":"b"}]);
        without_pin(&mut sessions);
        assert_eq!(
            sessions,
            json!([{"session":"a","receiver":"Tomacco"},{"session":"b"}])
        );
        let mut one = json!({"session":"a","pin":"1234"});
        without_pin(&mut one);
        assert_eq!(one, json!({"session":"a"}));
    }
    #[test]
    fn the_byte_stream_is_cut_into_units_across_reads() {
        let sps = [0, 0, 0, 1, 0x67, 0x42, 0, 0x1f];
        let pps = [0, 0, 0, 1, 0x68, 0xce, 0x3c, 0x80];
        let idr = [0, 0, 1, 0x65, 0x88, 0x84, 0, 0, 3, 1];
        let next = [0, 0, 0, 1, 0x41, 0x9a];
        let wire = [&sps[..], &pps, &idr, &next].concat();
        for size in [1, 2, 5, wire.len()] {
            let mut units = Units::default();
            let mut out = Vec::new();
            for chunk in wire.chunks(size) {
                out.extend(units.push(chunk));
            }
            // The last unit waits for the next start code.
            assert_eq!(
                out,
                vec![sps.to_vec(), pps.to_vec(), idr.to_vec()],
                "chunk size {size}"
            );
        }
        assert_eq!(flags(&sps), (true, false));
        assert_eq!(flags(&pps), (true, false));
        assert_eq!(flags(&idr), (false, true));
        assert_eq!(flags(&next), (false, false));
        // A subsequent IDR slice has first_mb_in_slice > 0 (ue(v) starts
        // with zero). It belongs to the same cached picture as the first.
        assert_eq!(flags(&[0, 0, 1, 0x65, 0x40]), (false, false));
        assert_eq!(flags(&[0, 0, 1, 0x65]), (false, false));
    }
    #[test]
    fn the_phone_that_connects_picks_the_frame() {
        let dir = tempfile::tempdir().unwrap();
        let log = dir.path().join("uxplay.log");
        fs::write(
            &log,
            "Initialized server socket(s)\nconnection request from iPhone Mm (iPhone18,4) with deviceID = 64:31:35:80:B3:0B\n",
        )
        .unwrap();
        let found = identify(&log);
        assert_eq!(found["client"], "iPhone Mm");
        assert_eq!(found["product_type"], "iPhone18,4");
        assert_eq!(found["profile_id"], "air");
        assert_eq!(found["name"], "iPhone Air (AirPlay)");
        fs::write(
            &log,
            "connection request from Mac (Mac14,2) with deviceID = 1\n",
        )
        .unwrap();
        let other = identify(&log);
        assert!(other["profile_id"].is_null());
        assert_eq!(other["name"], "iPhone (AirPlay)");
        fs::write(
            &log,
            "using network ports UDP 7011\n*** ERROR: Error initialising socket 98\n",
        )
        .unwrap();
        assert!(exit_reason(&log).contains("ports are in use"));
        assert!(!mirroring(""));
        assert!(mirroring(
            "raop_rtp_mirror starting mirroring\nBegin streaming to GStreamer video pipeline\n"
        ));
        assert!(!mirroring(
            "raop_rtp_mirror starting mirroring\nraop_rtp_mirror->running is no longer true\n"
        ));
        assert!(mirroring(
            "raop_rtp_mirror starting mirroring\nConnection closed on socket 25\n"
        ));
        assert!(!mirroring(
            "raop_rtp_mirror starting mirroring\n***ERROR lost connection with client (network problem?)\n"
        ));
        assert!(!mirroring(
            "raop_rtp_mirror starting mirroring\nInitialized server socket(s)\n"
        ));
        assert!(mirroring(
            "Connection closed on socket 25\nAccepted IPv4 client on socket 31, port 7000\nraop_rtp_mirror starting mirroring\n"
        ));
        fs::write(&log, "*** ERROR: something else\n").unwrap();
        assert_eq!(exit_reason(&log), "UxPlay stopped: ERROR: something else");
        fs::write(&log,"*** ERROR: 6 seconds since last client feedback request\nGStreamer error (audio): wrong format\n").unwrap();
        assert_eq!(
            exit_reason(&log),
            "UxPlay stopped: GStreamer error (audio): wrong format"
        );
        fs::write(
            &log,
            "*** ERROR: 6 seconds since last client feedback request\n",
        )
        .unwrap();
        assert!(exit_reason(&log).contains("iPhone stopped responding"));
    }
}
