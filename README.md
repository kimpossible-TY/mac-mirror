# Mac Mirror

<img src="assets/MacMirror.png" width="96" alt="Mac Mirror">

**Native ~1.3 MB C++17 / Direct3D 11 macOS Screen Sharing viewer for Windows — zero admin privileges, zero external DLLs, built for TCP-only / UDP-blocked networks.**

Mirror your Mac onto any locked-down or shared Windows PC (lab, campus, office, library) without admin rights, without installing kernel VPN drivers, and without sacrificing visual smoothness over high-latency TCP/DERP relays.

---

## Optional 1080p H.264 video

The same Windows viewer handles video, keyboard, pointer and audio. The Mac Mirror
settings app includes a ScreenCaptureKit and VideoToolbox sender. Normal Screen
Sharing is still required for sign-in, input and fallback.

1. On the Mac, build and install the app from the repository root, then allow
   screen recording when prompted.

   ```sh
   bash mac_mirror_helper/build.sh mac_mirror_helper/mac-mirror-helper
   bash mac_mirror_helper/install_settings.sh mac_mirror_helper/mac-mirror-helper
   open -n "$HOME/Applications/Mac Mirror.app" --args --authorize-video
   ```

2. On Windows, install the current launcher and viewer. Run
   `python -m pip install av==19.2.0` in the launcher's Python environment.
   Configure OpenSSH for noninteractive login with a verified host key.
3. Run `mac-mirror --video-ssh my-mac`, replacing `my-mac` with the SSH alias
   of the **same Mac** selected for Screen Sharing. The two destinations are
   configured independently. Set `MAC_MIRROR_VIDEO_SSH` for repeat use with
   a single Mac. Use `mac-mirror --rfb-only` to skip video.

The launcher starts video after sign-in. The Mac's main display and Screen Sharing framebuffer must both be 1920 × 1080 for this mode. It uses a fixed 1920 × 1080 frame
and targets up to 60 FPS. Actual cadence depends on screen updates, encoding
and network conditions. If video stops, the viewer falls back to Screen Sharing.

## Key Features

- **Non-Admin Userspace Tailscale Direct SOCKS5**
  Extracts `tailscale.exe` / `tailscaled.exe` directly from the official MSI via `msiexec /a` into `%LOCALAPPDATA%\Programs\tailscale` and connects `mac-mirror-viewer.exe` straight to `tailscaled`'s local SOCKS5 proxy (`127.0.0.1:1055`) — **zero extra TCP relay hop** and zero UAC prompts.
- **Zero External Runtime DLLs**
  Statically linked C++17 (`-static -static-libgcc -static-libstdc++`) targeting only built-in Windows system DLLs (`d3d11`, `dxgi`, `d2d1`, `dwrite`, `ws2_32`, `bcrypt`, `dwmapi`, `imm32`, `ole32`, `shell32`, `gdi32`, `user32`).
- **Apple Diffie-Hellman (`SecurityType 30`) + VncAuth + Shared-PC Memory Scrubbing**
  Full 4096-bit RFC 3526 Group 16 Apple DH authentication (using Windows CNG `bcrypt`) and DES VncAuth fallback. Credentials exist only in RAM and are explicitly wiped via `volatile` scrubbing immediately after submission and on exit; never persisted to disk.
- **Low-Latency RFB Engine for TCP-Only Networks**
  - **Early Pipelining**: sends the next `FramebufferUpdateRequest` before finishing payload decode to hide RTT.
  - **CopyRect Priority**: preserves server-side scroll/move blits before ZRLE/Zlib/Raw fallbacks.
  - **FBUR Stall Recovery Watchdog**: automatically detects and recovers stalled frame update requests over jittery DERP relays.
  - **Adaptive / Sharp / Turbo Quality Modes**: dynamically adjusts pixel format (16-bit RGB565 vs 32-bit TrueColor) and encoding mix for responsiveness.
- **Built-in D3D11 SM4.0 Hybrid Frame Generation + Rigid 2D Text Scroll Smoothing**
  Runs entirely on the Windows GPU (with WARP fallback) using embedded HLSL shaders:
  - **Multi-Scale Optical Flow (`1/8 → 1/4 → 1/2`)** for fast, dense motion estimation.
  - **3-Layer RGB-Residual CNN (`8 → 16 → 16 → 7`)** with pre-trained weights (`neural_flow_weights.h`) for occlusion-aware motion synthesis.
  - **Zero-Lag Ping-Pong & CNN Caching**: eliminates redundant shader dispatches when source frames repeat.
  - **Anti-Motion-Sickness Rigid 2D Scroll Interpolation**: takes priority over optical-flow/CNN warping during text/code scrolling (up to ±520px Retina vertical & horizontal), automatically trims stationary sticky headers/sidebars, composites `prev` + `curr` edges with zero duplicated lines, and uses interval-matched critically-damped velocity-preserving glide across wheel, touchpad, scrollbar drag, and navigation keys.
- **AirPods-ANC-Inspired Phase-Bucket Periodic Animation Learner**
  Detects repeating UI/media loops (spinners, loading bars, animated backgrounds, GIFs, looping video) up to **12 seconds** across **128 phase buckets** (capped at **64 MB RGB565**) and plays them locally at native monitor refresh rate even while the network stalls.
- **Seamless In-Place Magic Text Overlay (0ms Local Predictive Typing)**
  Detects active text fields via a hybrid **macOS Accessibility helper (`mac-mirror-helper`) + automatic client-side fallback** (RFB I-beam cursor + blinking caret pixel detector), samples the exact pre-typing input background/text colors and mid-sentence right-side pixels, and renders English + full Korean 2-bulsik (두벌식) typing locally at **0ms** while a **FIFO paced keystroke queue** eliminates out-of-order `BackSpace` drops on `screensharingd` and locally cancels unsent typos before they hit the wire. Automatically suppresses itself in password / `AXSecureTextField` / `IsSecureEventInputEnabled` prompts.
- **Native macOS UX on Windows**
  - **Bidirectional Audio (Windows Mic ↔ Mac Virtual Mic + Mac Speaker → Windows)**: built-in Windows WASAPI engine (zero external DLLs) paired with a dedicated sandbox-safe macOS CoreAudio HAL driver (`MacMirrorAudio.driver`) and 4:1 IMA ADPCM streaming over TCP/SOCKS5 (port `5902`). Windows only captures your microphone on demand when a Mac app is actively listening to `Mac Mirror Microphone`, and `mac-mirror-helper` automatically switches/restores macOS default audio devices on connect/disconnect.
  - **0ms Local Vector macOS Cursor**: Direct2D retina-sharp pointer rendered at full local frame rate with configurable scale (`1.0x–4.0x`).
  - **Bidirectional UTF-8 Clipboard Sync**: seamless copy/paste between Windows and macOS (`ClientCutText` / `ServerCutText`).
  - **Smart Keyboard Remapping**: automatic `Ctrl ↔ Cmd` swapping (`Ctrl+C/V/X/Z/A/S` act as `⌘C/V/X/Z/A/S`), plus Korean **Hangul / Right-Alt** language switching.

---

## Quick Start (Windows — No Admin Required)

Run in PowerShell:

```powershell
irm https://raw.githubusercontent.com/kimpossible-TY/mac-mirror/main/install.ps1 | iex
```

What the installer does:
1. Extracts userspace Tailscale (`tailscale.exe`, `tailscaled.exe`) to `%LOCALAPPDATA%\Programs\tailscale`.
2. Downloads and SHA-256 verifies `mac-mirror-viewer.exe` from the latest GitHub release into `%LOCALAPPDATA%\Programs\mac-mirror` (falling back to TigerVNC 1.16.2 if unavailable).
3. Installs `mac_vnc_tunnel.py` and registers `mac-mirror` and `mac-mirror-stop` in your PowerShell profile and `PATH`.
4. Starts userspace `tailscaled`, signs in to Tailscale if needed, auto-detects your online macOS peer, and launches `mac-mirror-viewer.exe`.

### Installer Options

Download `install.ps1` locally to pass parameters:

```powershell
# Install without launching immediately
.\install.ps1 -SkipLaunch

# Force update binaries to the latest release
.\install.ps1 -Update

# Connect to a specific Mac IP or Tailscale peer name
.\install.ps1 -MacHost 100.64.0.10
.\install.ps1 -MacPeer my-macbook

# Non-interactive Tailscale login with an auth key
.\install.ps1 -TailscaleAuthKey tskey-auth-...
```

> **Leaving a shared PC?** Run:
> ```powershell
> mac-mirror-stop --logout
> ```
> This terminates the viewer, stops `tailscaled`, logs out of Tailscale, and deletes `~/.tailscale/tailscaled.state`.

---

## macOS Host Setup

1. **Enable Screen Sharing**:
   Open **System Settings → General → Sharing → Screen Sharing** and turn it **On**.
   *(Tip: Under the info `ⓘ` button, you can allow macOS user login via Apple DH or optionally set a VNC password.)*
2. **Install & Sign In to Tailscale on macOS**:
   Install Tailscale (App Store, Homebrew, or standalone CLI) and sign in to the same tailnet — or share your Mac node via Tailscale Node Sharing.
3. On Windows, run `mac-mirror`. It automatically finds your online `macOS` peer in `tailscale status --json` and connects to port `5900` over Tailscale's local SOCKS5 proxy.
4. *(Optional — Recommended for pixel-exact Magic Typing & automatic password-field / Korean-English sync)* Build & run `mac-mirror-helper` on your Mac:
   ```bash
   ./mac_mirror_helper/build.sh mac_mirror_helper/mac-mirror-helper
   ./mac_mirror_helper/mac-mirror-helper --prompt-permission
   ```
   Grant Accessibility permission once when prompted. The helper listens on TCP port `5901` (Tailscale/LAN/localhost by default). Its context messages contain display and text geometry, font and input metadata, secure-field status, and temporary numbers for the foreground app and window along with its bounds. The numbers are zero in secure fields. Context messages omit app names, process IDs, document titles and typed text. Clipboard sync uses separate messages. Without the helper, the viewer uses client-side I-beam and blinking caret detection.
5. *(Optional — Bidirectional Microphone & System Audio)* Install the dedicated CoreAudio virtual audio driver once on your Mac:
   ```bash
   ./mac_mirror_audio_driver/install.sh
   ```
   This builds and installs `/Library/Audio/Plug-Ins/HAL/MacMirrorAudio.driver` (`Mac Mirror Microphone` + `Mac Mirror Speaker`) and restarts `coreaudiod`. When `mac-mirror-helper` is running (listening for audio on TCP port `5902`), it automatically routes Mac system audio to Windows and forwards your Windows microphone whenever any Mac app (Zoom, Discord, Chrome, Dictation, Voice Memos, etc.) records from `Mac Mirror Microphone`, then restores your original macOS default audio devices on disconnect. Pass `--no-auto-switch-audio` to `mac-mirror-helper` to manage macOS Sound settings manually, or run `./mac_mirror_audio_driver/uninstall.sh` to remove the driver.

### Persistent learning and storage

Run `bash mac_mirror_helper/install_launchagent.sh` to install the login helper
and **Mac Mirror** under the current user's Applications folder. Open
the settings app, choose a local folder or an external SSD, and enable
learning. Automatic backup is a separate option. Choose a local Google
Drive sync folder for backup. Both options are off on a fresh install.
The helper needs Accessibility and access to the chosen folders in its
own login session. Running a permission check in Terminal alone does not
verify login-service access.

The helper keeps a private key and settings in
`~/Library/Application Support/mac-mirror`. It writes authenticated,
encrypted numeric batches to `Learning-v1` under the primary folder and
copies them to `Datasets-v1` under the backup folder. The training files
exclude screen images, text, URLs, paths, window titles and app names.
App-specific pseudonyms and their order still reveal activity patterns.
Export a recovery key to a separate safe location before relying on the
backup. See the [Korean setup, recovery and Colab guide](tools/learning/README.md).

For optional automatic on-device retraining, enable learning and backup,
then run `bash tools/learning/install_local.sh` with uv installed. The Mac
checks for new transitions every five minutes. A new installation uses CPU
by default. On Apple Silicon, `bash tools/learning/install_local.sh --backend mlx`
selects the MLX GPU implementation with CPU recovery. You can also select
`--backend mps` or `--backend cpu`. Reinstalling without a flag keeps the choice.
It compares a GRU and a Transformer against the online and active predictors,
then hands off encrypted rules through the local backup folder. No Colab
session is needed. See the [local training guide](tools/learning/README.md).

### Personalized app switching

The Windows viewer in this checkout enables `--predictive-switch auto` for the
current connection. It requires the matching Mac helper with Accessibility
access. With an older or unavailable helper the viewer waits for RFB as usual.
The release pinned by the installer predates these options. To compare the same
new viewer with and without app previews, run one command at a time.

```powershell
python .\mac_vnc_tunnel.py --connect --viewer .\mac-mirror-viewer.exe --predictive-switch auto
python .\mac_vnc_tunnel.py --connect --viewer .\mac-mirror-viewer.exe --predictive-switch off
```

The viewer observes remote Command+Tab (Ctrl+Tab with the default key swap),
the reverse shortcut and left clicks outside the foreground window. It learns
the last 32 confirmed transitions in memory, separately by gesture. It uses
the previous and current app when possible, falling back to the current app.
A candidate needs at least two observations and 75% support. The viewer never
opens an app on its own.

On a switch gesture the viewer may copy the outgoing window rectangle from
the received framebuffer. A preview requires confirmation from the Mac of
the predicted app, exact window and unchanged bounds. The rectangle must
fit on the main display and within the selected view. Other windows, tabs,
notifications and unsaved edits may have changed since capture. Treat the
small **이전 화면** label as a reminder that the image may be stale. The
viewer discards a preview on the next RFB frame, new input or after 650 ms.
If pixels arrive first, it keeps them. This affects perceived response time,
not the network or remote app startup time.

The cache holds up to six window images in Direct2D memory, one per app,
with a 96 MiB pixel budget and 30-second lifetime. It can contain sensitive
visible text. The viewer drops images and transition history on focus loss,
helper loss, reported secure input, display reset or disconnect. It writes
neither to disk. A separately enabled Mac learner can supply a prior when
the viewer lacks two local votes. The prior must match a known window
from this session. A fully visible, non-overlapping prior window can
receive one bounded RFB refresh per dwell, up to 2,097,152 pixels. There
is no offscreen window capture. Use `--predictive-switch off` to disable
the window cache. With both prediction flags off the viewer also stops
requesting personal learning. Disable learning in Mac settings to stop
recording across all viewers.

### Personalized scroll prediction

The viewer in this checkout defaults to `--predictive-scroll auto`. Use
`--predictive-scroll off` to compare with the original glide after each remote
update. The flag is independent of `--frame-gen` and applies to this launch.
Use the new viewer and launcher together. The release pinned by the installer
predates this feature.

After three consistent vertical wheel responses, the viewer estimates how
many framebuffer pixels a wheel step or helper pixel moves in the current
document. It learns the delay and displacement with an exponential moving
average, keeping up to 16 profiles in memory for this connection. The updated
helper distinguishes similar apps. Older helpers and RFB-only sessions use
the background color and scroll region, so similar-looking views can share
a profile. No extra model download or saved screen history is required.
When the Mac has a stable per-source median, one fresh matching observation
within 15% can enable prediction earlier. A short-lived map of exiting
rows supports reverse scrolls in the same window. The map uses up to 8 MiB
of memory and requires exact overlapping pixels. Entries expire after
15 seconds. Any unknown edge falls back to the local paper color.

While waiting for the Mac, the viewer can move existing text by up to 55%
of the estimate, rounded and capped at 48 pixels and about 1/14 of the
viewport. A narrow strip of background may be visible until new rows arrive.
It reconciles the last displayed offset with the actual motion. A missing
reply returns the preview to rest. Fast connections, low confidence,
ambiguous bursts and helper-reported secure fields restrict prediction.

---

## CLI & Environment Options

### Launcher (`mac-mirror` / `mac_vnc_tunnel.py`)

| Option / Env Variable | Description |
| :--- | :--- |
| `MAC_MIRROR_HOST` / `--host <ip>` | Explicit Mac Tailscale IP or hostname (overrides auto-detection). |
| `MAC_MIRROR_PEER` / `--peer <name>` | Case-insensitive substring of your Mac's Tailscale `HostName` or `DNSName`. When omitted, `mac_vnc_tunnel.py` auto-selects an online `macOS` peer. |
| `--quality <adaptive\|sharp\|turbo>` | Override RFB quality preset (default: `turbo`). |
| `--frame-gen <off\|flow\|neural>` | Override GPU frame generation mode (default: `neural`). |
| `--cursor-scale <1.0..4.0>` | Local vector macOS cursor size (default: `1.8`). |
| `--scroll-speed <0.5..5.0>` | User-configurable scroll speed multiplier (default: `2.0`). |
| `--predictive-switch <auto\|off>` | Preview a confirmed app window from the in-memory cache (default `auto`) or disable caching and learning (`off`). |
| `--predictive-scroll <auto\|off>` | Learn vertical motion in memory (default `auto`) or use the original glide (`off`). |
| `--windowed` | Start in windowed mode instead of borderless fullscreen. |
| `--no-audio` / `--audio-port <port>` | Disable bidirectional audio or override the Mac audio TCP port (default: `5902`). |
| `--no-plugins` | Disable opt-in `pv:1` plugin overlays and 0ms input profiles. |
| `--no-speaker` / `--no-mic` | Start with Mac speaker playback or Windows microphone forwarding muted. |
| `--force-tigervnc` | Use local TCP forwarder (`127.0.0.1:15900`) + TigerVNC fallback. |
| `--status` | Show Tailscale, resolved Mac peer, tunnel, and viewer status. |
| `--stop [--logout]` | Stop viewer, tunnel, and `tailscaled` (and optionally log out + delete state). |

### Standalone Viewer (`mac-mirror-viewer.exe`)

You can also run `mac-mirror-viewer.exe` directly without Python or Tailscale (e.g., on a LAN):

```powershell
mac-mirror-viewer.exe --host 100.64.0.10 --port 5900 --socks5 127.0.0.1:1055
```

If launched without `--host`, the viewer opens its Login Modal with the target host field focused (`100.x.y.z:5900`).

---

## In-Viewer Hotkeys

| Shortcut | Action |
| :--- | :--- |
| `Ctrl + Alt + G` | Cycle Frame Generation mode (`Neural → Flow → Off`) |
| `Ctrl + Alt + T` | Toggle seamless Magic Text Overlay (`Magic+` / `Magic` / `Magic:Off`) |
| `Ctrl + Alt + Space` | Toggle floating HUD bar |
| `Ctrl + Alt + A` | Toggle Mac speaker playback on Windows (`스피커` / `음소거`) |
| `Ctrl + Alt + M` | Toggle Windows microphone forwarding to Mac (`마이크` / `마이크 끔`) |
| `Ctrl + Alt + K` | Toggle `Ctrl ↔ Cmd` key swap |
| `Ctrl + Alt + F` | Toggle borderless fullscreen / windowed mode |
| `Ctrl + Alt + =` / `Ctrl + Alt + -` | Increase / decrease local vector cursor scale |
| `Ctrl + Alt + ]` / `Ctrl + Alt + [` | Increase / decrease scroll speed (`0.5x–5.0x`) |

---

## Building from Source & Running Tests

### Cross-Compile `mac-mirror-viewer.exe` on macOS / Linux (MinGW-w64)

```bash
cmake -S mac_mirror_viewer -B mac_mirror_viewer/build
cmake --build mac_mirror_viewer/build -j
```

### Build Natively on Windows (MinGW-w64)

```powershell
cmake -G "MinGW Makefiles" -S mac_mirror_viewer -B mac_mirror_viewer/build -DCMAKE_BUILD_TYPE=Release
cmake --build mac_mirror_viewer/build -j 4
```

### Run Full Test Suite (Python + C++17 RFB Core + Cross-Compile DLL Audit)

```bash
python3 -W default -m unittest discover -s test -v
```

### Retrain Neural FrameGen Weights (Optional)

The embedded weights in `mac_mirror_viewer/win_ui/neural_flow_weights.h` are generated by `test/train_neural_flow.py`.

---

## App Plugins (`pv:1`)

`mac-mirror` supports opt-in per-app extensions without rebuilding or redistributing the ~1.3 MB zero-DLL Windows viewer:

- **Mac Broker (`mac-mirror-helper`)**: discovers manifests in `~/Library/Application Support/mac-mirror/plugins/<id>/manifest.json` (disabled by default in `plugins-config.json`), manages out-of-process sidecars over a private `0600` Unix socket (`plugin-broker.sock`), strips app bundle IDs into anonymous `scroll_context` ints, and suspends all plugin actions/input transforms during macOS Secure Event Input / password fields.
- **Multiplexed `5901` (`pv:1`) & Generic D2D UI**: viewers opt in via `plugin_hello` (legacy viewers receive zero plugin messages). Plugins render through four generic D2D primitives (`card`, `badge`, `toast`, `action_bar`) with local countdown rings and 0ms `InputProfile` transforms (key remaps, scroll axis/scale/mode, pointer buttons, Magic Typing / predictive scroll overrides). `Ctrl+Alt+*` remains permanently reserved for viewer hotkeys.
- **Manage Plugins**: open **Mac Mirror → 플러그인** (or run `mac-mirror-helper --plugins-list` / `--plugin-enable <id>` / `--plugin-disable <id>`).

---

## License

MIT License — Copyright (c) 2026 kimpossible-TY. See [LICENSE](LICENSE).

## On-demand Windows testing

Run `bash tools/windows-ci/run.sh PROJECT_ID` against a configured Google Cloud
project for a temporary Windows Server VM, viewer CLI checks and C++ tests
with D3D11 WARP. Cloud charges apply. See [setup and scope](tools/windows-ci/README.md).
For a paired Windows L4 comparison against two local Mac test documents, run
`bash tools/windows-ci/live/run.sh PROJECT_ID scroll` on the Mac.
