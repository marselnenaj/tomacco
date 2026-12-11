# Tomacco 1.7.0

Tomacco 1.7.0 adds **Linux-native Apple simulators** (`ios.sim.*`, `sim:<name>`) powered
out-of-process by GPL-3.0-or-later [x86sim](https://github.com/x86sim/x86sim), with zero-copy
shared-memory live rendering in Tomacco's native Qt desktop, direct HID input, accessibility
trees and zero-CPU Linux cgroup v2 freeze/thaw. It follows [1.6.0](RELEASE_NOTES_1.6.0.md).

## Highlights

- Linux-native iOS, iPadOS, watchOS, tvOS and visionOS 27.2 simulators on x86_64 Linux with no macOS VM (`ios.sim.*`).
- Zero-copy `SIMFB` shared-memory frame ring rendering in `NativeView` at 60 fps with zero video encode/decode overhead.
- Direct `simhid.sock` multi-touch, pinch, edge gesture, hardware button and keyboard input, plus fast Rust RGB24 PNG captures.
- Zero-CPU Linux cgroup v2 freeze (`ios.sim.freeze`) and sub-50 ms instant wake (`ios.sim.thaw`).
- `SIMAX` accessibility trees wired into `screen.*` and `runtime.observe`, plus `project.run` and ARM64 XCTest (`ios.sim.test`) on `sim:<name>`.

## Linux-native Apple simulators

Tomacco now exposes 17 typed `ios.sim.*` operations (313 operations in all) and lists simulator
devices as `sim:<name>` alongside Android emulators and connected phones in `device.list`,
`capabilities`, `runtime.start` and `project.run`.

- **Engine and setup.** `ios.sim.install` fetches and SHA-256-verifies the pinned GPL-3.0-or-later
  `x86sim` AppImage into Tomacco's data directory (with automatic `APPIMAGE_EXTRACT_AND_RUN=1`
  fallback when `/dev/fuse` is unavailable). `ios.sim.setup_xcode` extracts `SimulatorHID`,
  `CoreSimulatorBridge` and the Swift/iOS SDK from your own `Xcode.xip`, and
  `ios.sim.runtime_fetch` downloads official Apple 27.x simulator runtimes with disk-space guards.
- **Zero-copy Qt desktop live view.** When `runtime.start` attaches to `sim:<name>`, `NativeView`
  maps `SIMFB` directly (`codec: "simfb"`), stamps `want_ns` only while a viewer is open so
  `backboardd` idles cleanly, and copies BGRA frames straight into `QImage::Format_RGB32` with
  lock-free seqlock verification.
- **Performance and host tuning.** Every simulator invocation uses a persistent 4 GiB Vulkan
  shader cache (`MESA_SHADER_CACHE_DIR` and `__GL_SHADER_DISK_CACHE_PATH`), automatic swiftly
  runtime library resolution for `xtool`, SHA-256 app-bundle fingerprinting to skip redundant
  reinstalls, and host readiness reporting (`amd-radv-udmabuf-zero-copy`,
  `nvidia-vulkan-external-memory-host`, `intel-anv-vulkan`, `cpu-lavapipe`, `cgroup v2`, `zram`).
- **Instant freeze/thaw.** `ios.sim.freeze` freezes a simulator's dedicated `x86sim-*.scope`
  cgroup v2 to 0% CPU (refusing non-dedicated scopes and symlinks), and `ios.sim.thaw` or
  `ios.sim.start` wakes it back up in milliseconds.

## Compatibility and legal notice

Tomacco ships no Apple binaries, simulator runtimes or `x86sim` binaries. `x86sim` is invoked
strictly out-of-process under GPL-3.0-or-later; users supply their own `Xcode.xip` and obtain
Apple runtimes under applicable terms. All 50 translated desktop catalogs plus English cover
all 1,918 interface strings.

The [changelog](../CHANGELOG.md) lists every change.
