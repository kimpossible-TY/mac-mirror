# mac-mirror

**Native ~1.3 MB C++17 / Direct3D 11 macOS Screen Sharing viewer for Windows — zero admin privileges, zero external DLLs, built for TCP-only / UDP-blocked networks.**

Mirror your Mac onto any locked-down or shared Windows PC (lab, campus, office, library) without admin rights, without installing kernel VPN drivers, and without sacrificing visual smoothness over high-latency TCP/DERP relays.

---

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
2. Downloads and SHA-256 verifies `mac-mirror-viewer.exe` from GitHub Release `v1.1.3` into `%LOCALAPPDATA%\Programs\mac-mirror` (falling back to TigerVNC 1.16.2 if unavailable).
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
   swiftc -O mac_mirror_helper/mac_mirror_helper.swift -o mac_mirror_helper/mac-mirror-helper
   ./mac_mirror_helper/mac-mirror-helper --prompt-permission
   ```
   Grant Accessibility permission once when prompted. The helper listens on TCP port `5901` (Tailscale/LAN/localhost only) and transmits **only** cursor/box geometry, font metadata, secure-field status, and `"ko"`/`"en"` language — never typed text or passwords. If the helper is not running, the viewer automatically falls back to client-side I-beam + blinking caret detection.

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
| `--windowed` | Start in windowed mode instead of borderless fullscreen. |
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

## License

MIT License — Copyright (c) 2026 kimpossible-TY. See [LICENSE](LICENSE).
