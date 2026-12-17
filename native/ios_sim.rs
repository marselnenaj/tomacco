//! Linux-native Apple Simulator integration powered out-of-process by
//! GPL-3.0-or-later `x86sim` (https://github.com/x86sim/x86sim), plus
//! clean-room host performance optimizations:
//! - Persistent 4 GiB Vulkan shader cache (Mesa RADV/ANV & NVIDIA)
//! - Zero-CPU Linux cgroup v2 freeze / sub-50 ms thaw for booted simulators
//! - Direct `sim.env` / `SIMFB` ring / `simhid.sock` discovery for zero-copy
//!   native Qt live view (`native/runtime/sim.rs`)
//! - Host portability diagnostics (AMD `/dev/udmabuf`, NVIDIA host memory,
//!   Intel ANV, headless lavapipe, zram, cgroup v2)
//!
//! Nothing from Apple ships with Tomacco. Users fetch official simulator
//! runtimes themselves and supply their own `Xcode.xip` for `SimulatorHID`,
//! `CoreSimulatorBridge` and the Swift/iOS SDK.
use crate::{core::*, jobs, toolchain as tc};
use serde_json::{Value, json};
use sha2::{Digest, Sha256};
use std::{
    collections::BTreeMap,
    fs::{self, File, OpenOptions},
    io::Read,
    os::unix::fs::{MetadataExt, PermissionsExt},
    path::{Path, PathBuf},
    thread,
    time::{Duration, Instant},
};

/// Canonical device ID prefix for Linux-native Apple simulators across
/// `device.list`, `runtime.start`, `screen.*`, and `project.run`.
pub const DEVICE_PREFIX: &str = "sim:";

/// Pinned upstream GPL-3.0-or-later x86sim AppImage release and SHA-256 digest.
pub const PINNED_TAG: &str = "v0.12.8";
pub const PINNED_ASSET: &str = "x86sim-0.12.8-x86_64.AppImage";
pub const PINNED_SHA256: &str = "d1ee66be7da474227a14afb88a77461f28aa040d65aadba1266ac3da1b15e7fa";
pub const RELEASE_URL_BASE: &str = "https://github.com/x86sim/x86sim/releases/download";

const X86SIM_INSTALL_REMEDY: &str = "Install x86sim with ios.sim.install (pinned GPL-3.0-or-later AppImage), or set TOMACCO_X86SIM to an installed x86sim binary";

/// Strip `sim:` prefix if present and validate a simulator name.
pub fn device_name(raw: &str) -> Result<String> {
    let trimmed = raw.strip_prefix(DEVICE_PREFIX).unwrap_or(raw).trim();
    identifier(
        trimmed,
        "simulator name",
        Some(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,63}"),
    )?;
    Ok(trimmed.to_string())
}

pub fn is_sim_device(device: &str) -> bool {
    device.starts_with(DEVICE_PREFIX) && device.len() > DEVICE_PREFIX.len()
}

pub fn canonical_id(name: &str) -> String {
    format!("{DEVICE_PREFIX}{name}")
}

/// Directory inside Tomacco's data home where managed x86sim AppImages live.
pub fn managed_dir() -> Result<PathBuf> {
    Ok(home()?.join("x86sim"))
}

/// Directory storing frozen cgroup v2 records per simulator.
fn frozen_dir() -> Result<PathBuf> {
    let dir = home()?.join("ios-sim-frozen");
    private_dir(&dir)?;
    Ok(dir)
}

/// Persistent 4 GiB Vulkan shader cache directory shared across simulator runs
/// so Metal-over-Vulkan pipelines stay warm across boots and restarts.
pub fn shader_cache_dir() -> Result<PathBuf> {
    let base = std::env::var_os("XDG_CACHE_HOME")
        .filter(|v| !v.is_empty())
        .map(PathBuf::from)
        .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".cache")))
        .unwrap_or_else(|| PathBuf::from("/tmp"));
    let dir = base.join("tomacco").join("vulkan-shaders");
    fs::create_dir_all(&dir)?;
    Ok(dir)
}

/// Where x86sim keeps its user data (`$XDG_DATA_HOME/x86sim` or `~/.local/share/x86sim`).
pub fn x86sim_data_dir() -> PathBuf {
    if let Some(dir) = std::env::var_os("X86SIM_HOME").filter(|v| !v.is_empty()) {
        return PathBuf::from(dir);
    }
    if let Some(dir) = std::env::var_os("XDG_DATA_HOME").filter(|v| !v.is_empty()) {
        return PathBuf::from(dir).join("x86sim");
    }
    std::env::var_os("HOME")
        .map(|h| PathBuf::from(h).join(".local/share/x86sim"))
        .unwrap_or_else(|| PathBuf::from("/tmp/x86sim"))
}

/// Locate the x86sim binary:
/// 1. `TOMACCO_X86SIM` environment override (for tests or custom builds)
/// 2. Managed install in `~/.local/share/tomacco/x86sim/current`
/// 3. `x86sim` on `PATH`
pub fn find_binary() -> Result<Option<PathBuf>> {
    if let Some(env_path) = std::env::var_os("TOMACCO_X86SIM").filter(|v| !v.is_empty()) {
        let p = PathBuf::from(env_path);
        if tc::executable(&p) {
            return Ok(Some(p));
        }
    }
    let managed = managed_dir()?.join("current");
    if tc::executable(&managed) {
        return Ok(Some(managed));
    }
    if let Some(found) = tc::find_optional("x86sim")? {
        return Ok(Some(PathBuf::from(found)));
    }
    Ok(None)
}

pub fn require_binary() -> Result<PathBuf> {
    find_binary()?.ok_or_else(|| {
        Error::new("ios_sim_missing", "x86sim is not installed").remedy(X86SIM_INSTALL_REMEDY)
    })
}

/// Whether FUSE is usable for direct AppImage execution (else use
/// `APPIMAGE_EXTRACT_AND_RUN=1` automatically so containers and FUSE-less hosts work).
fn has_usable_fuse() -> bool {
    let fuse = Path::new("/dev/fuse");
    if !fuse.exists() {
        return false;
    }
    OpenOptions::new().read(true).write(true).open(fuse).is_ok()
}

/// Environment overrides applied to every x86sim invocation:
/// - Persistent 4 GiB Mesa (RADV/ANV) + NVIDIA Vulkan shader cache
/// - Automatic `APPIMAGE_EXTRACT_AND_RUN=1` fallback when `/dev/fuse` is unavailable
/// - Optional GPU selector (`X86SIM_GPU`)
pub fn tuned_env(gpu: Option<&str>) -> Result<Vec<(String, String)>> {
    let mut env = Vec::new();
    if let Ok(cache) = shader_cache_dir() {
        let cache_str = cache.to_string_lossy().into_owned();
        let nv_dir = cache.join("nvidia");
        let _ = fs::create_dir_all(&nv_dir);
        env.push(("MESA_SHADER_CACHE_DISABLE".into(), "false".into()));
        env.push(("MESA_SHADER_CACHE_DIR".into(), cache_str));
        env.push(("MESA_SHADER_CACHE_MAX_SIZE".into(), "4G".into()));
        env.push(("__GL_SHADER_DISK_CACHE".into(), "1".into()));
        env.push(("__GL_SHADER_DISK_CACHE_SIZE".into(), "4294967296".into()));
        env.push((
            "__GL_SHADER_DISK_CACHE_PATH".into(),
            nv_dir.to_string_lossy().into_owned(),
        ));
    }
    if !has_usable_fuse() {
        env.push(("APPIMAGE_EXTRACT_AND_RUN".into(), "1".into()));
    }
    if let Some(sel) = gpu.map(str::trim).filter(|g| !g.is_empty() && *g != "auto") {
        env.push(("X86SIM_GPU".into(), sel.to_string()));
    }
    // Include user-local Swift runtime library dirs (e.g. swiftly) so dynamically
    // linked xtool binaries always resolve libswiftCore.so cleanly.
    let mut extra_libs: Vec<String> = Vec::new();
    if let Some(h) = std::env::var_os("HOME").map(PathBuf::from) {
        let swiftly = h.join(".local/share/swiftly/toolchains");
        if let Ok(entries) = fs::read_dir(&swiftly) {
            let mut dirs: Vec<PathBuf> = entries
                .flatten()
                .map(|e| e.path().join("usr/lib/swift/linux"))
                .filter(|p| p.join("libswiftCore.so").is_file())
                .collect();
            dirs.sort();
            if let Some(latest) = dirs.pop() {
                extra_libs.push(latest.to_string_lossy().into_owned());
            }
        }
    }
    if !extra_libs.is_empty() {
        if let Ok(existing) = std::env::var("LD_LIBRARY_PATH") {
            if !existing.is_empty() {
                extra_libs.push(existing);
            }
        }
        env.push(("LD_LIBRARY_PATH".into(), extra_libs.join(":")));
    }
    Ok(env)
}

/// Execute x86sim with tuned environment and bounded timeout.
pub fn run_x86sim(args: &[&str], timeout: u64, check: bool, gpu: Option<&str>) -> Result {
    let bin = require_binary()?;
    let mut argv_vec = Vec::with_capacity(args.len() + 1);
    argv_vec.push(bin.to_string_lossy().into_owned());
    for arg in args {
        argv_vec.push((*arg).to_string());
    }
    let env_owned = tuned_env(gpu)?;
    let env_refs: Vec<(&str, &str)> = env_owned
        .iter()
        .map(|(k, v)| (k.as_str(), v.as_str()))
        .collect();
    tc::run_with_env(&argv_vec, timeout, None, check, &env_refs)
}

fn parse_json_stdout(reply: &Value, context: &str) -> Result<Value> {
    let raw = s(reply, "stdout").trim();
    if raw.is_empty() {
        return Err(Error::new(
            "ios_sim_failed",
            format!("{context} returned no JSON output"),
        )
        .details(json!({"stderr": s(reply, "stderr"), "exit_code": reply["exit_code"]})));
    }
    // Some x86sim commands emit informational lines before the JSON object.
    if let Ok(parsed) = serde_json::from_str::<Value>(raw) {
        return Ok(parsed);
    }
    if let Some(pos) = raw.find('{').or_else(|| raw.find('[')) {
        if let Ok(parsed) = serde_json::from_str::<Value>(&raw[pos..]) {
            return Ok(parsed);
        }
    }
    Err(Error::new(
        "ios_sim_failed",
        format!("{context} did not return valid JSON"),
    )
    .details(
        json!({"stdout": raw.chars().take(4000).collect::<String>(), "stderr": s(reply, "stderr")}),
    ))
}

/// Probe host capabilities specifically relevant for fast zero-VM iOS simulators.
pub fn host_readiness() -> Value {
    let arch = std::env::consts::ARCH;
    let supported = cfg!(target_os = "linux") && arch == "x86_64";
    let udmabuf = Path::new("/dev/udmabuf").exists()
        && OpenOptions::new()
            .read(true)
            .write(true)
            .open("/dev/udmabuf")
            .is_ok();
    let cgroup_v2 = Path::new("/sys/fs/cgroup/cgroup.controllers").is_file();
    let zram = fs::read_to_string("/proc/swaps")
        .map(|text| text.lines().any(|l| l.contains("/dev/zram")))
        .unwrap_or(false);
    let fuse = has_usable_fuse();
    let shader_cache = shader_cache_dir()
        .ok()
        .map(|p| p.to_string_lossy().into_owned());

    // Classify GPU transport based on /sys/class/drm vendors.
    let facts = crate::host::gather(
        Path::new("/"),
        |k| std::env::var(k).ok(),
        &home().unwrap_or_else(|_| PathBuf::from("/tmp")),
    );
    let has_amd = facts.gpus.iter().any(|g| g.vendor == "amd");
    let has_nvidia = facts.gpus.iter().any(|g| g.vendor == "nvidia") || facts.nvidia_driver;
    let has_intel = facts.gpus.iter().any(|g| g.vendor == "intel");
    let gpu_transport = if has_amd && udmabuf {
        "amd-radv-udmabuf-zero-copy"
    } else if has_nvidia {
        "nvidia-vulkan-external-memory-host"
    } else if has_amd {
        "amd-radv-vulkan"
    } else if has_intel {
        "intel-anv-vulkan"
    } else {
        "cpu-lavapipe"
    };

    json!({
        "supported": supported,
        "architecture": arch,
        "gpu_transport": gpu_transport,
        "udmabuf_accessible": udmabuf,
        "cgroup_v2": cgroup_v2,
        "zram_active": zram,
        "fuse_accessible": fuse,
        "shader_cache_dir": shader_cache,
        "shader_cache_max": "4G",
    })
}

/// Parse a `sim.env` file (`KEY=VALUE` or `export KEY='VALUE'`) into a map.
pub fn parse_sim_env(content: &str) -> BTreeMap<String, String> {
    let mut map = BTreeMap::new();
    for line in content.lines() {
        let trimmed = line.trim();
        if trimmed.is_empty() || trimmed.starts_with('#') {
            continue;
        }
        let body = trimmed.strip_prefix("export ").unwrap_or(trimmed).trim();
        let Some((k, v)) = body.split_once('=') else {
            continue;
        };
        let key = k.trim();
        if key.is_empty() {
            continue;
        }
        let val = v.trim();
        let unquoted = if (val.starts_with('\'') && val.ends_with('\'') && val.len() >= 2)
            || (val.starts_with('"') && val.ends_with('"') && val.len() >= 2)
        {
            &val[1..val.len() - 1]
        } else {
            val
        };
        map.insert(key.to_string(), unquoted.to_string());
    }
    map
}

/// Convert a Darling `/Volumes/SystemRoot/...` path back to its native Linux host path.
pub fn darwin_to_linux_path(raw: &str) -> PathBuf {
    let stripped = raw.strip_prefix("/Volumes/SystemRoot").unwrap_or(raw);
    if stripped.is_empty() {
        PathBuf::from("/")
    } else {
        PathBuf::from(stripped)
    }
}

/// Resolved runtime endpoints for a simulator device (device dir, `sim.env`,
/// `SIMFB` ring path, `simhid.sock` path, display dimensions, scale).
#[derive(Debug, Clone)]
pub struct DeviceEndpoints {
    pub simfb_ring: Option<PathBuf>,
    pub simhid_sock: Option<PathBuf>,
    pub width: u32,
    pub height: u32,
    pub scale: f64,
    pub model: String,
}

/// Locate `<x86sim_data>/var/device-a64-<name>` (or ask `x86sim device path`).
pub fn resolve_device_dir(name: &str) -> Result<PathBuf> {
    let data = x86sim_data_dir();
    let direct = data.join("var").join(format!("device-a64-{name}"));
    if direct.is_dir() {
        return Ok(direct);
    }
    if name == "default" {
        let def = data.join("var").join("device-a64");
        if def.is_dir() {
            return Ok(def);
        }
    }
    if find_binary()?.is_some() {
        if let Ok(reply) = run_x86sim(&["device", "path", name], 10, true, None) {
            let candidate = PathBuf::from(s(&reply, "stdout").trim());
            if candidate.is_dir() {
                return Ok(candidate);
            }
        }
    }
    Err(Error::new(
        "ios_sim_not_found",
        format!("No iOS simulator named '{name}' was found"),
    )
    .remedy("List available simulators with ios.sim.list or create one with ios.sim.create"))
}

/// Discover the live `SIMFB` ring buffer and `simhid.sock` endpoints for a simulator.
pub fn discover_endpoints(name: &str) -> Result<DeviceEndpoints> {
    let device_dir = resolve_device_dir(name)?;
    let env_map = fs::read_to_string(device_dir.join("sim.env"))
        .map(|text| parse_sim_env(&text))
        .unwrap_or_default();

    let width = env_map
        .get("SIMULATOR_MAINSCREEN_WIDTH")
        .and_then(|v| v.parse::<u32>().ok())
        .unwrap_or(1206);
    let height = env_map
        .get("SIMULATOR_MAINSCREEN_HEIGHT")
        .and_then(|v| v.parse::<u32>().ok())
        .unwrap_or(2622);
    let scale = env_map
        .get("SIMULATOR_MAINSCREEN_SCALE")
        .and_then(|v| v.parse::<f64>().ok())
        .filter(|v| v.is_finite() && *v > 0.0)
        .unwrap_or(3.0);
    let udid = env_map.get("SIMULATOR_UDID").cloned().unwrap_or_default();
    let model = env_map
        .get("SIMULATOR_MODEL_IDENTIFIER")
        .cloned()
        .unwrap_or_default();

    // Locate SIMFB ring: prefer sim.env SIMFB_RING, else /dev/shm or XDG_RUNTIME_DIR.
    let mut ring_candidates: Vec<PathBuf> = Vec::new();
    if let Some(raw_ring) = env_map.get("SIMFB_RING") {
        ring_candidates.push(darwin_to_linux_path(raw_ring));
    }
    let ring_name = if name == "default" {
        "x86sim-a64-simfb.ring".to_string()
    } else {
        format!("x86sim-a64-{name}-simfb.ring")
    };
    ring_candidates.push(PathBuf::from("/dev/shm").join(&ring_name));
    if let Some(xdg) = std::env::var_os("XDG_RUNTIME_DIR").filter(|v| !v.is_empty()) {
        ring_candidates.push(PathBuf::from(xdg).join(&ring_name));
    }
    let simfb_ring = ring_candidates.into_iter().find(|p| p.is_file());

    // Locate simhid.sock: prefer sim.env SIMHID_SOCKET, else <device>/data/simhid.sock.
    let mut hid_candidates: Vec<PathBuf> = Vec::new();
    if let Some(raw_sock) = env_map.get("SIMHID_SOCKET") {
        hid_candidates.push(darwin_to_linux_path(raw_sock));
    }
    hid_candidates.push(device_dir.join("data").join("simhid.sock"));
    if !udid.is_empty() {
        if let Some(xdg) = std::env::var_os("XDG_RUNTIME_DIR").filter(|v| !v.is_empty()) {
            hid_candidates.push(PathBuf::from(xdg).join(format!("x86sim-simhid-{udid}.sock")));
        }
    }
    let simhid_sock = hid_candidates.into_iter().find_map(|p| {
        let resolved = fs::canonicalize(&p).unwrap_or(p);
        resolved.exists().then_some(resolved)
    });

    Ok(DeviceEndpoints {
        simfb_ring,
        simhid_sock,
        width,
        height,
        scale,
        model,
    })
}

// ---------------------------------------------------------------------------
// Zero-CPU Linux cgroup v2 Freeze / Thaw (clean-room Rust implementation)
// ---------------------------------------------------------------------------

/// Validate a cgroup v2 path strictly beneath `cgroup_root` with zero symlink
/// escapes and confirm the leaf scope belongs to x86sim.
fn validate_x86sim_cgroup_dir(
    cgroup_root: &Path,
    rel_cgroup: &str,
    device_name: &str,
) -> Result<PathBuf> {
    let trimmed = rel_cgroup.trim().trim_start_matches('/');
    if trimmed.is_empty()
        || trimmed.contains("..")
        || trimmed.contains('\0')
        || trimmed.contains('\n')
    {
        return Err(Error::new(
            "ios_sim_freeze_unsupported",
            "Refusing to freeze a non-dedicated cgroup path",
        ));
    }
    let leaf = trimmed.rsplit('/').next().unwrap_or("");
    let owns_device = leaf.starts_with("x86sim-") && leaf.ends_with(".scope")
        || leaf.contains(&format!("device-a64-{device_name}"));
    if !owns_device {
        return Err(Error::new(
            "ios_sim_freeze_unsupported",
            format!(
                "Simulator '{device_name}' is not isolated in a dedicated x86sim systemd scope (found '{leaf}')"
            ),
        )
        .remedy("Run x86sim under a systemd user manager so each simulator gets its own x86sim-*.scope cgroup"));
    }
    let mut current = cgroup_root.to_path_buf();
    for segment in trimmed.split('/') {
        if segment.is_empty() || segment == "." || segment == ".." {
            return Err(Error::new(
                "ios_sim_freeze_unsupported",
                "Invalid cgroup path segment",
            ));
        }
        current.push(segment);
        let meta = fs::symlink_metadata(&current).map_err(|_| {
            Error::new(
                "ios_sim_freeze_unsupported",
                format!("Cgroup directory disappeared: {}", current.display()),
            )
        })?;
        if meta.file_type().is_symlink() || !meta.is_dir() {
            return Err(Error::new(
                "ios_sim_freeze_unsupported",
                "Refusing to traverse symlink inside cgroup hierarchy",
            ));
        }
    }
    let freeze_file = current.join("cgroup.freeze");
    let meta = fs::symlink_metadata(&freeze_file).map_err(|_| {
        Error::new(
            "ios_sim_freeze_unsupported",
            "cgroup.freeze is unavailable in this simulator's scope",
        )
    })?;
    if meta.file_type().is_symlink() || !meta.is_file() {
        return Err(Error::new(
            "ios_sim_freeze_unsupported",
            "Invalid cgroup.freeze file",
        ));
    }
    Ok(current)
}

/// Discover the dedicated systemd user scope cgroup for a running simulator.
fn discover_simulator_cgroup(name: &str) -> Result<(PathBuf, String)> {
    let cgroup_root = Path::new("/sys/fs/cgroup");
    if !cgroup_root.join("cgroup.controllers").is_file() {
        return Err(Error::new(
            "ios_sim_freeze_unsupported",
            "Linux cgroup v2 is not mounted at /sys/fs/cgroup",
        ));
    }
    let data = x86sim_data_dir();
    let run_dir = if name == "default" {
        data.join("var").join("run-a64")
    } else {
        data.join("var").join(format!("run-a64-{name}"))
    };
    let scope_name = fs::read_to_string(run_dir.join("scope"))
        .ok()
        .map(|s| s.trim().to_string())
        .filter(|s| s.starts_with("x86sim-") && s.ends_with(".scope"));

    if let Some(scope) = scope_name {
        // SAFETY: `geteuid` has no preconditions and always succeeds.
        let uid = unsafe { libc::geteuid() };
        let candidates = [
            format!("user.slice/user-{uid}.slice/user@{uid}.service/app.slice/{scope}"),
            format!("user.slice/user-{uid}.slice/user@{uid}.service/x86sim.slice/{scope}"),
            format!("user.slice/user-{uid}.slice/user@{uid}.service/{scope}"),
        ];
        for rel in candidates {
            if let Ok(dir) = validate_x86sim_cgroup_dir(cgroup_root, &rel, name) {
                return Ok((dir, scope));
            }
        }
        // Fallback: scan /proc for a process belonging to this scope.
        if let Ok(entries) = fs::read_dir("/proc") {
            for entry in entries.flatten() {
                let pid_str = entry.file_name();
                if !pid_str
                    .to_string_lossy()
                    .chars()
                    .all(|c| c.is_ascii_digit())
                {
                    continue;
                }
                let Ok(cg_text) = fs::read_to_string(entry.path().join("cgroup")) else {
                    continue;
                };
                for line in cg_text.lines() {
                    if let Some(rel) = line.strip_prefix("0::") {
                        if rel.ends_with(&scope) {
                            if let Ok(dir) = validate_x86sim_cgroup_dir(cgroup_root, rel, name) {
                                return Ok((dir, scope));
                            }
                        }
                    }
                }
            }
        }
    }

    // Secondary scan: find any process whose cmdline references `device-a64-<name>`
    // inside an `x86sim-*.scope`.
    let marker = format!("device-a64-{name}");
    if let Ok(entries) = fs::read_dir("/proc") {
        for entry in entries.flatten() {
            let pid_str = entry.file_name();
            if !pid_str
                .to_string_lossy()
                .chars()
                .all(|c| c.is_ascii_digit())
            {
                continue;
            }
            let Ok(cmdline) = fs::read(entry.path().join("cmdline")) else {
                continue;
            };
            if !String::from_utf8_lossy(&cmdline).contains(&marker) {
                continue;
            }
            let Ok(cg_text) = fs::read_to_string(entry.path().join("cgroup")) else {
                continue;
            };
            for line in cg_text.lines() {
                if let Some(rel) = line.strip_prefix("0::") {
                    if let Ok(dir) = validate_x86sim_cgroup_dir(cgroup_root, rel, name) {
                        let scope = dir
                            .file_name()
                            .map(|f| f.to_string_lossy().into_owned())
                            .unwrap_or_default();
                        return Ok((dir, scope));
                    }
                }
            }
        }
    }

    Err(Error::new(
        "ios_sim_not_running",
        format!("Simulator '{name}' is not running in a freezeable cgroup v2 scope"),
    )
    .remedy("Boot the simulator first with ios.sim.start"))
}

fn read_cgroup_frozen_state(cg_dir: &Path) -> Option<bool> {
    let events = fs::read_to_string(cg_dir.join("cgroup.events")).ok()?;
    for line in events.lines() {
        if let Some(val) = line.strip_prefix("frozen ") {
            return Some(val.trim() == "1");
        }
    }
    None
}

fn frozen_record_path(name: &str) -> Result<PathBuf> {
    Ok(frozen_dir()?.join(format!("{name}.json")))
}

pub fn read_frozen_record(name: &str) -> Option<Value> {
    let path = frozen_record_path(name).ok()?;
    let rec = read_json(&path, None).ok()?;
    let cg_dir = PathBuf::from(s(&rec, "cgroup_dir"));
    if !cg_dir.join("cgroup.freeze").is_file() {
        let _ = fs::remove_file(&path);
        return None;
    }
    if read_cgroup_frozen_state(&cg_dir) == Some(true) {
        Some(rec)
    } else {
        let _ = fs::remove_file(&path);
        None
    }
}

/// Zero-CPU instant freeze of a running simulator via Linux cgroup v2.
pub fn freeze_device(name: &str) -> Result {
    let started = Instant::now();
    if let Some(existing) = read_frozen_record(name) {
        return Ok(json!({
            "device": canonical_id(name),
            "name": name,
            "frozen": true,
            "already_frozen": true,
            "scope": existing["scope"],
            "freeze_ms": 0,
        }));
    }
    let (cg_dir, scope) = discover_simulator_cgroup(name)?;
    let freeze_file = cg_dir.join("cgroup.freeze");
    let meta = fs::metadata(&cg_dir)?;
    fs::write(&freeze_file, b"1\n").map_err(|e| {
        Error::new(
            "ios_sim_freeze_failed",
            format!("Could not write cgroup.freeze: {e}"),
        )
    })?;
    let deadline = Instant::now() + Duration::from_secs(5);
    while Instant::now() < deadline {
        if read_cgroup_frozen_state(&cg_dir) == Some(true) {
            let elapsed_ms = started.elapsed().as_millis() as u64;
            let record = json!({
                "name": name,
                "device": canonical_id(name),
                "scope": scope,
                "cgroup_dir": cg_dir,
                "cgroup_dev": meta.dev(),
                "cgroup_ino": meta.ino(),
                "frozen_at": now(),
            });
            atomic_json(&frozen_record_path(name)?, &record)?;
            return Ok(json!({
                "device": canonical_id(name),
                "name": name,
                "frozen": true,
                "already_frozen": false,
                "scope": scope,
                "freeze_ms": elapsed_ms,
                "cpu_percent": 0.0,
            }));
        }
        thread::sleep(Duration::from_millis(5));
    }
    // Undo on timeout so the simulator is never left half-frozen.
    let _ = fs::write(&freeze_file, b"0\n");
    Err(Error::new(
        "ios_sim_freeze_failed",
        format!("Simulator '{name}' did not settle into frozen state within 5 seconds"),
    ))
}

/// Sub-50 ms instant wake of a cgroup-v2-frozen simulator.
pub fn thaw_device(name: &str) -> Result {
    let started = Instant::now();
    let rec_path = frozen_record_path(name)?;
    let (cg_dir, scope) = if let Ok(rec) = read_json(&rec_path, None) {
        let dir = PathBuf::from(s(&rec, "cgroup_dir"));
        let sc = s(&rec, "scope").to_string();
        if dir.join("cgroup.freeze").is_file() {
            (dir, sc)
        } else {
            let _ = fs::remove_file(&rec_path);
            return Err(Error::new(
                "ios_sim_not_frozen",
                format!("Frozen simulator scope for '{name}' is no longer present"),
            ));
        }
    } else {
        discover_simulator_cgroup(name)?
    };

    if read_cgroup_frozen_state(&cg_dir) == Some(false) {
        let _ = fs::remove_file(&rec_path);
        return Ok(json!({
            "device": canonical_id(name),
            "name": name,
            "frozen": false,
            "was_frozen": false,
            "scope": scope,
            "thaw_ms": 0,
        }));
    }

    let freeze_file = cg_dir.join("cgroup.freeze");
    fs::write(&freeze_file, b"0\n").map_err(|e| {
        Error::new(
            "ios_sim_freeze_failed",
            format!("Could not thaw cgroup.freeze: {e}"),
        )
    })?;
    let deadline = Instant::now() + Duration::from_secs(5);
    while Instant::now() < deadline {
        if read_cgroup_frozen_state(&cg_dir) == Some(false) {
            let _ = fs::remove_file(&rec_path);
            let elapsed_ms = started.elapsed().as_millis() as u64;
            return Ok(json!({
                "device": canonical_id(name),
                "name": name,
                "frozen": false,
                "was_frozen": true,
                "scope": scope,
                "thaw_ms": elapsed_ms,
            }));
        }
        thread::sleep(Duration::from_millis(2));
    }
    Err(Error::new(
        "ios_sim_freeze_failed",
        format!("Simulator '{name}' did not thaw within 5 seconds"),
    ))
}

// ---------------------------------------------------------------------------
// App bundle fingerprinting (fast incremental deploy skip)
// ---------------------------------------------------------------------------

/// Compute a deterministic SHA-256 fingerprint of an `.app` / `.ipa` / `.xcarchive`
/// bundle's executable & Info.plist metadata so unchanged bundles can skip
/// redundant reinstalls on a running simulator.
pub fn bundle_fingerprint(bundle: &Path) -> Result<String> {
    let mut hasher = Sha256::new();
    if bundle.is_file() {
        let mut f = File::open(bundle)?;
        let mut buf = [0u8; 65536];
        loop {
            let n = f.read(&mut buf)?;
            if n == 0 {
                break;
            }
            hasher.update(&buf[..n]);
        }
        return Ok(hex_digest(hasher));
    }
    if !bundle.is_dir() {
        return Err(Error::new(
            "invalid_path",
            format!("App bundle does not exist: {}", bundle.display()),
        ));
    }
    let mut entries = Vec::new();
    fn walk(dir: &Path, out: &mut Vec<PathBuf>) -> Result<()> {
        for entry in fs::read_dir(dir)? {
            let entry = entry?;
            let path = entry.path();
            if path.is_dir() {
                walk(&path, out)?;
            } else if path.is_file() {
                out.push(path);
            }
        }
        Ok(())
    }
    walk(bundle, &mut entries)?;
    entries.sort();
    for file in entries {
        let rel = file.strip_prefix(bundle).unwrap_or(&file);
        hasher.update(rel.to_string_lossy().as_bytes());
        hasher.update(b"\0");
        let meta = fs::metadata(&file)?;
        hasher.update(meta.len().to_le_bytes());
        if meta.len() <= 32 * 1024 * 1024 {
            let mut f = File::open(&file)?;
            let mut buf = [0u8; 65536];
            loop {
                let n = f.read(&mut buf)?;
                if n == 0 {
                    break;
                }
                hasher.update(&buf[..n]);
            }
        }
    }
    Ok(hex_digest(hasher))
}

fn hex_digest(hasher: Sha256) -> String {
    let mut out = String::with_capacity(64);
    for b in hasher.finalize() {
        use std::fmt::Write as _;
        let _ = write!(&mut out, "{b:02x}");
    }
    out
}

// ---------------------------------------------------------------------------
// Simulator discovery & device.list integration
// ---------------------------------------------------------------------------

/// Map an Apple simulator model name or hardware identifier to a device family
/// (`iphone`, `ipad`, `watch`, `tv`, `vision`).
pub fn device_family(model: &str) -> &'static str {
    let lower = model.to_ascii_lowercase();
    if lower.contains("watch") {
        "watch"
    } else if lower.contains("apple tv") || lower.contains("appletv") {
        "tv"
    } else if lower.contains("vision") || lower.contains("realitydevice") {
        "vision"
    } else if lower.contains("ipad") {
        "ipad"
    } else {
        "iphone"
    }
}

/// Map an Apple simulator model name or hardware identifier to Tomacco's closest
/// built-in vector frame profile in `assets/models.json`.
pub fn match_profile_id(model: &str) -> Option<&'static str> {
    let lower = model.to_ascii_lowercase();
    if lower.is_empty() {
        return None;
    }
    if lower.contains("watch") {
        return Some(
            if lower.contains("ultra")
                || lower.contains("watch8,1")
                || lower.contains("watch7,12")
                || lower.contains("watch7,5")
            {
                "watchultra"
            } else {
                "watch12"
            },
        );
    }
    if lower.contains("apple tv") || lower.contains("appletv") {
        return Some("appletv4k");
    }
    if lower.contains("vision") || lower.contains("realitydevice") {
        return Some("visionpro");
    }
    if lower.contains("ipad") {
        return Some(
            if lower.contains("mini")
                || lower.contains("ipad19,2")
                || lower.contains("ipad16,2")
                || lower.contains("ipad14,1")
            {
                "ipadmini"
            } else if lower.contains("13-inch")
                || lower.contains("13\"")
                || lower.contains("ipad17,4")
                || lower.contains("ipad16,6")
                || lower.contains("ipad16,11")
                || lower.contains("ipad15,5")
                || lower.contains("ipad14,11")
            {
                "ipadpro13"
            } else {
                "ipadpro11"
            },
        );
    }
    if lower.contains("duo") || lower.contains("iphone19,4") {
        return Some("duo");
    }
    if lower.contains("air") || lower.contains("iphone18,4") {
        return Some("air");
    }
    if lower.contains("18 pro max")
        || lower.contains("17 pro max")
        || lower.contains("16 pro max")
        || lower.contains("iphone19,3")
        || lower.contains("iphone18,2")
        || lower.contains("iphone17,2")
    {
        return Some("18promax");
    }
    if lower.contains("18 pro")
        || lower.contains("17 pro")
        || lower.contains("16 pro")
        || lower.contains("iphone19,2")
        || lower.contains("iphone18,1")
        || lower.contains("iphone17,1")
    {
        return Some("18pro");
    }
    if lower.contains("17e")
        || lower.contains("16e")
        || lower.contains("iphone18,5")
        || lower.contains("iphone17,5")
    {
        return Some("17e");
    }
    if lower.contains("17") || lower.contains("iphone18,3") {
        return Some("17");
    }
    if lower.contains("16")
        || lower.contains("15")
        || lower.contains("14 pro")
        || lower.contains("iphone17,")
        || lower.contains("iphone16,")
    {
        return Some("16");
    }
    Some("17e")
}

/// Return simulator entries formatted for Tomacco's `device.list`.
/// Never fails if x86sim is not installed — simply returns an empty list.
pub fn list_for_device_list() -> Vec<Value> {
    let Ok(Some(_)) = find_binary() else {
        return Vec::new();
    };
    let Ok(devices) = list_devices_raw() else {
        return Vec::new();
    };
    devices
        .into_iter()
        .map(|d| {
            let name = s(&d, "name").to_string();
            let model = s(&d, "model").to_string();
            let state = s(&d, "state").to_string();
            let display_name = if model.is_empty() {
                format!("{name} (iOS Simulator)")
            } else {
                format!("{model} · {name}")
            };
            let profile_id = d["profile_id"].clone();
            let family = d["device_family"].clone();
            json!({
                "id": canonical_id(&name),
                "platform": "ios",
                "kind": "simulator",
                "state": state,
                "name": display_name,
                "simulator": true,
                "device_family": family,
                "profile_id": profile_id,
                "profile_source": if d["profile_id"].is_string() { "simulator-model" } else { "unknown" },
                "details": d,
            })
        })
        .collect()
}

/// Raw list of x86sim devices enriched with Tomacco's `frozen` state and canonical ID.
pub fn list_devices_raw() -> Result<Vec<Value>> {
    let reply = run_x86sim(&["device", "list", "--json"], 15, false, None)?;
    let parsed = parse_json_stdout(&reply, "x86sim device list")?;
    let phones = parsed["phones"].as_array().cloned().unwrap_or_default();
    let running_set: std::collections::HashSet<String> = parsed["limits"]["usage"]["running"]
        .as_array()
        .into_iter()
        .flatten()
        .filter_map(|v| v.as_str().map(String::from))
        .collect();
    let starting_set: std::collections::HashSet<String> = parsed["limits"]["usage"]["starting"]
        .as_array()
        .into_iter()
        .flatten()
        .filter_map(|v| v.as_str().map(String::from))
        .collect();
    let mut out = Vec::with_capacity(phones.len());
    for mut phone in phones {
        let name = phone["name"]
            .as_str()
            .or_else(|| phone["phone"].as_str())
            .unwrap_or("")
            .to_string();
        if name.is_empty() {
            continue;
        }
        let frozen_rec = read_frozen_record(&name);
        let frozen = frozen_rec.is_some();
        let raw_state = phone["state"].as_str().unwrap_or("");
        let is_running = phone["running"] == true
            || phone["booted"] == true
            || phone["home"] == true
            || matches!(raw_state, "booted" | "running" | "ready")
            || running_set.contains(&name);
        let is_starting =
            matches!(raw_state, "starting" | "booting") || starting_set.contains(&name);
        let state = if frozen {
            "frozen"
        } else if is_running {
            "booted"
        } else if is_starting {
            "starting"
        } else {
            "off"
        };
        let model_str = phone["model"].as_str().unwrap_or("").to_string();
        let family = device_family(&model_str);
        phone["id"] = json!(canonical_id(&name));
        phone["name"] = json!(name);
        phone["state"] = json!(state);
        phone["frozen"] = json!(frozen);
        phone["device_family"] = json!(family);
        if let Some(pid) = match_profile_id(&model_str) {
            phone["profile_id"] = json!(pid);
        }
        if let Some(rec) = frozen_rec {
            phone["frozen_at"] = rec["frozen_at"].clone();
            phone["scope"] = rec["scope"].clone();
        }
        out.push(phone);
    }
    Ok(out)
}

/// Summary object used by `capabilities`.
pub fn capability_summary() -> Value {
    let host = host_readiness();
    if host["supported"] != true {
        return json!({
            "ready": false,
            "missing": ["x86_64_host"],
            "host_supported": false,
            "devices": [],
        });
    }
    let installed = find_binary().ok().flatten().is_some();
    if !installed {
        return json!({
            "ready": false,
            "missing": ["x86sim"],
            "host_supported": true,
            "installed": false,
            "gpu_transport": host["gpu_transport"],
            "devices": [],
        });
    }
    let check = run_x86sim(&["check", "--json", "--no-aot"], 15, false, None)
        .ok()
        .and_then(|r| parse_json_stdout(&r, "x86sim check").ok());
    let ready = check.as_ref().is_some_and(|c| c["ready"] == true);
    let mut missing = Vec::new();
    if let Some(checks) = check.as_ref().and_then(|c| c["checks"].as_array()) {
        for item in checks {
            if item["level"] == "fail" {
                missing.push(s(item, "name").to_string());
            }
        }
    }
    let devices = list_devices_raw().unwrap_or_default();
    json!({
        "ready": ready,
        "missing": missing,
        "host_supported": true,
        "installed": true,
        "gpu_transport": host["gpu_transport"],
        "cgroup_freeze": host["cgroup_v2"],
        "devices": devices,
    })
}

// ---------------------------------------------------------------------------
// Download & verify pinned x86sim AppImage (worker step for ios.sim.install)
// ---------------------------------------------------------------------------

pub fn install_worker(request_json: &str) -> Result<i32> {
    let req: Value = serde_json::from_str(request_json)?;
    let tag = s(&req, "tag");
    let asset = s(&req, "asset");
    let expected_sha = s(&req, "sha256").to_ascii_lowercase();
    let url = format!("{RELEASE_URL_BASE}/{tag}/{asset}");
    let dir = managed_dir()?;
    private_dir(&dir)?;
    let dest = dir.join(asset);
    let tmp = dir.join(format!("{asset}.download"));

    println!("Downloading {url}");
    let curl = tc::find("curl")?;
    let reply = tc::run(
        &argv(&[
            &curl,
            "-fL",
            "--retry",
            "3",
            "--connect-timeout",
            "20",
            "-o",
            &tmp.to_string_lossy(),
            &url,
        ]),
        600,
        None,
        true,
    );
    if let Err(err) = reply {
        let _ = fs::remove_file(&tmp);
        return Err(err);
    }

    // Verify ELF64 x86-64 magic & SHA-256 checksum.
    let mut file = File::open(&tmp)?;
    let mut head = [0u8; 20];
    file.read_exact(&mut head)?;
    if &head[0..4] != b"\x7fELF" || head[4] != 2 || u16::from_le_bytes([head[18], head[19]]) != 62 {
        let _ = fs::remove_file(&tmp);
        return Err(Error::new(
            "ios_sim_install_invalid",
            "Downloaded x86sim file is not an ELF64 x86_64 executable",
        ));
    }
    let mut hasher = Sha256::new();
    hasher.update(head);
    let mut buf = [0u8; 131072];
    loop {
        let read = file.read(&mut buf)?;
        if read == 0 {
            break;
        }
        hasher.update(&buf[..read]);
    }
    drop(file);
    let actual_sha = hex_digest(hasher);
    if actual_sha != expected_sha {
        let _ = fs::remove_file(&tmp);
        return Err(Error::new(
            "ios_sim_install_invalid",
            format!("SHA-256 mismatch for {asset}: expected {expected_sha}, got {actual_sha}"),
        ));
    }

    fs::set_permissions(&tmp, fs::Permissions::from_mode(0o755))?;
    fs::rename(&tmp, &dest)?;
    let link = dir.join("current");
    let link_tmp = dir.join(".current.tmp");
    let _ = fs::remove_file(&link_tmp);
    std::os::unix::fs::symlink(&dest, &link_tmp)?;
    fs::rename(&link_tmp, &link)?;
    atomic_json(
        &dir.join("manifest.json"),
        &json!({
            "tag": tag,
            "asset": asset,
            "sha256": actual_sha,
            "path": dest,
            "installed_at": now(),
        }),
    )?;
    println!("Verified and installed {asset} ({actual_sha})");
    Ok(0)
}

// ---------------------------------------------------------------------------
// Operation dispatcher for all `ios.sim.*` operations
// ---------------------------------------------------------------------------

pub fn handle(op: &str, a: &Value) -> Result {
    match op {
        "ios.sim.status" => status(),
        "ios.sim.install" => install(a),
        "ios.sim.setup_xcode" => setup_xcode(a),
        "ios.sim.runtimes" => runtimes(a),
        "ios.sim.runtime_fetch" => runtime_fetch(a),
        "ios.sim.models" => models(a),
        "ios.sim.list" => list(),
        "ios.sim.create" => create(a),
        "ios.sim.delete" => delete(a),
        "ios.sim.start" => start(a),
        "ios.sim.stop" => stop(a),
        "ios.sim.freeze" => freeze_device(&device_name(s(a, "device"))?),
        "ios.sim.thaw" => thaw_device(&device_name(s(a, "device"))?),
        "ios.sim.snapshot" => snapshot(a),
        "ios.sim.install_app" => install_app(a),
        "ios.sim.test" => test(a),
        "ios.sim.control" => control(a),
        _ => Err(Error::new("operation_not_found", op)),
    }
}

fn status() -> Result {
    let host = host_readiness();
    let binary = find_binary()?;
    let installed = binary.is_some();
    let manifest = managed_dir()
        .ok()
        .and_then(|d| read_json(&d.join("manifest.json"), None).ok());
    if !installed {
        return Ok(json!({
            "installed": false,
            "ready": false,
            "binary": Value::Null,
            "pinned": {"tag": PINNED_TAG, "asset": PINNED_ASSET, "sha256": PINNED_SHA256},
            "host": host,
            "checks": [],
            "devices": [],
            "limits": Value::Null,
            "next_step": "Call ios.sim.install to download the SHA-256-verified GPL-3.0-or-later x86sim engine",
        }));
    }
    let check_reply = run_x86sim(&["check", "--json", "--no-aot"], 20, false, None)?;
    let check_json = parse_json_stdout(&check_reply, "x86sim check").unwrap_or_else(|_| json!({}));
    let devices = list_devices_raw().unwrap_or_default();
    Ok(json!({
        "installed": true,
        "ready": check_json["ready"] == true,
        "binary": binary,
        "manifest": manifest,
        "pinned": {"tag": PINNED_TAG, "asset": PINNED_ASSET, "sha256": PINNED_SHA256},
        "host": host,
        "checks": check_json["checks"],
        "devices": devices,
        "limits": check_json["limits"],
    }))
}

fn install(a: &Value) -> Result {
    let host = host_readiness();
    if host["supported"] != true {
        return Err(Error::new(
            "ios_sim_unsupported_host",
            "x86sim requires x86_64 Linux",
        ));
    }
    let tag = if s(a, "tag").is_empty() {
        PINNED_TAG.to_string()
    } else {
        identifier(
            s(a, "tag"),
            "release tag",
            Some(r"v[0-9]+\.[0-9]+\.[0-9]+([A-Za-z0-9._-]*)"),
        )?
        .to_string()
    };
    let asset = if tag == PINNED_TAG {
        PINNED_ASSET.to_string()
    } else {
        let ver = tag.trim_start_matches('v');
        format!("x86sim-{ver}-x86_64.AppImage")
    };
    let sha256 = if s(a, "sha256").is_empty() {
        if tag != PINNED_TAG {
            return Err(Error::new(
                "invalid_argument",
                "Provide sha256 when installing a tag other than the pinned release",
            ));
        }
        PINNED_SHA256.to_string()
    } else {
        identifier(s(a, "sha256"), "SHA-256 digest", Some(r"[0-9a-fA-F]{64}"))?.to_string()
    };
    let req = json!({"tag": tag, "asset": asset, "sha256": sha256});
    let own = own_executable()?;
    jobs::submit(
        &format!("Install x86sim {tag}"),
        json!({
            "steps": [{"argv": [own, "_ios_sim_install", req.to_string()]}],
            "cwd": home()?,
            "env": tc::environment()?,
            "timeout": 900,
            "single_active": true,
            "resource": "install",
        }),
    )
}

fn setup_xcode(a: &Value) -> Result {
    let bin = require_binary()?;
    let xip = path(s(a, "xcode_xip"), true, true)?;
    let mut env = tc::environment()?;
    for (k, v) in tuned_env(None)? {
        env.insert(k, v);
    }
    jobs::submit(
        "Extract Xcode simulator support & SDK for x86sim",
        json!({
            "steps": [{"argv": [bin, "dev", "setup", "sdk", "--xip", xip]}],
            "cwd": home()?,
            "env": env,
            "timeout": 3600,
            "single_active": true,
            "resource": "install",
        }),
    )
}

fn runtime_installed_on_disk(build: &str) -> bool {
    let dir = x86sim_data_dir().join("runtimes");
    if dir.join(build).exists() {
        return true;
    }
    let needle = format!("-{build}-");
    let suffix = format!("-{build}");
    if let Ok(entries) = fs::read_dir(&dir) {
        for entry in entries.flatten() {
            let fname = entry.file_name().to_string_lossy().into_owned();
            if fname == build || fname.contains(&needle) || fname.ends_with(&suffix) {
                return true;
            }
        }
    }
    false
}

fn runtimes(a: &Value) -> Result {
    let platform = if s(a, "platform").is_empty() {
        "all"
    } else {
        s(a, "platform")
    };
    let reply = run_x86sim(&["runtime", "list", platform], 30, true, None)?;
    let mut items = Vec::new();
    for line in s(&reply, "stdout").lines() {
        let mut trimmed = line.trim();
        if trimmed.is_empty() || trimmed.starts_with("BUILD") || trimmed.starts_with('-') {
            continue;
        }
        let marked_downloaded = trimmed.ends_with("(downloaded)");
        if marked_downloaded {
            trimmed = trimmed.trim_end_matches("(downloaded)").trim();
        }
        let parts: Vec<&str> = trimmed.split_whitespace().collect();
        if parts.len() >= 3 {
            let build = parts[0];
            if build.chars().all(|c| c.is_ascii_alphanumeric()) && build.len() >= 5 {
                let size = parts
                    .get(parts.len().saturating_sub(2)..)
                    .map(|s| s.join(" "))
                    .unwrap_or_default();
                let name = parts[1..parts.len().saturating_sub(2)].join(" ");
                let plat = if name.starts_with("tvOS") {
                    "tvos"
                } else if name.starts_with("watchOS") {
                    "watchos"
                } else if name.starts_with("visionOS") {
                    "visionos"
                } else {
                    "ios"
                };
                let installed = marked_downloaded || runtime_installed_on_disk(build);
                items.push(json!({
                    "build": build,
                    "name": name,
                    "platform": plat,
                    "size": size,
                    "installed": installed,
                }));
            }
        }
    }
    Ok(json!({"platform": platform, "runtimes": items}))
}

fn runtime_fetch(a: &Value) -> Result {
    let bin = require_binary()?;
    let build = identifier(s(a, "build"), "runtime build", Some(r"[A-Za-z0-9]{5,16}"))?;
    let data = x86sim_data_dir();
    let _ = fs::create_dir_all(&data);
    if let Some(free) = crate::host::free_bytes(&data) {
        let min_bytes = 12u64 * 1024 * 1024 * 1024;
        if free < min_bytes {
            return Err(Error::new(
                "ios_sim_disk_full",
                format!(
                    "At least 12 GiB free disk space is required to fetch and unpack runtime {build} ({:.1} GiB available)",
                    free as f64 / (1024.0 * 1024.0 * 1024.0)
                ),
            ));
        }
    }
    let mut env = tc::environment()?;
    for (k, v) in tuned_env(None)? {
        env.insert(k, v);
    }
    jobs::submit(
        &format!("Fetch Apple simulator runtime {build}"),
        json!({
            "steps": [{"argv": [bin, "runtime", "fetch", build]}],
            "cwd": home()?,
            "env": env,
            "timeout": 3600,
            "single_active": true,
            "resource": "install",
        }),
    )
}

fn models(a: &Value) -> Result {
    let filter = s(a, "platform").to_ascii_lowercase();
    let reply = run_x86sim(&["device", "models"], 15, true, None)?;
    let re =
        regex::Regex::new(r"^(.+?)\s{2,}([A-Za-z0-9,]+)\s+([0-9]+x[0-9]+)\s+@([0-9.]+)x").unwrap();
    let mut seen = std::collections::HashSet::new();
    let mut items = Vec::new();
    for line in s(&reply, "stdout").lines() {
        let trimmed = line.trim();
        if let Some(cap) = re.captures(trimmed) {
            let name = cap[1].trim();
            let ident = cap[2].trim();
            let resolution = cap[3].trim();
            let scale = cap[4].parse::<f64>().unwrap_or(2.0);
            if !seen.insert((name.to_string(), ident.to_string(), resolution.to_string())) {
                continue;
            }
            let plat = if ident.starts_with("Watch") {
                "watchos"
            } else if ident.starts_with("AppleTV") {
                "tvos"
            } else if ident.starts_with("RealityDevice") {
                "visionos"
            } else if ident.starts_with("iPad") {
                "ipados"
            } else {
                "ios"
            };
            if !filter.is_empty() && filter != "all" && plat != filter {
                continue;
            }
            items.push(json!({
                "name": name,
                "identifier": ident,
                "platform": plat,
                "device_family": device_family(name),
                "profile_id": match_profile_id(name),
                "resolution": resolution,
                "scale": scale,
            }));
        }
    }
    Ok(json!({"models": items, "count": items.len()}))
}

fn list() -> Result {
    let devices = list_devices_raw()?;
    Ok(json!({"devices": devices, "count": devices.len()}))
}

fn create(a: &Value) -> Result {
    let name = device_name(s(a, "name"))?;
    let model = s(a, "model").trim();
    if model.is_empty() || model.len() > 80 {
        return Err(Error::new(
            "invalid_argument",
            "Provide a valid device model name",
        ));
    }
    let gpu = s(a, "gpu");
    let mut args = vec!["device", "create", "--model", model, &name];
    let runtime = s(a, "runtime").trim();
    if !runtime.is_empty() {
        identifier(runtime, "runtime build", Some(r"[A-Za-z0-9._-]{3,48}"))?;
        args.push("--ios");
        args.push(runtime);
    }
    let reply = run_x86sim(&args, 120, true, (!gpu.is_empty()).then_some(gpu))?;
    Ok(json!({
        "device": canonical_id(&name),
        "name": name,
        "model": model,
        "created": true,
        "output": s(&reply, "stdout").trim(),
    }))
}

fn delete(a: &Value) -> Result {
    let name = device_name(s(a, "device"))?;
    let confirm = device_name(s(a, "confirm")).unwrap_or_default();
    if confirm != name {
        return Err(Error::new(
            "confirmation_required",
            format!("Pass confirm: \"{name}\" to delete simulator '{name}'"),
        ));
    }
    if read_frozen_record(&name).is_some() {
        let _ = thaw_device(&name);
    }
    let mut args = vec!["device", "delete", &name];
    if b(a, "stop") {
        args.push("--stop");
    }
    let reply = run_x86sim(&args, 60, false, None)?;
    let code = reply["exit_code"].as_i64().unwrap_or(-1);
    let stdout = s(&reply, "stdout").trim().to_string();
    let stderr = s(&reply, "stderr").trim().to_string();
    if code == 0 {
        return Ok(json!({
            "device": canonical_id(&name),
            "name": name,
            "deleted": true,
            "partial_cleanup": false,
            "output": stdout,
        }));
    }
    if code == 3 && stdout.starts_with("deleted ") {
        let leftover = stdout
            .lines()
            .find(|line| line.trim_start().starts_with("left:"))
            .map(|line| line.trim().to_string());
        return Ok(json!({
            "device": canonical_id(&name),
            "name": name,
            "deleted": true,
            "partial_cleanup": true,
            "leftover": leftover,
            "output": stdout,
        }));
    }
    Err(
        Error::new("tool_failed", format!("x86sim device delete exited {code}"))
            .details(json!({"code": code, "stdout": stdout, "stderr": stderr})),
    )
}

fn start(a: &Value) -> Result {
    let name = device_name(s(a, "device"))?;
    // Ultra-fast path: if frozen via cgroup v2, thaw in <50ms!
    if read_frozen_record(&name).is_some() {
        let thawed = thaw_device(&name)?;
        return Ok(json!({
            "device": canonical_id(&name),
            "name": name,
            "state": "booted",
            "resumed_from_freeze": true,
            "thaw_ms": thawed["thaw_ms"],
        }));
    }
    let bin = require_binary()?;
    let gpu = s(a, "gpu");
    let mut env = tc::environment()?;
    for (k, v) in tuned_env((!gpu.is_empty()).then_some(gpu))? {
        env.insert(k, v);
    }
    let bin_str = bin.to_string_lossy().into_owned();
    let wait_s = n(a, "wait_seconds").min(180);
    let mut steps = vec![json!({"argv": [&bin_str, "start", &name]})];
    if wait_s > 0 {
        steps.push(
            json!({"argv": [&bin_str, "--phone", &name, "wait", "home", wait_s.to_string()]}),
        );
    }
    jobs::submit(
        &format!("Start iOS simulator {name}"),
        json!({
            "steps": steps,
            "cwd": home()?,
            "env": env,
            "timeout": 600,
            "single_active": true,
            "resource": "device",
        }),
    )
}

fn stop(a: &Value) -> Result {
    let name = device_name(s(a, "device"))?;
    if read_frozen_record(&name).is_some() {
        let _ = thaw_device(&name);
    }
    let reply = run_x86sim(&["stop", &name], 60, true, None)?;
    Ok(json!({
        "device": canonical_id(&name),
        "name": name,
        "stopped": true,
        "output": s(&reply, "stdout").trim(),
    }))
}

pub fn snapshot_json(name: &str, compact: bool, diff: bool, ocr: bool, all: bool) -> Result<Value> {
    let mut args = vec!["--phone", name, "snapshot", "--json"];
    if compact {
        args.push("--compact");
    }
    if diff {
        args.push("--diff");
    }
    if ocr {
        args.push("--ocr");
    }
    if all {
        args.push("--all");
    }
    let reply = run_x86sim(&args, 30, true, None)?;
    parse_json_stdout(&reply, "x86sim snapshot")
}

fn snapshot(a: &Value) -> Result {
    let name = device_name(s(a, "device"))?;
    snapshot_json(
        &name,
        b(a, "compact"),
        b(a, "diff"),
        b(a, "ocr"),
        b(a, "all"),
    )
}

fn install_app(a: &Value) -> Result {
    let name = device_name(s(a, "device"))?;
    let app = path(s(a, "path"), true, true)?;
    let launch_bundle = s(a, "bundle_id").trim().to_string();

    // Auto-thaw if frozen before deploying.
    if read_frozen_record(&name).is_some() {
        let _ = thaw_device(&name);
    }

    // Incremental skip check: compare bundle fingerprint against last installed hash.
    let fp = bundle_fingerprint(&app).ok();
    let stamp_dir = home()?.join("ios-sim-deploys");
    let _ = private_dir(&stamp_dir);
    let stamp_file = stamp_dir.join(format!(
        "{name}-{}.json",
        digest(app.to_string_lossy().as_bytes())
    ));
    let mut skipped = false;
    if !b(a, "force") {
        if let (Some(current_fp), Ok(prev)) = (&fp, read_json(&stamp_file, None)) {
            if s(&prev, "fingerprint") == current_fp {
                skipped = true;
            }
        }
    }

    let app_str = app.to_string_lossy().into_owned();
    let mut install_out = String::new();
    if !skipped {
        let reply = run_x86sim(&["--phone", &name, "install", &app_str], 180, true, None)?;
        install_out = s(&reply, "stdout").trim().to_string();
        if let Some(current_fp) = &fp {
            let _ = atomic_json(
                &stamp_file,
                &json!({"fingerprint": current_fp, "path": app, "installed_at": now()}),
            );
        }
    }

    let mut launched = false;
    if !launch_bundle.is_empty() {
        identifier(
            &launch_bundle,
            "bundle identifier",
            Some(r"[A-Za-z0-9][A-Za-z0-9._-]{0,127}"),
        )?;
        run_x86sim(
            &["--phone", &name, "launch", &launch_bundle],
            60,
            true,
            None,
        )?;
        launched = true;
    }

    Ok(json!({
        "device": canonical_id(&name),
        "name": name,
        "path": app,
        "installed": true,
        "unchanged": skipped,
        "fingerprint": fp,
        "launched": launched,
        "bundle_id": (!launch_bundle.is_empty()).then_some(launch_bundle),
        "output": install_out,
    }))
}

fn test(a: &Value) -> Result {
    let name = device_name(s(a, "device"))?;
    let project_path = path(s(a, "path"), true, true)?;
    let bin = require_binary()?;
    if read_frozen_record(&name).is_some() {
        let _ = thaw_device(&name);
    }
    let mut env = tc::environment()?;
    for (k, v) in tuned_env(None)? {
        env.insert(k, v);
    }
    let mut argv_vec = vec![
        bin.to_string_lossy().into_owned(),
        "dev".into(),
        "test".into(),
        "--xctest".into(),
        project_path.to_string_lossy().into_owned(),
        "--phone".into(),
        name.clone(),
    ];
    if !s(a, "filter").is_empty() {
        argv_vec.push("--".into());
        argv_vec.push("--filter".into());
        argv_vec.push(s(a, "filter").to_string());
    }
    jobs::submit(
        &format!("Run iOS XCTest on {name}"),
        json!({
            "steps": [{"argv": argv_vec}],
            "cwd": project_path,
            "env": env,
            "timeout": 1800,
            "single_active": true,
            "resource": "build",
        }),
    )
}

fn control(a: &Value) -> Result {
    let name = device_name(s(a, "device"))?;
    let action = s(a, "action");
    if read_frozen_record(&name).is_some() && action != "aot_status" {
        let _ = thaw_device(&name);
    }
    match action {
        "launch" => {
            let bundle = identifier(
                s(a, "bundle_id"),
                "bundle identifier",
                Some(r"[A-Za-z0-9][A-Za-z0-9._-]{0,127}"),
            )?;
            let r = run_x86sim(&["--phone", &name, "launch", bundle], 60, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "bundle_id": bundle, "output": s(&r, "stdout").trim()}),
            )
        }
        "terminate" => {
            let bundle = identifier(
                s(a, "bundle_id"),
                "bundle identifier",
                Some(r"[A-Za-z0-9][A-Za-z0-9._-]{0,127}"),
            )?;
            let r = run_x86sim(&["--phone", &name, "terminate", bundle], 30, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "bundle_id": bundle, "output": s(&r, "stdout").trim()}),
            )
        }
        "open_url" => {
            let url = s(a, "url").trim();
            if url.is_empty() || url.len() > 2048 || url.contains('\n') || url.contains('\0') {
                return Err(Error::new("invalid_argument", "Provide a valid URL"));
            }
            let r = run_x86sim(&["--phone", &name, "openurl", url], 30, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "url": url, "output": s(&r, "stdout").trim()}),
            )
        }
        "ui" => {
            let setting = s(a, "setting");
            let value = s(a, "value");
            let mut args = vec!["--phone", &name, "ui"];
            if !setting.is_empty() {
                args.push(setting);
            }
            if !value.is_empty() {
                args.push(value);
            }
            let r = run_x86sim(&args, 20, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "output": s(&r, "stdout").trim()}),
            )
        }
        "status_bar" => {
            let mut args: Vec<String> = vec!["--phone".into(), name.clone(), "status_bar".into()];
            if s(a, "value") == "clear" {
                args.push("clear".into());
            } else {
                args.push("override".into());
                if !s(a, "time").is_empty() {
                    args.push("--time".into());
                    args.push(s(a, "time").to_string());
                }
                if !s(a, "battery_level").is_empty() {
                    args.push("--batteryLevel".into());
                    args.push(s(a, "battery_level").to_string());
                }
            }
            let refs: Vec<&str> = args.iter().map(String::as_str).collect();
            let r = run_x86sim(&refs, 20, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "output": s(&r, "stdout").trim()}),
            )
        }
        "biometric" => {
            let mode = if s(a, "value").is_empty() {
                "match"
            } else {
                s(a, "value")
            };
            let r = run_x86sim(&["--phone", &name, "biometric", mode], 20, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "mode": mode, "output": s(&r, "stdout").trim()}),
            )
        }
        "shake" => {
            let r = run_x86sim(&["--phone", &name, "shake"], 20, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "output": s(&r, "stdout").trim()}),
            )
        }
        "orientation" => {
            let value = if s(a, "value").is_empty() {
                "portrait"
            } else {
                s(a, "value")
            };
            let r = run_x86sim(&["--phone", &name, "orientation", value], 20, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "value": value, "output": s(&r, "stdout").trim()}),
            )
        }
        "fold" => {
            let deg = if s(a, "value").is_empty() {
                "0"
            } else {
                s(a, "value")
            };
            let r = run_x86sim(&["--phone", &name, "fold", deg], 20, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "angle": deg, "output": s(&r, "stdout").trim()}),
            )
        }
        "crown" => {
            let delta = if s(a, "value").is_empty() {
                "10"
            } else {
                s(a, "value")
            };
            let r = run_x86sim(&["--phone", &name, "crown", delta], 20, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "delta": delta, "output": s(&r, "stdout").trim()}),
            )
        }
        "logs" => {
            let mut args = vec!["--phone", &name, "logs"];
            if !s(a, "bundle_id").is_empty() {
                args.push(s(a, "bundle_id"));
            }
            let r = run_x86sim(&args, 20, true, None)?;
            Ok(json!({"device": canonical_id(&name), "action": action, "logs": s(&r, "stdout")}))
        }
        "aot_status" => {
            let r = run_x86sim(&["aot", "status"], 20, false, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "output": s(&r, "stdout").trim()}),
            )
        }
        "fidelity" => {
            let mode = match s(a, "value") {
                "fast" | "high" => s(a, "value"),
                "" => "high",
                other => {
                    return Err(Error::new(
                        "invalid_argument",
                        format!("fidelity expects 'fast' or 'high', got '{other}'"),
                    ));
                }
            };
            let r = run_x86sim(&["--phone", &name, "fidelity", mode], 20, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "mode": mode, "output": s(&r, "stdout").trim()}),
            )
        }
        "locale" => {
            let value = s(a, "value").trim();
            if value.is_empty() {
                return Err(Error::new(
                    "invalid_argument",
                    "Provide a locale or language code in value (e.g. de_DE or en-US)",
                ));
            }
            let setting = s(a, "setting");
            let flag = if setting == "language" {
                "--language"
            } else {
                "--locale"
            };
            let r = run_x86sim(
                &["--phone", &name, "locale", flag, value, "--no-wait"],
                30,
                true,
                None,
            )?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "setting": setting, "value": value, "output": s(&r, "stdout").trim()}),
            )
        }
        "timezone" => {
            let zone = if s(a, "value").trim().is_empty() {
                "host"
            } else {
                s(a, "value").trim()
            };
            let r = run_x86sim(&["--phone", &name, "timezone", zone], 20, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "timezone": zone, "output": s(&r, "stdout").trim()}),
            )
        }
        "clone" => {
            let new_name = device_name(s(a, "value"))?;
            let r = run_x86sim(&["--phone", &name, "clone", &new_name], 120, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "clone": canonical_id(&new_name), "output": s(&r, "stdout").trim()}),
            )
        }
        "pair" => {
            let companion = device_name(s(a, "value"))?;
            let r = run_x86sim(&["pair", &name, &companion], 30, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "paired_with": canonical_id(&companion), "output": s(&r, "stdout").trim()}),
            )
        }
        "unpair" => {
            let pair_id = identifier(s(a, "value"), "pair UUID", Some(r"[A-Za-z0-9_-]{4,64}"))?;
            let r = run_x86sim(&["unpair", pair_id], 30, true, None)?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "pair": pair_id, "output": s(&r, "stdout").trim()}),
            )
        }
        "pairs" => {
            let r = run_x86sim(&["list", "pairs", "--json"], 20, false, None)?;
            let pairs = parse_json_stdout(&r, "x86sim list pairs").unwrap_or_else(|_| json!([]));
            Ok(json!({"device": canonical_id(&name), "action": action, "pairs": pairs}))
        }
        "saved_save" => {
            let snap = device_name(s(a, "value"))?;
            let r = run_x86sim(
                &["saved", "save", &name, &snap, "--replace"],
                120,
                true,
                None,
            )?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "saved": snap, "output": s(&r, "stdout").trim()}),
            )
        }
        "saved_list" => {
            let r = run_x86sim(&["saved", "list", "--sizes", "--json"], 20, false, None)?;
            let saved = parse_json_stdout(&r, "x86sim saved list").unwrap_or_else(|_| json!([]));
            Ok(json!({"device": canonical_id(&name), "action": action, "saved": saved}))
        }
        "saved_restore" => {
            let snap = device_name(s(a, "value"))?;
            let r = run_x86sim(
                &["saved", "restore", &snap, &name, "--replace"],
                120,
                true,
                None,
            )?;
            Ok(
                json!({"device": canonical_id(&name), "action": action, "restored": snap, "output": s(&r, "stdout").trim()}),
            )
        }
        _ => Err(Error::new(
            "invalid_argument",
            format!("Unsupported simulator control action: {action}"),
        )),
    }
}

/// Device info payload for `device.info` when targeting a Linux simulator (`sim:<name>`).
pub fn device_info(device: &str) -> Result {
    let name = device_name(device)?;
    let devices = list_devices_raw()?;
    let found = devices
        .into_iter()
        .find(|d| s(d, "name") == name)
        .ok_or_else(|| {
            Error::new(
                "device_not_found",
                format!("No Linux Apple simulator named '{name}'"),
            )
            .remedy("Create one with ios.sim.create or check ios.sim.list")
        })?;
    let endpoints = discover_endpoints(&name).ok();
    Ok(json!({
        "id": canonical_id(&name),
        "platform": "ios",
        "kind": "simulator",
        "simulator": true,
        "device": found,
        "endpoints": endpoints.map(|e| json!({
            "model": e.model,
            "width": e.width,
            "height": e.height,
            "scale": e.scale,
            "simfb_ring": e.simfb_ring,
            "simhid_sock": e.simhid_sock,
        })),
    }))
}

/// Command argv for `device.install` on a Linux simulator (`sim:<name>`).
pub fn install_command(device: &str, app_path: &Path) -> Result<Vec<String>> {
    let name = device_name(device)?;
    if read_frozen_record(&name).is_some() {
        let _ = thaw_device(&name);
    }
    let bin = require_binary()?;
    Ok(vec![
        bin.to_string_lossy().into_owned(),
        "--phone".into(),
        name,
        "install".into(),
        app_path.to_string_lossy().into_owned(),
    ])
}

/// Command argv for `device.app` on a Linux simulator (`sim:<name>`).
pub fn app_command(device: &str, bundle_id: &str, action: &str) -> Result<Vec<String>> {
    let name = device_name(device)?;
    if read_frozen_record(&name).is_some() {
        let _ = thaw_device(&name);
    }
    let bin = require_binary()?;
    let sub = match action {
        "launch" => "launch",
        "stop" => "terminate",
        "uninstall" => "uninstall",
        _ => {
            return Err(Error::new(
                "invalid_argument",
                format!("Unsupported simulator app action: {action}"),
            ));
        }
    };
    Ok(vec![
        bin.to_string_lossy().into_owned(),
        "--phone".into(),
        name,
        sub.into(),
        bundle_id.into(),
    ])
}

/// Command argv for `device.screenshot` on a Linux simulator (`sim:<name>`).
pub fn screenshot_command(device: &str, target: &Path) -> Result<Vec<String>> {
    let name = device_name(device)?;
    if read_frozen_record(&name).is_some() {
        let _ = thaw_device(&name);
    }
    let bin = require_binary()?;
    Ok(vec![
        bin.to_string_lossy().into_owned(),
        "--phone".into(),
        name,
        "screenshot".into(),
        target.to_string_lossy().into_owned(),
    ])
}

/// Command argv for `device.logs` on a Linux simulator (`sim:<name>`).
pub fn logs_command(device: &str, bundle_id: &str) -> Result<Vec<String>> {
    let name = device_name(device)?;
    if read_frozen_record(&name).is_some() {
        let _ = thaw_device(&name);
    }
    let bin = require_binary()?;
    let mut args = vec![
        bin.to_string_lossy().into_owned(),
        "--phone".into(),
        name,
        "logs".into(),
    ];
    if !bundle_id.is_empty() {
        args.push(bundle_id.into());
        args.push("--follow".into());
    }
    Ok(args)
}

/// Submit a `project.run` job targeting a Linux-native iOS simulator (`sim:<name>`).
pub fn submit_project_run(project: &Value, a: &Value, mut env: Value) -> Result {
    if s(a, "platform") != "ios" {
        return Err(Error::new(
            "platform_unsupported",
            "iOS simulator devices only run iOS apps; pass platform ios",
        ));
    }
    let name = device_name(s(a, "device"))?;
    let bin = require_binary()?;
    let root = s(project, "path");
    if read_frozen_record(&name).is_some() {
        let _ = thaw_device(&name);
    }
    if let Some(obj) = env.as_object_mut() {
        for (k, v) in tuned_env(None)? {
            obj.insert(k, json!(v));
        }
    }
    let mut argv_vec = vec![
        bin.to_string_lossy().into_owned(),
        "dev".into(),
        "run".into(),
        root.to_string(),
        "--phone".into(),
        name.clone(),
        "--start".into(),
    ];
    if s(a, "configuration").eq_ignore_ascii_case("release") {
        argv_vec.push("--release".into());
    }
    jobs::submit(
        &format!("Run {} on iOS simulator {name}", s(project, "name")),
        json!({
            "steps": [{"argv": argv_vec}],
            "cwd": root,
            "env": env,
            "exclusive": root,
            "single_active": true,
            "resource": "build",
            "timeout": 3600,
        }),
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn device_name_accepts_canonical_and_bare_names_and_rejects_traversal() {
        assert_eq!(device_name("sim:iphone18").unwrap(), "iphone18");
        assert_eq!(device_name("ipad-pro-13").unwrap(), "ipad-pro-13");
        assert!(device_name("sim:../etc").is_err());
        assert!(device_name("sim:").is_err());
        assert!(device_name("").is_err());
    }

    #[test]
    fn parse_sim_env_reads_quotes_exports_and_comments() {
        let text = r#"
# comment
export SIMFB_RING='/Volumes/SystemRoot/run/user/1000/x86sim-a64-demo-simfb.ring'
SIMULATOR_MAINSCREEN_WIDTH="1206"
SIMULATOR_MAINSCREEN_HEIGHT=2622
SIMULATOR_MAINSCREEN_SCALE=3
"#;
        let map = parse_sim_env(text);
        assert_eq!(
            darwin_to_linux_path(map.get("SIMFB_RING").unwrap()),
            PathBuf::from("/run/user/1000/x86sim-a64-demo-simfb.ring")
        );
        assert_eq!(map.get("SIMULATOR_MAINSCREEN_WIDTH").unwrap(), "1206");
        assert_eq!(map.get("SIMULATOR_MAINSCREEN_HEIGHT").unwrap(), "2622");
        assert_eq!(map.get("SIMULATOR_MAINSCREEN_SCALE").unwrap(), "3");
    }

    #[test]
    fn validate_x86sim_cgroup_dir_rejects_non_x86sim_and_symlinks() {
        let tmp = tempfile::tempdir().unwrap();
        let good = tmp.path().join("user.slice/x86sim-12345.scope");
        fs::create_dir_all(&good).unwrap();
        fs::write(good.join("cgroup.freeze"), b"0\n").unwrap();
        let validated =
            validate_x86sim_cgroup_dir(tmp.path(), "/user.slice/x86sim-12345.scope", "iphone18")
                .unwrap();
        assert_eq!(validated, good);

        // Must refuse user desktop session scopes!
        let bad = tmp.path().join("user.slice/session-2.scope");
        fs::create_dir_all(&bad).unwrap();
        fs::write(bad.join("cgroup.freeze"), b"0\n").unwrap();
        assert!(
            validate_x86sim_cgroup_dir(tmp.path(), "/user.slice/session-2.scope", "iphone18")
                .is_err()
        );

        // Must refuse path traversal and symlinks!
        assert!(validate_x86sim_cgroup_dir(tmp.path(), "../x86sim-1.scope", "iphone18").is_err());
        let link = tmp.path().join("user.slice/x86sim-999.scope");
        std::os::unix::fs::symlink(&good, &link).unwrap();
        assert!(
            validate_x86sim_cgroup_dir(tmp.path(), "/user.slice/x86sim-999.scope", "iphone18")
                .is_err()
        );
    }

    #[test]
    fn bundle_fingerprint_is_deterministic_and_sensitive_to_changes() {
        let tmp = tempfile::tempdir().unwrap();
        let app = tmp.path().join("Demo.app");
        fs::create_dir_all(&app).unwrap();
        fs::write(app.join("Info.plist"), b"plist-v1").unwrap();
        fs::write(app.join("Demo"), b"\xcf\xfa\xed\xfehello").unwrap();
        let fp1 = bundle_fingerprint(&app).unwrap();
        let fp2 = bundle_fingerprint(&app).unwrap();
        assert_eq!(fp1, fp2);
        fs::write(app.join("Demo"), b"\xcf\xfa\xed\xfeworld").unwrap();
        let fp3 = bundle_fingerprint(&app).unwrap();
        assert_ne!(fp1, fp3);
    }
}
