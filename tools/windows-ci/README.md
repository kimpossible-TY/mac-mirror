# Windows smoke tests on Compute Engine Spot VMs

From the repository root on macOS with Bash, CMake, MinGW-w64, jq, openssl,
shasum and an authenticated gcloud CLI, run the following command. Supply the
dedicated project ID explicitly. Each invocation incurs Cloud charges.

```sh
bash tools/windows-ci/run.sh PROJECT_ID
```

For a **new** empty billing-enabled project only, first run
`bash tools/windows-ci/setup.sh PROJECT_ID` once as the project administrator.
The setup provisions the mirror-ci network and subnet in Seoul, private Google
access, a private staging bucket and a bucket reader identity. Use a trusted
project where only authorized operators can create instances, upload binaries
and act as the reader. No service account keys or Mac credentials are required.

The runner compiles the current checkout, uploads two executables, and starts a
fresh Windows Server 2022 e2-standard-4 Spot VM without an external IP. During first
boot a PowerShell script checks both SHA-256 hashes before running the viewer
help command with both valid and invalid modes for predictive scroll and app switching. It also runs
the Windows C++ suite, including D3D11 WARP device creation, pixel checks
for both preview directions and FrameGen shader initialization. Only run trusted code. Startup scripts run
as SYSTEM and guest attributes are writable by processes in the VM.

Each run prints a directory under `build/windows-ci/mirror-*` containing
SHA256SUMS, the generated startup script, poll.log and, when returned,
result.json. A missing result or failed check exits nonzero. Run one build
at a time per checkout. The runner removes the VM, boot disk and uploaded files
on exit. A 15-minute Compute Engine deletion timer and a one-day object
lifecycle rule cover interrupted runs. Both the CPU and L4 runners use
Spot provisioning with DELETE on preemption or time-limit termination; no
automatic restart or standard/on-demand fallback is enabled. Spot capacity
or preemption can prevent a complete result. A missing receipt is incomplete
verification, not a demonstrated Windows test failure. Preserve the local
artifacts and rerun on a fresh Spot VM with the same inputs when appropriate.
Windows/vWS licensing, disks and traffic can still incur charges. Check deletion warnings with
`gcloud compute instances list --project PROJECT_ID` and
`gcloud storage ls --recursive gs://PROJECT_ID-builds`.

This noninteractive test has no remote Mac connection. It does not exercise
hardware Neural inference, desktop presentation or input latency. The POSIX
SOCKS5 session test runs separately in the local suite. No push or scheduled
trigger starts billable instances.

## Live Mac and L4 benchmark

On an unlocked Mac with Xcode CLI tools, Python 3, and the dependencies above,
run this from the repository root. The project needs one free global GPU,
one Seoul L4, the IAP API, the mirror-iap firewall rule from setup.sh and
permission to open IAP tunnels. The G2 Windows vWS Spot instance incurs charges; Spot GPU capacity and quota
must be available.

```sh
bash tools/windows-ci/live/run.sh PROJECT_ID
```

Keep the Mac awake and let the two Reader processes take focus during the
test. The VM has no public IP. The Mac opens an IAP connection to the tagged
VM, which bridges that single connection to the local Windows test process.
RFB None is confined to this test transport. The Mac never listens on a port.
The fixture handles only the two test commands. It does not use port 5900,
passwords, the clipboard, Accessibility, or desktop capture.

Windows uses mac-mirror's RfbSession in Sharp mode. The Mac responds to each
Tab by activating the other native AppKit reader and each downward wheel step
by scrolling its NSScrollView 48 points. It checks focus and renders only that
view at 1x. The first frame seeds the pipeline. Six switches and 24 scrolls
follow. Pixel overlap and the production translation detector check movement.

The benchmark deliberately feeds every pair into D3DFrameInterpolator, even
where the normal viewer prioritizes rigid scrolling. The offscreen D3D11
device must be an NVIDIA L4. With a simulated 50 ms source interval and one
intermediate frame per pair, D3D11 timestamps bracket synthesis after upload.
The first synthesis is separate from warm median and nearest-rank p95.
RFB timings include fixture event handling, focus settling (350 ms for
switches, 35 ms for scrolling), a full raw 640x400 update through IAP and
decoding. Neither metric measures display latency, actual FPS or the
performance of macOS Screen Sharing, normal app shortcuts or Tailscale.

Results under `build/live/mirror-l4-*` include events.log, stats.csv,
summary.json and GPU identification. A terminal error or timeout fails the
run. The wrapper deletes the VM and binary. Cloud-side VM deletion is set
to 20 minutes and the bucket lifecycle handles interrupted uploads.

### Compare personalized scroll with the original glide

```sh
bash tools/windows-ci/live/run.sh PROJECT_ID scroll
```

Use the same prerequisites as the Neural test. This mode runs one temporary
VM. It opens two foreground test windows on the Mac and sends 80 isolated
wheel events and 16 Tab events from Windows. Avoid switching windows until
the two readers close. The first 40 wheel responses use negotiated CopyRect
plus raw newly exposed rows. The next 40 use full raw frames. The two
controllers start cold in each phase.

The Mac varies wheel gain between two AppKit readers (32 and 48 pixels),
reverses direction once per five scrolls, and introduces a 36-pixel variation
and a 16-pixel short move per phase. It checks the active window, the scroll
position and the entire overlapping pixel area. Only the fixture knows the
intended distances. It never sends them to the controller. This exercises
the RFB-only fallback with distinct background colors. The normal helper
and the user's private desktop are outside this live test.

Windows feeds each event, the exact same decoded frame pair and one receipt
timestamp to both controllers. The baseline disables prediction and uses
the original region detector and glide. Auto also verifies exact overlap
before falling back to the region detector. Both draw through the viewer's
Direct2D scroll compositor on a 640×400 offscreen L4 surface. The benchmark
alternates the drawing order and checks for changes on the input tick and
then at about 8 ms intervals. The two paths share GPU and readback resources.

- `rfb_ms` ends at receipt of the decoded image. Both paths share this wait.
- `off_first_ms` and `auto_first_ms` end when GPU readback first shows a
  change of over 24 green levels at 32 or more interior sample locations.
  These include readback time and exclude physical display refresh.
- `off_settle_ms` and `auto_settle_ms` end at the first readback after the
  respective spring stops. Every final RGB pixel must match the Mac frame.
- `estimate` is the predicted total displacement before receipt, `peak` is
  the largest absolute preview and `lead` is the signed preview still
  visible on receipt. Zero estimates and timeouts stay in the overall
  statistics. A negative paired saving indicates a regression.
- Additional draws cost GPU work. The readback loop does not measure actual
  display FPS, GPU utilization, continuous touchpad input or Neural synthesis.

Run `python3 tools/windows-ci/live/scroll_check.py build/live/mirror-l4-RUN`
to revalidate the events and CSV and regenerate the summary without Cloud
access. Each phase reports its median, nearest-rank p95, paired savings,
forecast errors and overshoots. No screen images are retained by this test.

### Compare personalized app switching with waiting for RFB

```sh
bash tools/windows-ci/live/run.sh PROJECT_ID switch
```

This runs three short-lived AppKit readers on the Mac. Keep the Mac unlocked
and avoid interacting with those windows until the process exits. The test-only
FocusProbe must have access to Accessibility through the invoking process.
No desktop capture or general keyboard injection is used. After the Windows
RFB handshake a second IAP connection carries the helper's line protocol to
the real TextHelperClient. Only verified reader identities and the synthetic
test viewport are forwarded. The benchmark never reads the system clipboard.

Ten RFB Command+Tab chords alternate A and B. Then 32 left clicks in the
bottom strip of the test framebuffer select A, B and C in a pattern where
the previous app matters. The fixture interprets each gesture, activates
the corresponding native reader and checks the foreground PID locally
before and after collecting Accessibility metadata. It renders only the
reader's NSScrollView, with a constant 24-pixel strip below its 640×376
window. Three transitions change the document and one choice deliberately
breaks the pattern. The normal run uses 32 Zlib and 10 raw updates. Two
additional controls delay the helper or RFB response. Both must pass but
are excluded from all latency distributions.

Windows runs the production app-switch predictor, D2D bitmap copy and
preview compositor on the L4. It alternates the order of the final draws on
two textures and reads back the GPU output. The off path waits for pixels.
Both arms share a single input and network wait including auto's capture
submission. The benchmark polls at about 5 ms, adds each arm's own upload,
draw and readback time to the shared RFB receipt time and excludes the
other arm's final draw and validation. It does not run the full viewer,
screensharingd, Neural synthesis, VSync or panel scanout.

- `auto_first_ms` counts the first target window, including a labeled preview
  that might contain an older version. Misses and cold starts stay in the data.
- `auto_exact_ms` counts an early preview only when its content matches the
  eventual Mac RGB and it remains visible until the real update. Otherwise
  it uses the actual final draw. The 92×24 badge is excluded only for preview
  comparisons. A preview that expires can briefly reveal the prior live image.
- `off_ms` and `auto_final_ms` end at the real frame. `copy_submit_ms` measures
  CPU time submitting the capture, not GPU execution time.
- The checker cross-checks reader IDs, CRC32 of the RGB with zeroed fourth
  bytes, predicted identities, past image readbacks and all final RGB pixels.
  Paired savings are computed per action before taking the median.

Revalidate with `python3 tools/windows-ci/live/switch_check.py build/live/mirror-l4-RUN`.
The checker consumes only `events.log` and `stats.csv`. Check `gpu.txt` for the
L4 driver and `SHA256SUMS` for the specific benchmark build. The workload
measures simultaneous cache and predictor use against the original path.
It does not isolate the contribution of each component.

### Live foreground Chrome and TextEdit windows

On this Mac, run `bash tools/windows-ci/live/run.sh PROJECT_ID desktop` from
the project root. This starts a billable private L4 Windows Spot instance. Keep
the Mac unlocked and leave the keyboard and mouse idle while the windows are
switching. The launching application needs Screen Recording and Accessibility
access. The mode expects Chrome, TextEdit and the existing Homebrew Git manual
files `MyFirstContribution.html` and `git.adoc` under
`/opt/homebrew/share/doc/git-doc`.

The bridge launches a temporary Chrome profile in app mode. It waits for the
expected document in that browser process before starting a new TextEdit
process. It checks both window IDs, owners, titles and foreground state.
ScreenCaptureKit captures a single approved app window. The Mac crops
a 640×400 text area in memory and sends it over a Zlib RFB stream through
IAP. A second stream sends verified, anonymous helper metadata normalized to
the crop. The bridge only accepts the scripted key chord and wheel inputs.
It activates the corresponding app for each chord and posts real pixel
scroll events after checking the target window. It never accepts arbitrary
text or pointer commands. Images are omitted from the output files.

The benchmark pairs two render paths with the same decoded input, following
the two experiments described above. It times 16 app switches, then 20 wheel
inputs per app. The extra switch between scroll blocks is excluded. Before
timing starts, the Mac tries wheel magnitudes of 24 or 48 separately in each
app to obtain an unambiguous 48-pixel shift in the captured RGB rows. The
test stops if the target movement cannot be reproduced. The warm-up images
and chosen wheel magnitudes are withheld from both render paths and the
learner. The Mac writes the two magnitudes and target to `calibration.json`.
One image is acquired per timed action after checking window stability. This includes capture,
activation and forwarding overhead. The test does not measure continuous
macOS Screen Sharing, a full screen, monitor scanout or Neural synthesis.

The output contains two CSV sections in `stats.csv`. Run
`python3 tools/windows-ci/live/desktop_check.py build/live/mirror-l4-RUN`
to verify frame checksums, focus, GPU readbacks and paired timings. Missing
first-motion detections are reported separately. Earlier preview of a
different or expired document does not count as early exact display.
For a calibrated run, the launcher only enables predictive scrolling if
all 40 measured overlaps match exactly and the latency and accuracy checks
pass. Check the run's `SHA256SUMS` from the repository root before packaging.

### Replay earlier observations for the desktop comparison

Use a separate completed desktop run as training input. The replay utility
checks both earlier logs and replays only the app order, signed wheel units,
confirmed displacement and delay into the Swift learner with a temporary
test key. No Mac personal data, helper settings or frames enter this input.
The new connection must still observe each app before a prediction. On
Windows both arms consume the same RFB pixels. A third scroll controller
counts predictions without the prior and does not draw or measure latency.

```bash
bash tools/windows-ci/live/prepare_history.sh build/live/PRIOR build/learning/history
bash tools/windows-ci/live/run.sh PROJECT desktop build/live/PRIOR
python3 tools/learning/package.py build/windows-ci/WINDOWS-RUN --live build/live/NEW-RUN
```

The first command is local. The second provisions a billable temporary L4
and requires an unlocked Mac. The last command checks the Windows viewer
hash against its successful Windows test and checks the L4 report before
writing `build/learning/mac-mirror-Windows.zip`. Without `--live`, Start.cmd
uses both auto modes. The package always includes explicit on/off launchers.

The policy requires all 112 final GPU readbacks to match. It disables switch
previews on any wrong target, stale image or expiry, fewer than eight early
exact results, or a nonpositive median paired saving. It disables scroll
previews on a forecast error over one pixel, fewer than twenty early results,
any missing first motion, a nonpositive median paired saving, or more than
eight milliseconds of median settling regression. These are workload gates
for the launcher. They do not train the personal model or alter Mac settings.
