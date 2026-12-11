# Tomacco 1.8.0

Tomacco 1.8.0 brings **all 74 Linux-native Apple simulator models** (iPhone, iPad, Apple Watch,
Apple TV and Apple Vision Pro) into the desktop app with dedicated management dialogs, matching
vector device frames, unified `device.*` routing, one-click freeze/wake controls and slim
scrollbars. It follows [1.7.0](RELEASE_NOTES_1.7.0.md).

## Highlights

- **Apple Simulators on Linux in the desktop app.** Create, browse and manage all 74 Apple device models across iPhone, iPad, Apple Watch, Apple TV and Apple Vision Pro directly under **Devices → Apple**, including official runtime downloads and `Xcode.xip` setup.
- **Live Device integration.** Choose **Apple → Simulator on Linux** directly from the main device bar to auto-start or wake (`<50 ms`) any `sim:<name>` simulator, drag-and-drop `.app`/`.ipa` bundles onto the live frame, run projects, or freeze to 0% CPU in one click.
- **New hardware frames.** Added vector device frames for iPad Pro 13-inch, iPad Pro 11-inch, iPad mini, Apple Watch Ultra, Apple Watch Series 12, Apple TV 4K and Apple Vision Pro in `assets/models.json`.
- **Unified `device.*` routing & richer `ios.sim.control`.** `device.info`, `device.install`, `device.app`, `device.screenshot`, `device.capture` and `device.logs` now route seamlessly to `sim:<name>` simulators; `ios.sim.control` adds `fidelity`, `locale`, `timezone`, `clone`, Watch/iPhone `pair`/`unpair`/`pairs`, and CoW `saved_save`/`saved_list`/`saved_restore`.
- **UI polish.** Slimmer 4 px rounded scrollbars across the desktop and no vertical scrollbar overlapping the narrow 48 px navigation icon rail.

## Fixes

- Fixed `ios.sim.runtimes` parsing when `x86sim` appends `(downloaded)` and detected installed runtimes by build directory name.
- Fixed `ios.sim.create` runtime selection to pass `--ios <runtime>` to `x86sim`.
- Fixed duplicate `sim:<name>` entries in the Live Device target picker on `device.list` refresh and deduplicated identical `x86sim device models` rows.

## Compatibility and legal notice

Tomacco ships no Apple images, simulator runtimes, SDKs or `x86sim` binaries. `x86sim` is invoked
strictly out-of-process under GPL-3.0-or-later; users supply their own `Xcode.xip` and download
Apple runtimes locally. All 50 translated desktop languages plus English cover all 2,025 strings.

The [changelog](../CHANGELOG.md) lists every change.
