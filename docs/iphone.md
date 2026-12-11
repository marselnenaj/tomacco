# iPhone

Build a Swift app on Linux and run it on an iPhone or iPad over USB. No Mac and no
cloud build host are involved. An optional [Mac route](#the-mac-route) covers Xcode
projects and Apple's Simulator.

**Honest status: a physical iPhone has not been qualified.** The process, HTTP and
socket contracts, the decoding and the setup screens have tests, and the runner
download was really fetched and verified. But no Apple SDK, account login or
iPhone was available during qualification, so compiling, signing and running on a
real phone are all unproven. The same holds for the Mac route: no Mac was
available, so real Simulator use and its latency are unverified. Expect rough edges,
and please report what you find.

## Which route do I need?

| You have | Use |
| --- | --- |
| A new Swift app in xtool's project format | The [Linux route](#from-zero-to-a-running-app) below |
| An Xcode or Flutter iOS project, and no Mac | [Flutter, Xcode projects, crash reports and the App Store](#flutter-xcode-projects-crash-reports-and-the-app-store) |
| An Xcode or Flutter iOS project and a Mac | The [Mac route](#the-mac-route) |
| No iPhone, on x86_64 Linux with Vulkan | [Linux-native Apple simulators (`ios.sim.*`)](#linux-native-apple-simulators) |
| No iPhone and your own iOS restore image | The experimental [virtual iOS device](virtual-ios/README.md) |
| An iPhone to see and control on the desktop, by cable or over Wi-Fi | [See and control the iPhone live](#see-and-control-the-iphone-live) |

The Linux route compiles [xtool](https://github.com/xtool-org/xtool)'s SwiftPM project
format. `project.import_xcode` writes that format for an `.xcodeproj`, and
`ios.flutter_build` builds a Flutter iOS project on Linux by other means; both need the
toolkit [described below](#flutter-xcode-projects-crash-reports-and-the-app-store).

## Linux-native Apple simulators

On x86_64 Linux, Tomacco drives unmodified ARM64 **iPhone, iPad, Apple Watch, Apple TV and Apple
Vision Pro** simulators (**74 models** across iOS, iPadOS, watchOS, tvOS and visionOS 27.x)
out-of-process through GPL-3.0-or-later [x86sim](https://github.com/x86sim/x86sim) with no macOS
VM. Tomacco ships no Apple images, simulator runtimes, SDKs or `x86sim` binaries; `ios.sim.install`
downloads and SHA-256-verifies the pinned `x86sim` AppImage locally, `ios.sim.setup_xcode`
extracts `SimulatorHID`, `CoreSimulatorBridge` and the Swift/iOS SDK from your own `Xcode.xip`,
and `ios.sim.runtime_fetch` downloads official Apple runtimes into your user directory.

- **Desktop app:** Open **Devices → Apple** to browse and create any of the 74 models across all
  five Apple platforms, download official runtimes, import `Xcode.xip`, and start, wake, freeze,
  clone, save/restore or manage simulators. On the **Live device** stage, choose
  **Apple → Simulator on Linux** to auto-start or wake (`<50 ms`) any `sim:<name>` simulator, drag
  and drop `.app` bundles or `.ipa` files onto the frame, run projects (`project.run`) or freeze
  the simulator to 0% CPU in one click.
- **Zero-copy display, input & agent API:** Every simulator appears in `device.list` as
  `sim:<name>` with matching vector frames (`18pro`, `ipadpro13`, `ipadpro11`, `ipadmini`,
  `watchultra`, `watch12`, `appletv4k`, `visionpro`). `runtime.start` maps `SIMFB` directly in
  `NativeView` (`codec: "simfb"`, zero video encode/decode), sends multi-touch, pinches, edge
  gestures, hardware buttons and keys over `simhid.sock`, bridges `SIMAX` into `screen.*` and
  `runtime.observe`, and routes `device.info`, `device.install`, `device.app`, `device.screenshot`,
  `device.capture`, `device.logs`, `project.run` and ARM64 XCTest (`ios.sim.test`) uniformly.
- **Measured on x86_64 Linux (i9-13900K + Radeon RX 6900 XT, `RADV NAVI21`, `udmabuf` zero-copy):**
  63–73 ms full 3x Retina PNG capture (`1206×2622`), 31 ms direct `simhid.sock` tap, 5–12 ms
  Linux `cgroup v2` freeze to **0.0% CPU**, and 0–2 ms thaw (6 ms CLI round-trip wake).

```sh
tomaccoctl call ios.sim.status '{}'
tomaccoctl call ios.sim.install '{}' --wait
tomaccoctl call ios.sim.setup_xcode '{"xcode_xip":"/absolute/Xcode_27.2.xip"}' --wait
tomaccoctl call ios.sim.runtimes '{"platform":"all"}'
tomaccoctl call ios.sim.runtime_fetch '{"build":"24B8117"}' --wait
tomaccoctl call ios.sim.models '{"platform":"all"}'
tomaccoctl call ios.sim.create '{"name":"iphone18","model":"iPhone 18 Pro"}'
tomaccoctl call ios.sim.start '{"device":"sim:iphone18"}' --wait
tomaccoctl call runtime.start '{"platform":"ios","device":"sim:iphone18"}'
# Freeze to 0% CPU via Linux cgroup v2, then wake in <50 ms:
tomaccoctl call ios.sim.freeze '{"device":"sim:iphone18"}'
tomaccoctl call ios.sim.thaw '{"device":"sim:iphone18"}'
# Appearance, clean 9:41 status bar, 2x fast fidelity, clone & Watch/iPhone pairing:
tomaccoctl call ios.sim.control '{"device":"sim:iphone18","action":"ui","setting":"appearance","value":"dark"}'
tomaccoctl call ios.sim.control '{"device":"sim:iphone18","action":"status_bar","time":"9:41","battery_level":"100"}'
tomaccoctl call ios.sim.control '{"device":"sim:iphone18","action":"fidelity","value":"fast"}'
```

## Related projects

[omarchy-apple-dev](https://github.com/joshuaswarren/omarchy-apple-dev) and
[omarchy-ios-kit](https://github.com/JonathanInTheClouds/omarchy-ios-kit) are what to
use for SwiftUI, Flutter iOS and Xcode projects on a real iPhone. The second adds hot
reload and VS Code debugging on top of the first. Tomacco ships no code from either, can
fetch a pinned commit of the first on request and call its scripts, and uses nothing
from the second.

## From zero to a running app

**What this needs:** Swift and xtool in matching versions, an Xcode archive from Apple
for the SDK (Xcode itself does not run on Linux), an Apple account, and an iPhone with
Developer Mode on that trusts this computer. Install libimobiledevice, libusbmuxd
(`iproxy`) and usbmuxd through your distribution, and get the
[go-ios](https://github.com/danielpaulus/go-ios) binary. The commands were checked
against go-ios 1.3.2.

The desktop has all of this in one dialog: **Apple → Set up iPhone** (*iPhone
einrichten*) shows what is missing and offers each step. Agents and scripts use the
same operations:

1. **Check what is there.** `ACTUAL_UDID` below is the real device id from `device.list`.
   `ios.device_status` then says what the phone itself still needs; see
   [Is the phone ready?](#is-the-phone-ready).

   ```sh
   tomaccoctl call settings.configure '{"executables":{"go-ios":"/absolute/go-ios"}}'
   tomaccoctl call ios.doctor '{"path":"/absolute/MyiOSApp"}'
   tomaccoctl call device.list '{"platform":"ios"}'
   tomaccoctl call ios.device_status '{"device":"ACTUAL_UDID"}'
   ```

2. **Log in and import the SDK.** The login opens `xtool auth login` in a local
   terminal, and the credentials stay with xtool: nothing of it reaches a job or an
   MCP response. Get the archive from
   [Apple's download page](https://developer.apple.com/download/all/?q=Xcode). An
   extracted `Xcode.app` or a Darwin `.xtoolsdk` directory works too. Match the Swift
   version as [xtool's Linux instructions](https://github.com/xtool-org/xtool/blob/main/Documentation/xtool.docc/Installation-Linux.md)
   describe.

   Tomacco does not ship this SDK and never downloads it for you. Read Xcode's license
   first. See also the [legal notes](legal.md).

   ```sh
   tomaccoctl call ios.prepare '{"action":"login"}'
   tomaccoctl call ios.sdk_install '{"path":"/absolute/Xcode.xip","slim":true}'
   ```

3. **Prepare the phone.** These return durable jobs. Wait for the first two. Keep the
   tunnel job running while you use developer services on iOS 17 and newer;
   `job.cancel` stops it. Some services need a restart after pairing or after the image
   is mounted. Tomacco never runs sudo for you.

   ```sh
   tomaccoctl call ios.prepare '{"action":"pair","device":"ACTUAL_UDID"}'
   tomaccoctl call ios.prepare '{"action":"developer-image","device":"ACTUAL_UDID"}'
   tomaccoctl call ios.prepare '{"action":"tunnel","device":"ACTUAL_UDID"}'
   ```

4. **Install the automation runner.** `ios.wda_prepare` downloads Appium's official
   WebDriverAgent 16.13.6 device package, checks its pinned SHA-256 and signs and
   installs it with your account. WebDriverAgent is the program on the phone that
   provides video, input and accessibility. Signing can rename its bundle id, so read
   the real one from `ios.apps`.

   ```sh
   tomaccoctl call ios.wda_prepare '{"device":"ACTUAL_UDID"}'
   tomaccoctl call ios.apps '{"device":"ACTUAL_UDID"}'
   ```

5. **Create the app and connect the display.** Connect before starting the app, so that
   the runner does not take the foreground afterwards.

   ```sh
   tomaccoctl call project.create '{"path":"/absolute/MyiOSApp","kind":"xtool","name":"MyiOSApp","organization":"dev.example"}'
   tomaccoctl call runtime.start '{"platform":"ios","device":"ACTUAL_UDID","runner_bundle_id":"INSTALLED_RUNNER_ID"}'
   ```

6. **Build, install and launch.** `project.run` builds, signs and installs with xtool,
   reads the installed bundle id back from the device and launches it with go-ios. A
   failed build or install prevents the launch.

   ```sh
   tomaccoctl call project.run '{"path":"/absolute/MyiOSApp","platform":"ios","device":"ACTUAL_UDID"}'
   ```

To only make an IPA, use `project.execute`:

```sh
tomaccoctl call project.execute '{"path":"/absolute/MyiOSApp","platform":"ios","format":"ipa","sign":true}'
```

### Look inside an IPA

`ios.ipa_inspect` reads an `.ipa` or an `.app` directory without a phone, with Python's
standard library only:

```sh
tomaccoctl call ios.ipa_inspect '{"path":"/absolute/MyiOSApp.ipa"}'
```

It returns the bundle id, version, build, minimum iOS, architectures, the executable's
signature (ad hoc or not, signing identifier, team, the signing certificate's name, expiry
and SHA-1), the entitlements in that signature, and a summary of `embedded.mobileprovision`:
name, team, expiry, kind (development, ad hoc, App Store or enterprise), number of devices
and whether it covers the bundle id and lists the signing certificate. `warnings` names what
would stop an install, such as an expired profile.

It reads what the files claim. It checks no signature, so it cannot tell you a bundle is
genuine. It has unit tests on synthetic files only; no IPA from xtool or Xcode has been read
with it yet.

## Working with the connected iPhone

These operations look at and act on an iPhone connected by USB. Most were tested with
stand-ins only; no iPhone was connected. So they check what Tomacco asks of go-ios,
libimobiledevice and WebDriverAgent and how it reads the answers, not that a real phone
answers that way. The setup, the runner and [the live view](#see-and-control-the-iphone-live)
were checked with an iPhone Air on iOS 27.2.

### Is the phone ready?

`ios.device_status` says in one call whether the phone is connected, paired and trusted,
unlocked, in Developer Mode and has the developer image mounted, and what to do next.

```sh
tomaccoctl call ios.device_status '{"device":"ACTUAL_UDID"}'
```

`next_steps` lists plain sentences, most urgent first, such as "On the iPhone, tap Trust and
enter the passcode." Where Tomacco can do the step, it names the operation, for example
`ios.prepare` with `action:"pair"`. With one iPhone connected, `device` can be left out.

Until the phone is paired, the check uses only libimobiledevice's simple connection, so it
does not make a Trust prompt appear on the phone. It does not check whether a tunnel is
running.

### Logs of one app

`device.logs` with a `bundle_id` keeps the lines of that app's process. The process name is
the app's executable, which `go-ios apps` reports; the job's answer names it as `process`.
`filter` keeps only lines that contain that text.

```sh
tomaccoctl call device.logs '{"platform":"ios","device":"ACTUAL_UDID","bundle_id":"dev.example.MyiOSApp","duration":60}'
```

With libimobiledevice's `idevicesyslog` installed, it does the filtering. Without it, Tomacco
runs `go-ios syslog` and filters the lines itself.

### Apps on the phone

`ios.apps` lists the installed apps; `installed` has one row per app with `bundle_id`, `name`,
`version`, `build` and `executable`. `"all":true` adds Apple's own apps. `device.app` launches,
stops and uninstalls an app with go-ios, as it does on Android. xtool renames the bundle id it
signs (`XTL-` and your team), and you can pass the id without that prefix. iOS has no clearing
of app data: uninstall and install again instead.

```sh
tomaccoctl call ios.apps '{"device":"ACTUAL_UDID"}'
tomaccoctl call device.app '{"platform":"ios","device":"ACTUAL_UDID","bundle_id":"dev.example.MyiOSApp","action":"stop"}'
```

`ios.app_files` lists or copies the files in an app's container (`Documents`, `Library`,
`tmp`) with go-ios. `pull` writes them as one `.tar` archive, as `android.app_files` does.
iOS opens the container of development builds only, such as one `project.run` installed.

```sh
tomaccoctl call ios.app_files '{"device":"ACTUAL_UDID","bundle_id":"dev.example.MyiOSApp","path":"Documents"}'
tomaccoctl call ios.app_files '{"device":"ACTUAL_UDID","bundle_id":"dev.example.MyiOSApp","action":"pull","path":"Documents","output":"/absolute/documents.tar"}'
```

The file list is read from the tree go-ios draws, so it has paths but no sizes or dates.

### UI tests

`testing.run` with `"platform":"ios"` runs the same JSON scenarios as on Android, on iPhones
with a connected `runtime.start` session. The session's WebDriverAgent reads the screen and
taps, so start it first, with the runner from `ios.wda_prepare`.

```sh
tomaccoctl call runtime.start '{"platform":"ios","device":"ACTUAL_UDID","runner_bundle_id":"INSTALLED_RUNNER_ID"}'
tomaccoctl call testing.run '{"path":"/absolute/ui-tests","directory":"/absolute/ui-results","devices":["ACTUAL_UDID"],"platform":"ios"}'
```

How the steps map to WebDriverAgent:

| Scenario | On the iPhone |
| --- | --- |
| `text` | The element's label, or its value when it has no label (a text field) |
| `text_contains` | Part of the label or value |
| `resource_id` | The accessibility identifier |
| `description` | The label |
| `class` | The element type, such as `Button` or `XCUIElementTypeButton` |
| `click`, `long_click` | A tap or a press in the middle of the element |
| `fill` | Tap the field, clear it and type the text |
| `tap`, `swipe` | Coordinates in points, not pixels |
| `key` | `home`, `enter`, `backspace`, `delete` or `tab` |
| `launch`, `stop` | `device.app` through go-ios |

Only elements WebDriverAgent reports as visible are matched. `clickable`, `checked` and
`package` selectors and the `clear` step have no iPhone equivalent and are refused before the
run starts. The report and `junit.xml` are the same as on Android, with a screenshot on
failure; crashes are not read during the run, so use `ios.crash_reports` afterwards. A press
lasts at most one second.

### Screenshots and screen recordings

`device.screenshot` and `device.capture` take a PNG with libimobiledevice's
`idevicescreenshot`, or with `go-ios screenshot` when that is not installed. `ios.record`
records the screen to an MP4: go-ios serves the phone's screenshots as a stream, and ffmpeg,
which must be installed, encodes them. Both need the developer image mounted
(`ios.prepare` with `action:"developer-image"`).

```sh
tomaccoctl call device.screenshot '{"platform":"ios","device":"ACTUAL_UDID","path":"/absolute/screen.png"}'
tomaccoctl call ios.record '{"device":"ACTUAL_UDID","path":"/absolute/screen.mp4","seconds":20,"fps":10}'
```

The recording is a job. `job.send` with `stop` ends it early and keeps what was recorded.
A picture that has not changed or came late is repeated, so the video lasts as long as the
recording; the result says how many distinct pictures arrived. How many the phone delivers
a second was not measured, since no phone was connected. For a smooth live picture, use
[the live view](#see-and-control-the-iphone-live).

### App startup

`profile.startup` with `platform` `ios` launches an app several times and times each launch on
the screen: from `go-ios launch` to the first streamed picture that differs from the one before
and stays different, to `go-ios launch` returning with the app's process, to the screen keeping
still, and to the app's first syslog line. `cold` ends the app with `go-ios kill` before each
launch; `hot` sends it to the background by opening Settings and opens it again. The report has
the same metric names as Android's, such as `startup_cold_median_ms`, for `profile.compare` and
`profile.budget`. It needs go-ios, ffmpeg and the developer image, and on iOS 17 and newer a
tunnel.

```sh
tomaccoctl call profile.startup '{"platform":"ios","device":"ACTUAL_UDID","bundle_id":"dev.example.myapp","mode":"cold","runs":5}'
```

The times are coarse: they cannot be finer than the stream's pictures (`resolution_ms`), and they
include go-ios connecting to the phone for each launch request. The
[agent guide](agents.md#app-performance) says what each number means. Tested with stand-ins for
go-ios and ffmpeg only; not measured on a live phone.

### Profiles and signing certificates

`ios.signing` shows which provisioning profiles there are and how long they last. It reads
the profiles installed on the phone (copied off it with libimobiledevice's
`ideviceprovision` and deleted again afterwards), the profile inside each app xtool built in
the project, and any `.mobileprovision` files you name.

```sh
tomaccoctl call ios.signing '{"device":"ACTUAL_UDID","path":"/absolute/MyiOSApp"}'
```

Each profile lists its team, kind, expiry, `days_left`, the device ids it covers and whether
it covers this phone. `free_account` is true for a profile that lasts 7 days or less, as
profiles from a free Apple account do. `identities` lists the signing certificates those
profiles name and the apps are signed with, with team and expiry. `warnings` names what would
stop an app from installing or opening: an expired profile, one that runs out within 7 days,
or one that does not list the phone. Apps signed with a free account stop opening when their
profile runs out; build and install again with xtool to renew it.

It reads what the files claim and checks no signature. It does not contact Apple and does not
read xtool's login, so it cannot list certificates that are only in your Apple account.

## See and control the iPhone live

The live view shows the phone in the desktop, in its model's frame, and passes your mouse and
keyboard to it. It has two routes: over USB with WebDriverAgent, or over Wi-Fi with AirPlay
screen mirroring and a Bluetooth pointer. Both were checked with an iPhone Air on iOS 27.2.

| | USB | Wi-Fi |
| --- | --- | --- |
| Picture | WebDriverAgent's screenshots, about 18 to 20 a second at full resolution | AirPlay screen mirroring (H.264) |
| Input | WebDriverAgent: taps, and drags that play when you let go | A Bluetooth pointer and keyboard: the phone's pointer follows the mouse |
| Needs | Developer Mode, the developer image, a tunnel and the signed runner (see [Is the phone ready?](#is-the-phone-ready)) | UxPlay 1.73 or newer, open firewall ports, BlueZ and AssistiveTouch |

The model is read from the phone's hardware identifier (`ProductType`, such as `iPhone18,4`),
so the frame is the phone's own. A model without a known identifier shows the bare picture.

### Over USB

Start the session with the runner identifier that `ios.apps` lists for WebDriverAgent:

```sh
tomaccoctl call runtime.start '{"platform":"ios","device":"ACTUAL_UDID","runner_bundle_id":"INSTALLED_RUNNER_ID"}'
```

The picture is WebDriverAgent's MJPEG stream, so it cannot go much above 20 frames a second. A tap
reaches the phone at once; a drag is recorded and played when the mouse button goes up, because
WebDriverAgent runs a gesture only as a whole.

### Over Wi-Fi

1. Install [UxPlay](https://github.com/FDH2/UxPlay) 1.73 or newer.
2. Let the phone reach the receiver. The Omarchy firewall blocks incoming connections, and Tomacco
   starts UxPlay on fixed ports; allow them from your local network, for example:

   ```sh
   sudo ufw allow from 192.168.178.0/24 to any port 7000,7001,7100 proto tcp
   sudo ufw allow from 192.168.178.0/24 to any port 6000,6001,7011 proto udp
   ```

3. Start the receiver. It waits for a phone and keeps running when the phone stops mirroring:

   ```sh
   tomaccoctl call runtime.start '{"platform":"ios","device":"airplay"}'
   ```

   In the desktop, select the Wi-Fi receiver under Apple devices and choose **Start AirPlay**.

4. On the iPhone, open Control Center, then **Screen Mirroring**, then **Tomacco**, and enter the
   AirPlay code the desktop shows. The code is new for each receiver session, so a device on the
   same network cannot mirror without it; agents do not see it. The device window opens by itself
   and closes when the phone stops mirroring.

If the receiver is connected but a newly opened view has no picture, stop Screen Mirroring
on the phone and choose Tomacco again. A new view needs a complete video start picture;
Tomacco keeps a bounded replay for it and shows a waiting explanation when one is missing.
**Restart AirPlay** stops the old receiver before starting another, so they do not compete
for the ports. Select Tomacco again on the phone after restarting. Receiver failures show
the UxPlay or GStreamer error so a stopped receiver is distinguishable from a phone that
has not started mirroring.

AirPlay carries no input. For that, the session serves a Bluetooth LE mouse and keyboard named
**Tomacco** through BlueZ:

1. Turn on Bluetooth on the computer.
2. On the iPhone, turn on **Settings > Accessibility > Touch > AssistiveTouch**.
3. Within two minutes after the phone starts to mirror, pair **Tomacco** in **Settings > Bluetooth**.
   Pairing is open only then and in the two minutes after the receiver starts; outside them
   **Tomacco** is not discoverable and a new pairing is refused. To pair later, stop Screen
   Mirroring and choose Tomacco again. A phone paired before connects without this.

The phone's pointer then sits where the mouse is over the picture: a click is a tap, and a drag
with the button held is a swipe. A fast drag is cut into steps the phone can follow and lifts
where it ended, so a flick flings; let the mouse rest before letting go and the list stops
instead. A press within a few points of an edge goes down on the edge itself, where iOS starts
its edge gestures. Scrolling with the wheel or the touchpad becomes a short swipe in the middle
of the screen, so it never goes Home or opens Notification Center by accident. Turn off
**Drag Lock** in the AssistiveTouch settings, or drags stick. A mouse has one pointer, so there
is no pinch or other gesture with several fingers.

Typing in the window sends the keys themselves, so the phone's own hardware-keyboard layout
makes the characters: set it to your keyboard's layout under **Settings > General > Keyboard >
Hardware Keyboard**. Text from an agent (`text`, `fill`) goes through a US layout. The side
buttons work. These keys and shortcuts reach the phone while its window or the docked device
is active:

| Key | On the iPhone |
| --- | --- |
| Ctrl+Shift+H | Home (Command-H) |
| Ctrl+Shift+B, or the mouse's back button | back: a swipe in from the left edge |
| Ctrl+Shift+A | the App Switcher |
| Ctrl+Shift+N | Notification Center |
| Ctrl+Shift+C | Control Center |

The App Switcher, Notification Center, Control Center and Spotlight (`spotlight`, for
`runtime.input` only) use the consumer keys that [Jalrux's iphone-control](https://github.com/Jalrux/iphone-control)
found iOS to act on; they have not been tried from this receiver yet. An iPhone does not turn
on request, so the device window has no Rotate button for it.

If the phone stops listening, for example after a Bluetooth reconnect, the pointer lets go of any
button it held, and the next press first moves there and rests. Without Bluetooth the session
advertises no input in `input_capabilities`.

Sound plays through UxPlay as it arrives, not on the phone's clock. When it comes late in a burst,
Tomacco keeps at most 100 ms of it waiting for the speaker and drops the oldest, so a Wi-Fi stall
does not leave the sound behind for the rest of the mirror. A sink chosen with `as` in UxPlay's own
startup file (`~/.uxplayrc`) is used as set, without this limit.

A phone paired with Tomacco 1.3 or earlier knows the old device description and does not get the
absolute pointer. Forget **Tomacco** in its Bluetooth settings, and on the computer remove the
phone with `bluetoothctl remove ADDRESS`, then pair again.

### The device window

The device window floats beside your work. The pin on its rail keeps it above the other
windows. Under Hyprland it is pinned through `hyprctl`, so it also shows on every workspace.
Its rail shows only the buttons the session can act on, and what happens (a saved screenshot,
an input the phone did not take) shows in the window itself. Over AirPlay, Home on a phone that
is not paired says how to pair it.

## Flutter, Xcode projects, crash reports and the App Store

These call a pinned commit of Joshua Warren's MIT-licensed
[omarchy-apple-dev](https://github.com/joshuaswarren/omarchy-apple-dev); the Flutter
pipeline in it is the work of [dl-alexandre](https://github.com/dl-alexandre). Tomacco does
not ship that code, and nothing is fetched until you ask. Its authors' own claims about
what it does are theirs; what follows is what happened here.

| Operation | State on the machine it was written on |
| --- | --- |
| `ios.toolkit_install` | **Run for real** on Arch with Swift 6.4: its recipe without an archive, stopping at the SDK step as described, then the operation with Xcode 27.2. Your own xtool and SDK were unchanged afterwards. |
| `project.import_xcode` | **Run for real** on a one-target SwiftUI fixture; `project.execute` built the adapter into an arm64 `.app` with stock xtool 1.20.1. Real projects were not tried. |
| `ios.crash_symbolicate` | **Run for real** on upstream's synthetic report and Mach-O fixtures. No crash from a device was read. |
| `ios.store_ship` | **Run for real** without a key on a new SwiftUI project with an icon: built, signed with the local TEST identity, and 41 of 41 offline checks passed. The key route and the upload are **tested with fakes only**: no App Store Connect account was used. |
| `ios.flutter_setup`, `ios.flutter_build` | **Untested in Tomacco.** Flutter was not installed, so only fakes ran. Upstream reports Flutter 3.47.6 working. |

**Set it up.** The first call fetches the checkout into `~/.local/share/tomacco/apple-dev`.
That is enough for `project.import_xcode` and `ios.crash_symbolicate`.

```sh
tomaccoctl call ios.toolkit_install '{}'
tomaccoctl call ios.doctor '{}'
```

`ios.doctor` has a `linux_toolkit` section: the commit, what is installed and, under
`missing`, each thing still needed with its remedy. It does not count towards `ready`.

Flutter and App Store builds also need upstream's toolchain, which takes a few minutes
to build and about 15 GB. Name the Xcode archive you downloaded yourself:

```sh
tomaccoctl call ios.toolkit_install '{"toolchain":true,"xcode_xip":"/absolute/Xcode.xip"}'
```

This runs `install-toolchain.sh --mode full --user-only` with `HOME` pointing into Tomacco's
data directory. What that means:

- **It runs no sudo or AUR helper.** Upstream's normal route installs packages with
  `sudo pacman` and `yay`; `--user-only` skips that, and a `sudo` that refuses is first on
  `PATH`. What it would have installed is yours to install, and a missing package stops
  the operation with the command to run. On Arch:
  `sudo pacman -S --needed zip base-devel git libimobiledevice openssl poppler libheif llvm rsync`.
- **It downloads nothing from Apple.** Without `xcode_xip` it stops at the SDK step and
  reports `sdk_ready:false`. It does fetch other things; [privacy](privacy.md) lists them.
- **Upstream's no-Xcode mode is left out on purpose.** That mode can pull Apple's iOS
  update from Apple's servers by itself. No operation selects it.
- **It leaves your xtool, SDK and Swift as they are.** Upstream's script would replace
  `~/.local/bin/xtool` with its fork and, finding an SDK with an older stamp, want it
  rebuilt, and it patches build defaults inside the Swift toolchain it finds. Here it gets
  a private xtool and SDK and a copy of your toolchain (a reflink where the filesystem
  allows). `xtool` and `ios.sdk_install` keep working as before.
- **So there are two SDKs**, and `ios.sdk_install` does not feed the private one: the fork
  refuses its stamp (`epoch=2` from xtool 1.20.1, `epoch=4` required). The same Apple
  license applies to both.

**Xcode project.** This writes `omarchy-xtool/` beside the project, with symlinks to your
sources, and returns what it could not map as `warnings`. Then build it as any xtool
project. CocoaPods, Objective-C sources and run-script phases are among what it warns about.

```sh
tomaccoctl call project.import_xcode '{"project":"/absolute/MyApp.xcodeproj"}'
tomaccoctl call project.execute '{"path":"/absolute/omarchy-xtool","platform":"ios"}'
```

**Crash report.** The result has the exception, the faulting thread's `frames` and
`last_exception_backtrace`. Pass the app's executable to resolve stripped frames; files
match by `LC_UUID`, not by name.

```sh
tomaccoctl call ios.crash_symbolicate '{"report":"/absolute/crash.ips","binaries":["/absolute/MyApp.app/MyApp"]}'
```

To get the reports off a USB-connected iPhone, `ios.crash_reports` lists them with go-ios and, given a
directory, copies them there. iOS names a report after its process and date, so `MyApp*` selects one
app's. `copied` lists each file's `path` and `sha256`. This needs only go-ios, not the checkout above.

```sh
tomaccoctl call ios.crash_reports '{"device":"ACTUAL_UDID","pattern":"MyApp*"}'
tomaccoctl call ios.crash_reports '{"device":"ACTUAL_UDID","pattern":"MyApp*","directory":"/absolute/crashes"}'
```

`ios.crash_reports` has unit tests only: no iPhone was connected while it was written, so its reading of
go-ios's output has not met a real phone.

**Flutter (untested in Tomacco).** Install Flutter yourself first. `ios.flutter_setup` is needed
once per Flutter version: it downloads about 7 GB from Google's servers, runs prebuilt
tools from there, and replaces `gen_snapshot_arm64` in your Flutter install, keeping the
original beside it as `gen_snapshot_arm64.macos`. The job's `metadata` names the unsigned
`Runner.ipa` and `Runner.app`.

```sh
tomaccoctl call ios.flutter_setup '{}'
tomaccoctl call ios.flutter_build '{"path":"/absolute/flutter_app"}'
```

Upstream's limits: release mode, arm64 devices, plugins with a `Package.swift`. No debug
build, hot reload or simulator, and the result is for iPhones, not the virtual device.

**App Store.** Without a key this checks the whole path with a local TEST identity, which
Apple rejects. With `upload` it sends the IPA to App Store Connect and prints Apple's
processing result. It never submits for review. You create a team key and the app record
once in App Store Connect. A project needs an app icon, or the offline validation fails the
job and names it: an `AppIcon.appiconset` with a 1024x1024 image in `Sources/MyiOSApp/Assets.xcassets`.

```sh
tomaccoctl call ios.store_ship '{"path":"/absolute/MyiOSApp"}'
tomaccoctl call ios.store_ship '{"path":"/absolute/MyiOSApp","upload":true,"key_id":"ABCDE12345","issuer_id":"12345678-1234-1234-1234-123456789abc","key_path":"/absolute/AuthKey_ABCDE12345.p8"}'
```

The `.p8` must be readable only by you, and only its path is passed on; the key ID and
issuer ID appear in the job record, as they do for `apple.store`. See
[privacy](privacy.md#credentials). `flutter/ship.sh` and `ship.sh --device` are not wrapped.

## Reference

**What you get on the phone.** The stream carries the real status bar and app.
WebDriverAgent supports Unicode text and field replacement, tap, swipe, an explicit
orientation, PNG capture and XML accessibility.

**What you do not get.** A gesture runs when you release it; this is not continuous
finger streaming. Pinch, shake, hinge, and hardware or sensor emulation are not
implemented on this route. Video is MJPEG capped at 30 frames per second. For
scenarios across iPhones see [UI tests](#ui-tests).

**How it connects.** The runtime owns a `go-ios runwda` process and `iproxy` forwards
bound to 127.0.0.1, which carry the runner's HTTP and video over USB. No public port is
opened. `runner_mode:external` attaches to a runner already running on that device; the
default is `xctest`, and a plain launch of the runner app is not enough. A per-device
lock prevents two Tomacco sessions from controlling one iPhone.

**Choosing the bundle id.** An ambiguous id at launch is an error. Pass the exact
`bundle_id` from `ios.apps`. `device.install` needs a signed IPA. For screenshots see
[Screenshots and screen recordings](#screenshots-and-screen-recordings), for logs
[Logs of one app](#logs-of-one-app).

**The desktop.** `preview.configure` with `native:{platform:"ios",apple_target:"device",setup:true}`
shows the setup dialog without implying a connected device.

**Limits of a Linux build.** Device and iOS support and Apple's developer services
remain prerequisites. Swift debugging on Linux does not qualify remote debugging on iOS.

## The Mac route

Use your own or a hosted Mac with Xcode, an installed iOS Simulator runtime and SSH key
access. Tomacco supplies no Mac, SDK or signing account. Builds of general Xcode and
Flutter iOS projects run on the Mac.

**Connect the Mac.** Use an existing SSH host alias. Tomacco does not disable host
verification.

```sh
tomaccoctl call remote.configure '{"name":"mac","host":"my-ssh-mac","directory":"/Users/me/Projects/MyApp"}'
tomaccoctl call remote.check '{"name":"mac"}'
tomaccoctl call remote.sync '{"name":"mac","path":"/absolute/MyApp"}'
tomaccoctl call remote.run '{"name":"mac","argv":["xcodebuild","-list"]}'
```

- `remote.run` takes an argument array, quoted across SSH. It can call `xcodebuild`,
  `xcrun simctl`, tests and exports in the workspace.
- `remote.fetch` retrieves workspace-relative artifacts.
- Sync leaves out common credentials and caches and deletes nothing on the Mac. Check
  your project's own secret file names before choosing the root.

**Live Simulator.** On the Mac, install Meta's companion. Tomacco speaks its gRPC protocol
directly and does not need the Python client.

```sh
brew install facebook/fb/idb
```

Then, with a UUID from the first call:

```sh
tomaccoctl call apple.devices '{"remote":"mac"}'
tomaccoctl call runtime.start '{"platform":"ios","remote":"mac","device":"SIMULATOR_UUID"}'
```

Tomacco boots the Simulator, starts the companion and forwards a private Unix socket through
SSH. Startup can outlast the first 30-second call; a timeout returns a session id for
`runtime.state`. Newer input (orientation, pinch, hinge, accessibility value changes)
needs a companion and Simulator that support it, and an unsupported request returns the
companion's real error. Hinge input cannot make a non-foldable runtime fold.

**Build and test.**

```sh
tomaccoctl call apple.project '{"remote":"mac","project":"MyApp.xcodeproj"}'
tomaccoctl call apple.build '{"remote":"mac","path":"/absolute/MyApp","project":"MyApp.xcodeproj","scheme":"MyApp","destination":"platform=iOS Simulator,id=SIMULATOR_UUID"}'
```

Wait for the job. Its `metadata.products` names the products directory relative to the
remote workspace. Use the `Debug-iphonesimulator/MyApp.app` there with `apple.simulator`
`action=install`, then `action=launch` with the app's bundle id.

- `apple.test` runs XCTest and retrieves an xcresult archive even when tests fail.
- `apple.archive` and `apple.export` produce device distribution artifacts. A Simulator
  `.app` and a signed device IPA are different things.
- `apple.store` validates and uploads through the Mac. A live submission has not been
  qualified, and contract tests are not proof of an upload.

Apple's [Simulator is part of Xcode on macOS](https://developer.apple.com/xcode/system-requirements/).
Projects such as [touchHLE](https://github.com/touchHLE/touchHLE) target early iPhone
applications, not modern SwiftUI.
