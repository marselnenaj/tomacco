//! A Bluetooth LE pointer and keyboard (HID over GATT) served through BlueZ,
//! so that the desktop drives a phone that has no remote control: an iPhone
//! that mirrors over AirPlay, with AssistiveTouch showing the pointer.
//!
//! BlueZ hosts the GATT application and the advertisement this module serves
//! on the system bus. The phone pairs with "Tomacco" in its Bluetooth
//! settings; it may do so only in a pairing window: after the start, or after
//! a phone starts to mirror (which takes the receiver's AirPlay PIN). Outside
//! it the advertisement is not discoverable and every pairing is refused; a
//! phone paired before still connects.
#![cfg_attr(not(test), deny(clippy::unwrap_used))]
use super::*;
use std::collections::HashMap;
use std::sync::atomic::AtomicU64;
use zbus::{
    Connection, ObjectPath, OwnedObjectPath, OwnedVariant as OwnedValue, Variant, fdo, interface,
};

const APP: &str = "/org/tomacco/hid";
const ADVERTISEMENT: &str = "/org/tomacco/hid/advertisement";
const AGENT: &str = "/org/tomacco/hid/agent";
/// The name the phone lists under Bluetooth.
pub const NAME: &str = "Tomacco";
/// How long after the start, or after a mirror starts, a new phone may pair.
const PAIRING_WINDOW: Duration = Duration::from_secs(120);

/// Until when a new phone may pair. Closed, nothing pairs and the
/// advertisement leaves out the discoverable flag.
#[derive(Clone)]
struct Window(Arc<Mutex<Instant>>);
impl Window {
    fn open_for(span: Duration) -> Window {
        Window(Arc::new(Mutex::new(Instant::now() + span)))
    }
    fn is_open(&self) -> bool {
        Instant::now() < *self.0.lock().unwrap_or_else(|e| e.into_inner())
    }
    /// Opens the window again for PAIRING_WINDOW from now.
    fn reopen(&self) {
        *self.0.lock().unwrap_or_else(|e| e.into_inner()) = Instant::now() + PAIRING_WINDOW;
    }
}

/// HID report descriptor: report 1 a three-button mouse with 16-bit relative
/// X and Y and a wheel, report 2 a boot-style keyboard, report 3 consumer
/// keys (Home, volume), report 4 an absolute three-button pointer. A phone
/// paired before report 4 existed keeps the old map: forget "Tomacco" in its
/// Bluetooth settings and pair again.
const REPORT_MAP: &[u8] = &[
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x01, 0x09, 0x01, 0xA1, 0x00, // mouse, pointer
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81,
    0x02, // 3 buttons
    0x95, 0x01, 0x75, 0x05, 0x81, 0x03, // padding
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x01, 0x80, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02,
    0x81, 0x06, // X, Y
    0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, // wheel
    0xC0, 0xC0, //
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x02, // keyboard
    0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81,
    0x02, // modifiers
    0x95, 0x01, 0x75, 0x08, 0x81, 0x01, // reserved
    0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65, 0x81,
    0x00, // keys
    0xC0, //
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x03, // consumer control
    0x15, 0x00, 0x26, 0xFF, 0x03, 0x19, 0x00, 0x2A, 0xFF, 0x03, 0x75, 0x10, 0x95, 0x01, 0x81,
    0x00, //
    0xC0, //
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x04, 0x09, 0x01, 0xA1,
    0x00, // absolute pointer
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81,
    0x02, // 3 buttons
    0x95, 0x01, 0x75, 0x05, 0x81, 0x01, // padding
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x16, 0x00, 0x00, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02,
    0x81, 0x02, // X, Y 0..32767 across the screen
    0xC0, 0xC0,
];
const MOUSE: u8 = 1;
const KEYBOARD: u8 = 2;
const CONSUMER: u8 = 3;
/// The absolute pointer. With AssistiveTouch on, iOS puts its pointer exactly
/// at the reported point, with no acceleration (measured by Jalrux's
/// iphone-control on iOS 26.5.2, MIT). With two mouse collections iOS takes
/// the buttons from this report, not from the relative one.
const POINTER: u8 = 4;
const ABS_MAX: f64 = 32767.0;

fn err(message: impl Into<String>) -> Error {
    Error::new("bluetooth_input", message)
}
fn bus(e: zbus::Error) -> Error {
    err(match &e {
        zbus::Error::MethodError(name, Some(text), _) => format!("{name}: {text}"),
        _ => e.to_string(),
    })
}
fn path(text: &str) -> OwnedObjectPath {
    OwnedObjectPath::try_from(text).expect("a valid object path")
}
fn uuid(short: u16) -> String {
    format!("0000{short:04x}-0000-1000-8000-00805f9b34fb")
}

struct Service {
    uuid: String,
}
#[interface(name = "org.bluez.GattService1")]
impl Service {
    #[zbus(property, name = "UUID")]
    fn uuid(&self) -> String {
        self.uuid.clone()
    }
    #[zbus(property)]
    fn primary(&self) -> bool {
        true
    }
}

/// Whether the phone listens to a characteristic, and how often it began to:
/// a new start after a reconnect means the phone forgot what it held before.
#[derive(Default)]
struct Notify {
    on: AtomicBool,
    starts: AtomicU64,
}

/// One characteristic; reports keep their latest value for reads and send
/// changes as notifications while the phone listens.
struct Characteristic {
    uuid: String,
    service: OwnedObjectPath,
    flags: Vec<String>,
    value: Vec<u8>,
    notifying: Arc<Notify>,
}
#[interface(name = "org.bluez.GattCharacteristic1")]
impl Characteristic {
    #[zbus(property, name = "UUID")]
    fn uuid(&self) -> String {
        self.uuid.clone()
    }
    #[zbus(property)]
    fn service(&self) -> OwnedObjectPath {
        self.service.clone()
    }
    #[zbus(property)]
    fn flags(&self) -> Vec<String> {
        self.flags.clone()
    }
    #[zbus(property)]
    fn value(&self) -> Vec<u8> {
        self.value.clone()
    }
    fn read_value(&self, options: HashMap<String, OwnedValue>) -> Vec<u8> {
        let offset = options
            .get("offset")
            .and_then(|v| u16::try_from(v).ok())
            .unwrap_or(0) as usize;
        self.value.get(offset..).unwrap_or_default().to_vec()
    }
    fn write_value(&mut self, value: Vec<u8>, _options: HashMap<String, OwnedValue>) {
        // Protocol Mode and the control point: the phone's choice is kept,
        // nothing else depends on it.
        if value.len() <= 8 {
            self.value = value;
        }
    }
    fn start_notify(&self) {
        self.notifying.starts.fetch_add(1, Ordering::Relaxed);
        self.notifying.on.store(true, Ordering::Relaxed);
    }
    fn stop_notify(&self) {
        self.notifying.on.store(false, Ordering::Relaxed);
    }
}

struct Descriptor {
    uuid: String,
    characteristic: OwnedObjectPath,
    value: Vec<u8>,
}
#[interface(name = "org.bluez.GattDescriptor1")]
impl Descriptor {
    #[zbus(property, name = "UUID")]
    fn uuid(&self) -> String {
        self.uuid.clone()
    }
    #[zbus(property)]
    fn characteristic(&self) -> OwnedObjectPath {
        self.characteristic.clone()
    }
    #[zbus(property)]
    fn flags(&self) -> Vec<String> {
        vec!["read".into()]
    }
    fn read_value(&self, _options: HashMap<String, OwnedValue>) -> Vec<u8> {
        self.value.clone()
    }
}

struct Advertisement {
    window: Window,
}
#[interface(name = "org.bluez.LEAdvertisement1")]
impl Advertisement {
    fn release(&self) {}
    #[zbus(property, name = "Type")]
    fn kind(&self) -> String {
        "peripheral".into()
    }
    #[zbus(property, name = "ServiceUUIDs")]
    fn service_uuids(&self) -> Vec<String> {
        vec![uuid(0x1812)]
    }
    /// A generic HID device: the phone lists a keyboard-and-mouse symbol.
    #[zbus(property)]
    fn appearance(&self) -> u16 {
        0x03C0
    }
    #[zbus(property)]
    fn local_name(&self) -> String {
        NAME.into()
    }
    /// Discoverable only while pairing is open; a phone paired before still
    /// finds and connects to the advertisement without the flag.
    #[zbus(property)]
    fn discoverable(&self) -> bool {
        self.window.is_open()
    }
}

/// Just Works pairing while pairing is open: in the window after the start,
/// or in the one after a phone starts to mirror to this receiver, which needs
/// the session's AirPlay PIN. Not for as long as it mirrors: a stranger in
/// radio range could pair then. Every request and answer goes to the
/// session's Bluetooth log.
struct Agent {
    window: Window,
    log: PathBuf,
}
impl Agent {
    fn note(&self, line: &str) {
        use std::io::Write;
        if let Ok(mut file) = fs::OpenOptions::new()
            .create(true)
            .append(true)
            .open(&self.log)
        {
            let _ = writeln!(file, "{:.3} {line}", now());
        }
    }
    fn allow(&self, request: &str, device: &OwnedObjectPath) -> fdo::Result<()> {
        if self.window.is_open() {
            self.note(&format!("{request} {}: accepted", device.as_str()));
            Ok(())
        } else {
            self.note(&format!(
                "{request} {}: refused, pairing is closed",
                device.as_str()
            ));
            Err(fdo::Error::AccessDenied(
                "Pair within two minutes after the iPhone starts to mirror to Tomacco".into(),
            ))
        }
    }
}
#[interface(name = "org.bluez.Agent1")]
impl Agent {
    fn release(&self) {
        self.note("agent released");
    }
    fn request_pin_code(&self, device: OwnedObjectPath) -> fdo::Result<String> {
        self.note(&format!("PIN requested by {}: refused", device.as_str()));
        Err(fdo::Error::NotSupported("no PIN".into()))
    }
    fn display_pin_code(&self, _device: OwnedObjectPath, _code: String) {}
    fn request_passkey(&self, device: OwnedObjectPath) -> fdo::Result<u32> {
        self.note(&format!(
            "passkey requested by {}: refused",
            device.as_str()
        ));
        Err(fdo::Error::NotSupported("no passkey".into()))
    }
    fn display_passkey(&self, _device: OwnedObjectPath, _passkey: u32, _entered: u16) {}
    fn request_confirmation(&self, device: OwnedObjectPath, _passkey: u32) -> fdo::Result<()> {
        self.allow("confirmation", &device)
    }
    fn request_authorization(&self, device: OwnedObjectPath) -> fdo::Result<()> {
        self.allow("authorization", &device)
    }
    fn authorize_service(&self, device: OwnedObjectPath, uuid: String) -> fdo::Result<()> {
        self.note(&format!("service {uuid} for {}: accepted", device.as_str()));
        Ok(())
    }
    fn cancel(&self) {
        self.note("pairing cancelled");
    }
}

/// The served pointer and keyboard. Reports go out only while the phone
/// listens to them.
pub struct Hid {
    rt: tokio::runtime::Runtime,
    connection: Connection,
    reports: HashMap<u8, (OwnedObjectPath, Arc<Notify>)>,
    buttons: u8,
    /// The last absolute report: iOS ignores one equal to the one before.
    last_point: Option<(u8, u16, u16)>,
}

impl Hid {
    /// Serves the device; `pairing` is whether a phone mirrors, and each
    /// mirror that starts opens pairing for PAIRING_WINDOW. `log` receives the
    /// pairing requests.
    pub fn start(pairing: Arc<AtomicBool>, log: PathBuf) -> Result<Hid> {
        let rt = tokio::runtime::Builder::new_multi_thread()
            .worker_threads(1)
            .enable_all()
            .build()?;
        let (connection, reports) = rt.block_on(serve(pairing, log))?;
        Ok(Hid {
            rt,
            connection,
            reports,
            buttons: 0,
            last_point: None,
        })
    }
    /// Whether the phone listens to the pointer, so input reaches it.
    pub fn listening(&self) -> bool {
        self.reports
            .get(&POINTER)
            .is_some_and(|(_, n)| n.on.load(Ordering::Relaxed))
    }
    /// How often the phone began to listen to the pointer.
    pub fn subscriptions(&self) -> u64 {
        self.reports
            .get(&POINTER)
            .map_or(0, |(_, n)| n.starts.load(Ordering::Relaxed))
    }
    /// Puts the phone's pointer at (x, y), 0..1 of the screen as the phone
    /// shows it, with `buttons` held. A press lands where the pointer was
    /// before the report, so a caller moves first and presses after a pause.
    pub fn point(&mut self, x: f64, y: f64, buttons: u8) -> Result<bool> {
        let (x, y) = (absolute(x), absolute(y));
        let report = nudged(self.last_point, (buttons & 7, x, y));
        self.last_point = Some(report);
        self.buttons = report.0;
        self.send(POINTER, point_report(report))
    }
    fn send(&self, id: u8, report: Vec<u8>) -> Result<bool> {
        let Some((at, notify)) = self.reports.get(&id) else {
            return Ok(false);
        };
        if !notify.on.load(Ordering::Relaxed) {
            return Ok(false);
        }
        let connection = self.connection.clone();
        let at = at.clone();
        self.rt.block_on(async move {
            let iface = connection
                .object_server()
                .interface::<_, Characteristic>(at)
                .await
                .map_err(bus)?;
            iface.get_mut().await.value = report;
            iface
                .get()
                .await
                .value_changed(iface.signal_emitter())
                .await
                .map_err(bus)
        })?;
        Ok(true)
    }
    pub fn keys(&mut self, modifiers: u8, key: u8) -> Result<bool> {
        let delivered = self.send(KEYBOARD, vec![modifiers, 0, key, 0, 0, 0, 0, 0])?;
        Ok(delivered && self.send(KEYBOARD, vec![0; 8])?)
    }
    pub fn consumer(&mut self, usage: u16) -> Result<bool> {
        let delivered = self.send(CONSUMER, usage.to_le_bytes().to_vec())?;
        Ok(delivered && self.send(CONSUMER, vec![0, 0])?)
    }
    /// A consumer key held over a keyboard key, such as the Globe key over
    /// C: consumer down, key down, key up, consumer up, one report per
    /// connection event (the order and the 8 ms are those of Jalrux's
    /// iphone-control, hid.py `fn` and PACE_MS, MIT). Whatever fails, every
    /// report goes out, so the keys are let go.
    pub fn chord(&mut self, usage: u16, key: u8) -> Result<bool> {
        const PACE: Duration = Duration::from_millis(8);
        let reports = [
            (CONSUMER, usage.to_le_bytes().to_vec()),
            (KEYBOARD, vec![0, 0, key, 0, 0, 0, 0, 0]),
            (KEYBOARD, vec![0; 8]),
            (CONSUMER, vec![0, 0]),
        ];
        let mut delivered = true;
        let mut failure = None;
        for (i, (id, report)) in reports.into_iter().enumerate() {
            if i > 0 {
                thread::sleep(PACE);
            }
            match self.send(id, report) {
                Ok(sent) => delivered &= sent,
                Err(e) => failure = failure.or(Some(e)),
            }
        }
        match failure {
            Some(e) => Err(e),
            None => Ok(delivered),
        }
    }
}

/// What AirPlay control needs of the served device, so that its pointer
/// logic runs against a recording fake in tests.
pub trait Link: Send {
    fn listening(&self) -> bool;
    fn subscriptions(&self) -> u64;
    fn point(&mut self, x: f64, y: f64, buttons: u8) -> Result<bool>;
    fn keys(&mut self, modifiers: u8, key: u8) -> Result<bool>;
    fn consumer(&mut self, usage: u16) -> Result<bool>;
    fn chord(&mut self, usage: u16, key: u8) -> Result<bool>;
}
impl Link for Hid {
    fn listening(&self) -> bool {
        Hid::listening(self)
    }
    fn subscriptions(&self) -> u64 {
        Hid::subscriptions(self)
    }
    fn point(&mut self, x: f64, y: f64, buttons: u8) -> Result<bool> {
        Hid::point(self, x, y, buttons)
    }
    fn keys(&mut self, modifiers: u8, key: u8) -> Result<bool> {
        Hid::keys(self, modifiers, key)
    }
    fn consumer(&mut self, usage: u16) -> Result<bool> {
        Hid::consumer(self, usage)
    }
    fn chord(&mut self, usage: u16, key: u8) -> Result<bool> {
        Hid::chord(self, usage, key)
    }
}
impl Drop for Hid {
    fn drop(&mut self) {
        let connection = self.connection.clone();
        let _ = self.rt.block_on(async move {
            tokio::time::timeout(Duration::from_secs(2), async {
                for (iface, method, at) in [
                    (
                        "org.bluez.LEAdvertisingManager1",
                        "UnregisterAdvertisement",
                        ADVERTISEMENT,
                    ),
                    ("org.bluez.GattManager1", "UnregisterApplication", APP),
                ] {
                    if let Ok(adapter) = adapter(&connection).await {
                        let _ = connection
                            .call_method(
                                Some("org.bluez"),
                                adapter.as_str(),
                                Some(iface),
                                method,
                                &(path(at),),
                            )
                            .await;
                    }
                }
                let _ = connection
                    .call_method(
                        Some("org.bluez"),
                        "/org/bluez",
                        Some("org.bluez.AgentManager1"),
                        "UnregisterAgent",
                        &(path(AGENT),),
                    )
                    .await;
            })
            .await
        });
    }
}

/// 0..1 of the screen to the absolute pointer's 0..32767.
fn absolute(v: f64) -> u16 {
    if v.is_finite() {
        (v.clamp(0.0, 1.0) * ABS_MAX).round() as u16
    } else {
        0
    }
}
/// The report to send for `next`: one unit aside when it equals the last,
/// since iOS drops a repeated absolute report.
fn nudged(last: Option<(u8, u16, u16)>, next: (u8, u16, u16)) -> (u8, u16, u16) {
    if last != Some(next) {
        return next;
    }
    let (b, x, y) = next;
    (b, if x < ABS_MAX as u16 { x + 1 } else { x - 1 }, y)
}
fn point_report((buttons, x, y): (u8, u16, u16)) -> Vec<u8> {
    let (x, y) = (x.to_le_bytes(), y.to_le_bytes());
    vec![buttons & 7, x[0], x[1], y[0], y[1]]
}
fn mouse(buttons: u8, dx: i32, dy: i32, wheel: i8) -> Vec<u8> {
    let x = (dx as i16).to_le_bytes();
    let y = (dy as i16).to_le_bytes();
    vec![buttons & 7, x[0], x[1], y[0], y[1], wheel as u8]
}

/// The first powered Bluetooth adapter BlueZ manages.
async fn adapter(connection: &Connection) -> Result<OwnedObjectPath> {
    let manager = fdo::ObjectManagerProxy::builder(connection)
        .destination("org.bluez")
        .path("/")
        .build()
        .await
        .map_err(bus)?;
    let objects = manager
        .get_managed_objects()
        .await
        .map_err(|e| bus(e.into()))?;
    let mut adapters: Vec<_> = objects
        .iter()
        .filter_map(|(at, ifaces)| {
            ifaces.get("org.bluez.Adapter1").map(|props| {
                (
                    at.clone(),
                    props
                        .get("Powered")
                        .and_then(|v| bool::try_from(v).ok())
                        .unwrap_or(false),
                )
            })
        })
        .collect();
    adapters.sort_by(|a, b| a.0.as_str().cmp(b.0.as_str()));
    match adapters.iter().find(|(_, powered)| *powered) {
        Some((at, _)) => Ok(at.clone()),
        None if adapters.is_empty() => Err(err("No Bluetooth adapter found")),
        None => Err(err("Bluetooth is off: turn it on to control the phone")),
    }
}

fn log_line(log: &Path, line: &str) {
    use std::io::Write;
    if let Ok(mut file) = fs::OpenOptions::new().create(true).append(true).open(log) {
        let _ = writeln!(file, "{:.3} {line}", now());
    }
}
async fn serve(
    pairing: Arc<AtomicBool>,
    log: PathBuf,
) -> Result<(Connection, HashMap<u8, (OwnedObjectPath, Arc<Notify>)>)> {
    let log_path = log.clone();
    let connection = Connection::system().await.map_err(bus)?;
    let adapter = adapter(&connection).await?;
    let server = connection.object_server();
    server.at(APP, fdo::ObjectManager).await.map_err(bus)?;
    let mut reports = HashMap::new();
    // (service UUID, [(characteristic UUID, flags, value, report reference)])
    type CharacteristicSpec<'a> = (u16, &'a [&'a str], Vec<u8>, Option<[u8; 2]>);
    let services: [(u16, Vec<CharacteristicSpec<'_>>); 3] = [
        (
            0x180A,
            vec![(
                0x2A50,
                &["read"],
                vec![0x02, 0x6B, 0x1D, 0x46, 0x02, 0x01, 0x00],
                None,
            )],
        ),
        (0x180F, vec![(0x2A19, &["read", "notify"], vec![100], None)]),
        (
            0x1812,
            vec![
                (0x2A4A, &["read"], vec![0x11, 0x01, 0x00, 0x02], None),
                (0x2A4B, &["encrypt-read"], REPORT_MAP.to_vec(), None),
                (0x2A4C, &["write-without-response"], vec![0], None),
                (0x2A4E, &["read", "write-without-response"], vec![1], None),
                (
                    0x2A4D,
                    &["encrypt-read", "notify"],
                    mouse(0, 0, 0, 0),
                    Some([MOUSE, 1]),
                ),
                (
                    0x2A4D,
                    &["encrypt-read", "notify"],
                    vec![0; 8],
                    Some([KEYBOARD, 1]),
                ),
                (
                    0x2A4D,
                    &["encrypt-read", "notify"],
                    vec![0, 0],
                    Some([CONSUMER, 1]),
                ),
                (
                    0x2A4D,
                    &["encrypt-read", "notify"],
                    vec![0; 5],
                    Some([POINTER, 1]),
                ),
            ],
        ),
    ];
    for (s, (service_uuid, characteristics)) in services.into_iter().enumerate() {
        let service_path = path(&format!("{APP}/service{s}"));
        server
            .at(
                &service_path,
                Service {
                    uuid: uuid(service_uuid),
                },
            )
            .await
            .map_err(bus)?;
        for (c, (char_uuid, flags, value, reference)) in characteristics.into_iter().enumerate() {
            let char_path = path(&format!("{}/char{c}", service_path.as_str()));
            let notifying = Arc::new(Notify::default());
            server
                .at(
                    &char_path,
                    Characteristic {
                        uuid: uuid(char_uuid),
                        service: service_path.clone(),
                        flags: flags.iter().map(|f| f.to_string()).collect(),
                        value,
                        notifying: notifying.clone(),
                    },
                )
                .await
                .map_err(bus)?;
            if let Some(reference) = reference {
                server
                    .at(
                        format!("{}/desc0", char_path.as_str()),
                        Descriptor {
                            uuid: uuid(0x2908),
                            characteristic: char_path.clone(),
                            value: reference.to_vec(),
                        },
                    )
                    .await
                    .map_err(bus)?;
                reports.insert(reference[0], (char_path.clone(), notifying));
            }
        }
    }
    let window = Window::open_for(PAIRING_WINDOW);
    server
        .at(
            ADVERTISEMENT,
            Advertisement {
                window: window.clone(),
            },
        )
        .await
        .map_err(bus)?;
    server
        .at(
            AGENT,
            Agent {
                window: window.clone(),
                log: log.clone(),
            },
        )
        .await
        .map_err(bus)?;
    let no_options: HashMap<&str, Variant> = HashMap::new();
    connection
        .call_method(
            Some("org.bluez"),
            "/org/bluez",
            Some("org.bluez.AgentManager1"),
            "RegisterAgent",
            &(
                ObjectPath::try_from(AGENT).expect("valid static AGENT path"),
                "NoInputNoOutput",
            ),
        )
        .await
        .map_err(bus)?;
    // The default agent answers the phone's pairing; another one may be default
    // again later, which keeps pairing in its hands.
    let default = connection
        .call_method(
            Some("org.bluez"),
            "/org/bluez",
            Some("org.bluez.AgentManager1"),
            "RequestDefaultAgent",
            &(ObjectPath::try_from(AGENT).expect("valid static AGENT path"),),
        )
        .await;
    log_line(
        &log_path,
        &format!(
            "default agent: {}",
            default
                .map(|_| "Tomacco".to_string())
                .unwrap_or_else(|e| format!("refused ({})", bus(e).message))
        ),
    );
    // What decides whether the phone may pair at all.
    {
        let properties = fdo::PropertiesProxy::builder(&connection)
            .destination("org.bluez")
            .path(adapter.as_str());
        if let Ok(proxy) = properties.build().await {
            if let Ok(name) = zbus::names::InterfaceName::try_from("org.bluez.Adapter1") {
                if let Ok(all) = proxy.get_all(name).await {
                    let mut shown: Vec<String> = [
                        "Address",
                        "Alias",
                        "Powered",
                        "Pairable",
                        "PairableTimeout",
                        "Discoverable",
                        "Roles",
                    ]
                    .iter()
                    .filter_map(|key| all.get(*key).map(|v| format!("{key}={v:?}")))
                    .collect();
                    shown.sort();
                    log_line(
                        &log_path,
                        &format!("adapter {}: {}", adapter.as_str(), shown.join(" ")),
                    );
                }
            }
        }
    }
    connection
        .call_method(
            Some("org.bluez"),
            adapter.as_str(),
            Some("org.bluez.GattManager1"),
            "RegisterApplication",
            &(
                ObjectPath::try_from(APP).expect("valid static APP path"),
                &no_options,
            ),
        )
        .await
        .map_err(bus)?;
    connection
        .call_method(
            Some("org.bluez"),
            adapter.as_str(),
            Some("org.bluez.LEAdvertisingManager1"),
            "RegisterAdvertisement",
            &(
                ObjectPath::try_from(ADVERTISEMENT).expect("valid static ADVERTISEMENT path"),
                &no_options,
            ),
        )
        .await
        .map_err(bus)?;
    // BlueZ ends pairability after PairableTimeout, and then the kernel refuses
    // a phone before any agent hears of it. A mirror that starts makes the
    // adapter pairable again, for that timeout, and opens the window.
    let watch = connection.clone();
    let at = adapter.clone();
    tokio::spawn(async move {
        let mut was = false;
        let mut discoverable = true;
        loop {
            let now = pairing.load(Ordering::Relaxed);
            if now && !was {
                window.reopen();
                let set = watch
                    .call_method(
                        Some("org.bluez"),
                        at.as_str(),
                        Some("org.freedesktop.DBus.Properties"),
                        "Set",
                        &("org.bluez.Adapter1", "Pairable", Variant::from(true)),
                    )
                    .await;
                log_line(
                    &log_path,
                    &format!(
                        "mirror started: pairable {}",
                        set.map(|_| "on".to_string())
                            .unwrap_or_else(|e| format!("not set ({})", bus(e).message))
                    ),
                );
            }
            was = now;
            // BlueZ reads the advertisement when it is registered: register it
            // again when the window opens or closes, with or without the flag.
            if window.is_open() != discoverable {
                discoverable = window.is_open();
                for method in ["UnregisterAdvertisement", "RegisterAdvertisement"] {
                    let call = if method == "RegisterAdvertisement" {
                        watch
                            .call_method(
                                Some("org.bluez"),
                                at.as_str(),
                                Some("org.bluez.LEAdvertisingManager1"),
                                method,
                                &(path(ADVERTISEMENT), HashMap::<&str, Variant>::new()),
                            )
                            .await
                    } else {
                        watch
                            .call_method(
                                Some("org.bluez"),
                                at.as_str(),
                                Some("org.bluez.LEAdvertisingManager1"),
                                method,
                                &(path(ADVERTISEMENT),),
                            )
                            .await
                    };
                    if let Err(e) = call {
                        log_line(&log_path, &format!("{method}: {}", bus(e).message));
                    }
                }
                log_line(
                    &log_path,
                    if discoverable {
                        "pairing open: discoverable"
                    } else {
                        "pairing closed: not discoverable, pairing refused"
                    },
                );
            }
            tokio::time::sleep(Duration::from_millis(500)).await;
        }
    });
    Ok((connection, reports))
}

/// The HID keyboard usage and shift state of a character on a US layout,
/// the layout the phone assumes unless its hardware keyboard is set otherwise.
pub fn usage(c: char) -> Option<(u8, bool)> {
    const SHIFTED: &str = "!@#$%^&*()";
    Some(match c {
        'a'..='z' => (0x04 + (c as u8 - b'a'), false),
        'A'..='Z' => (0x04 + (c as u8 - b'A'), true),
        '1'..='9' => (0x1E + (c as u8 - b'1'), false),
        '0' => (0x27, false),
        '\n' => (0x28, false),
        '\u{8}' => (0x2A, false),
        '\t' => (0x2B, false),
        ' ' => (0x2C, false),
        '-' => (0x2D, false),
        '_' => (0x2D, true),
        '=' => (0x2E, false),
        '+' => (0x2E, true),
        '[' => (0x2F, false),
        '{' => (0x2F, true),
        ']' => (0x30, false),
        '}' => (0x30, true),
        '\\' => (0x31, false),
        '|' => (0x31, true),
        ';' => (0x33, false),
        ':' => (0x33, true),
        '\'' => (0x34, false),
        '"' => (0x34, true),
        '`' => (0x35, false),
        '~' => (0x35, true),
        ',' => (0x36, false),
        '<' => (0x36, true),
        '.' => (0x37, false),
        '>' => (0x37, true),
        '/' => (0x38, false),
        '?' => (0x38, true),
        _ => {
            let at = SHIFTED.find(c)?;
            (if at == 9 { 0x27 } else { 0x1E + at as u8 }, true)
        }
    })
}

/// The HID keyboard usage (USB HID Usage Tables, page 7) of a physical key,
/// from its Linux evdev code (linux/input-event-codes.h). The phone then types
/// what its own hardware-keyboard layout puts on that key, as the PC does, so
/// a German keyboard types z, y and umlauts when the phone's layout is German.
/// The report map's key array ends at usage 0x65, which phones that paired
/// keep, so keys beyond it (F13 and up, media keys) have no usage here.
/// Modifiers give 0xE0..0xE7, which go into the report's modifier byte.
pub fn evdev_usage(code: u16) -> Option<u8> {
    Some(match code {
        1 => 0x29,                         // KEY_ESC
        2..=10 => 0x1E + (code - 2) as u8, // KEY_1..KEY_9
        11 => 0x27,                        // KEY_0
        12 => 0x2D,                        // KEY_MINUS
        13 => 0x2E,                        // KEY_EQUAL
        14 => 0x2A,                        // KEY_BACKSPACE
        15 => 0x2B,                        // KEY_TAB
        16 => 0x14,                        // KEY_Q
        17 => 0x1A,                        // KEY_W
        18 => 0x08,                        // KEY_E
        19 => 0x15,                        // KEY_R
        20 => 0x17,                        // KEY_T
        21 => 0x1C,                        // KEY_Y
        22 => 0x18,                        // KEY_U
        23 => 0x0C,                        // KEY_I
        24 => 0x12,                        // KEY_O
        25 => 0x13,                        // KEY_P
        26 => 0x2F,                        // KEY_LEFTBRACE
        27 => 0x30,                        // KEY_RIGHTBRACE
        28 => 0x28,                        // KEY_ENTER
        29 => 0xE0,                        // KEY_LEFTCTRL
        30 => 0x04,                        // KEY_A
        31 => 0x16,                        // KEY_S
        32 => 0x07,                        // KEY_D
        33 => 0x09,                        // KEY_F
        34 => 0x0A,                        // KEY_G
        35 => 0x0B,                        // KEY_H
        36 => 0x0D,                        // KEY_J
        37 => 0x0E,                        // KEY_K
        38 => 0x0F,                        // KEY_L
        39 => 0x33,                        // KEY_SEMICOLON
        40 => 0x34,                        // KEY_APOSTROPHE
        41 => 0x35,                        // KEY_GRAVE
        42 => 0xE1,                        // KEY_LEFTSHIFT
        // The key beside Enter: HID 0x31 on ANSI and 0x32 (Non-US #) on ISO
        // boards both arrive as KEY_BACKSLASH (hid-input.c maps both to it).
        // 0x31 is sent for both, on the assumption that iOS layouts put the
        // same character on the two usages, as Apple keyboards have only one.
        43 => 0x31,                          // KEY_BACKSLASH
        44 => 0x1D,                          // KEY_Z
        45 => 0x1B,                          // KEY_X
        46 => 0x06,                          // KEY_C
        47 => 0x19,                          // KEY_V
        48 => 0x05,                          // KEY_B
        49 => 0x11,                          // KEY_N
        50 => 0x10,                          // KEY_M
        51 => 0x36,                          // KEY_COMMA
        52 => 0x37,                          // KEY_DOT
        53 => 0x38,                          // KEY_SLASH
        54 => 0xE5,                          // KEY_RIGHTSHIFT
        55 => 0x55,                          // KEY_KPASTERISK
        56 => 0xE2,                          // KEY_LEFTALT
        57 => 0x2C,                          // KEY_SPACE
        58 => 0x39,                          // KEY_CAPSLOCK
        59..=68 => 0x3A + (code - 59) as u8, // KEY_F1..KEY_F10
        69 => 0x53,                          // KEY_NUMLOCK
        70 => 0x47,                          // KEY_SCROLLLOCK
        71 => 0x5F,                          // KEY_KP7
        72 => 0x60,                          // KEY_KP8
        73 => 0x61,                          // KEY_KP9
        74 => 0x56,                          // KEY_KPMINUS
        75 => 0x5C,                          // KEY_KP4
        76 => 0x5D,                          // KEY_KP5
        77 => 0x5E,                          // KEY_KP6
        78 => 0x57,                          // KEY_KPPLUS
        79 => 0x59,                          // KEY_KP1
        80 => 0x5A,                          // KEY_KP2
        81 => 0x5B,                          // KEY_KP3
        82 => 0x62,                          // KEY_KP0
        83 => 0x63,                          // KEY_KPDOT
        86 => 0x64,                          // KEY_102ND, the ISO key beside left Shift
        87 => 0x44,                          // KEY_F11
        88 => 0x45,                          // KEY_F12
        96 => 0x58,                          // KEY_KPENTER
        97 => 0xE4,                          // KEY_RIGHTCTRL
        98 => 0x54,                          // KEY_KPSLASH
        99 => 0x46,                          // KEY_SYSRQ (Print)
        100 => 0xE6,                         // KEY_RIGHTALT (AltGr)
        102 => 0x4A,                         // KEY_HOME
        103 => 0x52,                         // KEY_UP
        104 => 0x4B,                         // KEY_PAGEUP
        105 => 0x50,                         // KEY_LEFT
        106 => 0x4F,                         // KEY_RIGHT
        107 => 0x4D,                         // KEY_END
        108 => 0x51,                         // KEY_DOWN
        109 => 0x4E,                         // KEY_PAGEDOWN
        110 => 0x49,                         // KEY_INSERT
        111 => 0x4C,                         // KEY_DELETE
        119 => 0x48,                         // KEY_PAUSE
        125 => 0xE3,                         // KEY_LEFTMETA
        126 => 0xE7,                         // KEY_RIGHTMETA
        127 => 0x65,                         // KEY_COMPOSE (Menu)
        _ => return None,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn reports_and_keys_have_the_layout_the_descriptor_names() {
        // Report 1: buttons, X and Y as little-endian 16-bit, wheel.
        assert_eq!(mouse(1, -2, 300, -1), vec![1, 0xFE, 0xFF, 0x2C, 0x01, 0xFF]);
        assert_eq!(mouse(0xFF, 0, 0, 0)[0], 7);
        assert_eq!(usage('a'), Some((0x04, false)));
        assert_eq!(usage('Z'), Some((0x1D, true)));
        assert_eq!(usage('1'), Some((0x1E, false)));
        assert_eq!(usage('!'), Some((0x1E, true)));
        assert_eq!(usage(')'), Some((0x27, true)));
        assert_eq!(usage('?'), Some((0x38, true)));
        assert_eq!(usage('ü'), None);
        // The descriptor's collections close.
        let opens = REPORT_MAP
            .windows(2)
            .filter(|w| w == &[0xA1, 0x01] || w == &[0xA1, 0x00])
            .count();
        let closes = REPORT_MAP.iter().filter(|b| **b == 0xC0).count();
        assert_eq!(opens, closes);
    }
    #[test]
    fn pairing_is_refused_once_its_window_closes_and_a_mirror_start_reopens_it() {
        let dir = tempfile::tempdir().unwrap();
        let log = dir.path().join("bluetooth.log");
        let device = path("/org/bluez/hci0/dev_00_11_22_33_44_55");
        let window = Window::open_for(Duration::ZERO);
        let agent = Agent {
            window: window.clone(),
            log: log.clone(),
        };
        let advertisement = Advertisement {
            window: window.clone(),
        };
        // Closed: neither discoverable nor pairable, also while a phone mirrors.
        assert!(!advertisement.discoverable());
        assert!(agent.request_authorization(device.clone()).is_err());
        assert!(agent.request_confirmation(device.clone(), 0).is_err());
        // A mirror that starts opens it for the window.
        window.reopen();
        assert!(advertisement.discoverable());
        assert!(agent.request_authorization(device.clone()).is_ok());
        assert!(agent.request_confirmation(device.clone(), 0).is_ok());
        // A PIN or passkey is never answered.
        assert!(agent.request_pin_code(device.clone()).is_err());
        let text = fs::read_to_string(&log).unwrap();
        assert!(text.contains("refused, pairing is closed"), "{text}");
        assert!(text.contains("accepted"), "{text}");
    }
    #[test]
    fn each_subscription_of_the_phone_is_counted() {
        let notify = Arc::new(Notify::default());
        let report = Characteristic {
            uuid: uuid(0x2A4D),
            service: path(APP),
            flags: vec![],
            value: vec![],
            notifying: notify.clone(),
        };
        report.start_notify();
        report.stop_notify();
        assert!(!notify.on.load(Ordering::Relaxed));
        // A reconnect subscribes again: the count tells it from the same subscription.
        report.start_notify();
        assert!(notify.on.load(Ordering::Relaxed));
        assert_eq!(notify.starts.load(Ordering::Relaxed), 2);
    }
    #[test]
    fn the_absolute_pointer_spans_the_screen_and_is_never_repeated() {
        assert_eq!(absolute(0.0), 0);
        assert_eq!(absolute(1.0), 32767);
        assert_eq!(absolute(0.5), 16384);
        assert_eq!(absolute(-3.0), 0);
        assert_eq!(absolute(7.0), 32767);
        assert_eq!(absolute(f64::NAN), 0);
        // Report 4: buttons, then X and Y as little-endian 16-bit.
        assert_eq!(
            point_report((1, 0x1234, 32767)),
            vec![1, 0x34, 0x12, 0xFF, 0x7F]
        );
        assert_eq!(point_report((0xFF, 0, 0))[0], 7);
        assert_eq!(nudged(None, (0, 10, 10)), (0, 10, 10));
        assert_eq!(nudged(Some((0, 10, 10)), (1, 10, 10)), (1, 10, 10));
        assert_eq!(nudged(Some((1, 10, 10)), (1, 10, 10)), (1, 11, 10));
        assert_eq!(nudged(Some((1, 32767, 0)), (1, 32767, 0)), (1, 32766, 0));
        // The descriptor names report 4.
        assert!(REPORT_MAP.windows(2).any(|w| w == [0x85, POINTER]));
    }
    #[test]
    fn physical_keys_map_to_their_hid_usages() {
        // Letters off the alphabetical run, where a character map would swap
        // Y and Z for a German layout.
        assert_eq!(evdev_usage(16), Some(0x14)); // Q
        assert_eq!(evdev_usage(21), Some(0x1C)); // Y
        assert_eq!(evdev_usage(44), Some(0x1D)); // Z
        assert_eq!(evdev_usage(30), Some(0x04)); // A
        assert_eq!(evdev_usage(50), Some(0x10)); // M
        assert_eq!(evdev_usage(2), Some(0x1E)); // 1
        assert_eq!(evdev_usage(10), Some(0x26)); // 9
        assert_eq!(evdev_usage(11), Some(0x27)); // 0
        // The keys a German board has umlauts and the ISO key on.
        assert_eq!(evdev_usage(39), Some(0x33)); // Ö
        assert_eq!(evdev_usage(40), Some(0x34)); // Ä
        assert_eq!(evdev_usage(26), Some(0x2F)); // Ü
        assert_eq!(evdev_usage(43), Some(0x31));
        assert_eq!(evdev_usage(86), Some(0x64));
        assert_eq!(evdev_usage(59), Some(0x3A)); // F1
        assert_eq!(evdev_usage(68), Some(0x43)); // F10
        assert_eq!(evdev_usage(87), Some(0x44)); // F11
        assert_eq!(evdev_usage(88), Some(0x45)); // F12
        assert_eq!(evdev_usage(1), Some(0x29));
        assert_eq!(evdev_usage(14), Some(0x2A));
        assert_eq!(evdev_usage(15), Some(0x2B));
        assert_eq!(evdev_usage(28), Some(0x28));
        assert_eq!(evdev_usage(57), Some(0x2C));
        assert_eq!(evdev_usage(102), Some(0x4A)); // Home, Pos1
        assert_eq!(evdev_usage(107), Some(0x4D)); // End
        let arrows: Vec<_> = [103, 108, 105, 106].map(evdev_usage).into();
        assert_eq!(arrows, [Some(0x52), Some(0x51), Some(0x50), Some(0x4F)]);
        let modifiers: Vec<_> = [29, 42, 56, 125, 97, 54, 100, 126].map(evdev_usage).into();
        assert_eq!(modifiers, (0xE0..=0xE7).map(Some).collect::<Vec<_>>());
        // Nothing beyond the descriptor's key range of 0..0x65.
        assert_eq!(evdev_usage(0), None);
        assert_eq!(evdev_usage(183), None); // F13
        assert_eq!(evdev_usage(113), None); // Mute
        for code in 0..1024 {
            if let Some(usage) = evdev_usage(code) {
                assert!(usage <= 0x65 || (0xE0..=0xE7).contains(&usage), "{code}");
            }
        }
    }
}
