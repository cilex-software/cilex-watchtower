# Cilex Watchtower — Evidence-Backed Architectural Postmortem & Clean-Sheet Blueprint (Windows 11 + macOS)

> **Date:** 2026-12-11
> **Analyzed baseline:** `bc73950` (`v1.1.798`, `1,556` commits in the shared checkout), derived from tracked source files (`git ls-files`), soak/performance records, verification bundles, cross-system engineering letters, and git history.
> **Baseline note:** At publication time, `origin/main` included 25 subsequent commits up to `fe1d17c` (including macOS drag-to-Applications DMG updates, Office update UI progress reporting, and HLS delivery-failure surfacing). Those incremental fixes do not alter the structural lessons or clean-sheet architecture recommendations below.

---

## Codebase Profile (Tracked `git ls-files` at `bc73950`)

| Subsystem | Tracked Files | Tracked LOC | What the Ratio Tells Us |
|---|---:|---:|---|
| `src/` (C++17) | 91 | 22,714 | Core models, proxies, video bridge; only **12 / 91** files use `Q_OS_*` guards |
| `qml/` (QML/JS) | 91 | 35,385 | **61% of client app LOC** (`PlaybackScreen`: 3,626; `Main`: 2,617; `WallPlayback`: 2,226; `LiveMonitor`: 2,187) |
| `warden/` | 9 | 3,016 | Python + C/C++ supervisor & crash collector |
| `packaging/windows/` | 80 | 15,137 *(14,847 text)* | PowerShell/NSIS/C++ deployment & recovery engine |
| `packaging/macos/` | 44 | 10,892 | Python/Mach-O DMG bundler & SSH installer |
| `tools/labs/` (Python ML) | 26 | 15,881 | Distributed ML/analytics workers co-located inside the client repo *(+21 untracked files on disk)* |
| `tools/tests/` | 91 | 14,861 | Regression suites, QML harnesses, structural lints |
| `designs/` (HTML/JSX) | 47 | 15,965 | Clickable design prototypes (spec only, not shipped) |
| `i18n/` | 2 | 14,515 | Embedded EN/RU translations |
| `docs/` | 1,083 | 171,691 | Soak logs, verification bundles, cross-system letters |

Two structural ratios explain almost everything that follows:
1. **Packaging/deployment scripts (`25,739` text LOC) equal `44.3%` of the entire `58,099`-LOC client app**, yet the simple graphical Windows wizard requested by the operator remained incomplete ([AGENTS.md](../../AGENTS.md#L8-L17), [2026-10-13-generic-windows-deployment-specification.md](../plans/2026-10-13-generic-windows-deployment-specification.md#L600-L641)).
2. **UI code (`35,385` LOC) is `61%` of the client app**, which directly governs the single-codebase vs. dual-native UI trade-off in Part 3.

---

## Part 1 — What Worked Well (Definitely Do Again)

### 1. Native GPU-Composited Desktop Architecture + Hardware Decode, Proving the 16-Stream Wall First
* **Why keep it:** Rejecting a browser/Electron UI in favor of native GPU scene-graph compositing + hardware video decode — and proving the 4×4 live wall before building peripheral screens ([stack-and-build-direction.md](../agent-memory/stack-and-build-direction.md#L10-L21)) — kept live wall CPU usage tiny on low-cost guard booth hardware.
* **Proof:**
  * On the live Windows 11 guard booth (`wt-sm-vnutri-01`, Intel i5-12400, UHD 730 iGPU, 1440×900), a 16-tile H.264 720p@15 fps wall consumed **2.9% total CPU** (34.8% of one core), **9.2% GPU VideoDecode**, **35.7% GPU 3D**, and 804 MB RSS at ~220 fps aggregate, with **94/94 hardware bindings (`d3d11h264dec`/`d3d11h265dec`) and 0 software fallbacks** under `WT_HW_ONLY=1` ([2026-08-07-win-igpu-decode-baseline.md](../perf/2026-08-07-win-igpu-decode-baseline.md#L56-L112)).
  * That same measurement established a foundational architectural fact (`:101-112`): on integrated GPUs, **3D compositing (35.7%) is ~4× heavier than hardware decode (9.2%)**. Native GPU compositing directly protects the real bottleneck engine, while keeping decode in OS/GPU hardware keeps H.264/HEVC decode patent exposure on the OS/GPU vendor.
  * On macOS Apple Silicon (M1 Pro, macOS 26.3.1), an 8-hour **single-clip Events/Playback soak (`livePipes=0`, AVFoundation)** across 41 cold-start cycles held **445 MB median / 597 MB max** physical footprint with decode `IOSurface` memory **byte-for-byte constant at 59.3 MB** all night, achieving **25 ms median / 43 ms p90** seek-to-rendered-frame across **14,444 seeks (0 timeouts)** ([2026-08-21-events-soak-mac-8h.md](../perf/2026-08-21-events-soak-mac-8h.md#L4-L25), [L84-L99](../perf/2026-08-21-events-soak-mac-8h.md#L84-L99)). *(Note: this proves single-clip playback stability, not multi-stream Mac live wall endurance — see Evidence Gaps below.)*

### 2. Server-Composited Mosaic for Synchronized Multi-Camera Wall Playback
* **Why keep it:** Spiking client-side N-way synchronized HLS first, measuring its failure wall, throwing the spike away, and moving synchronized multi-camera archive review to **one server-composited grid stream + `cells[]` geometry map** ([multicam-review-architecture.md](../agent-memory/multicam-review-architecture.md#L10-L58)) was a textbook engineering call.
* **Proof:**
  * Client-side N-way HLS sync held ~350 ms drift at N=2, drifted **~4 s within 13 s at N=4**, failed with `"Invalid playlist"` at N=8, and played **only 1 of 16** at N=16 (`:15-21`).
  * Server-composited mosaic scaled to 16 cameras (`qml/WallPlayback.qml`), cold open dropped from 44–54 s to **~7.4 s** after backend query batching (`:48-56`), and a 6-hour Mac soak returned **136/136 full-16 walls** with **0 leaked sessions** ([2026-08-29-wall-soak-mac.md](../perf/2026-08-29-wall-soak-mac.md#L18-L26)).

### 3. Live-Stream Stability & Anti-Flicker Primitives (Transferable to Any Stack)
Six client-side patterns solved concrete, measured VMS failure modes:
1. **Keyed incremental reconciliation (never recreate video views on polls/layout switches):**
   * `CameraModel::pollStatuses()` patches rows in place (`dataChanged`) instead of resetting ([DEVELOPMENT.md](../DEVELOPMENT.md#L225)); [LiveMonitor.qml](../../qml/LiveMonitor.qml#L744-L769) reconciles a persistent camera-ID-keyed model (`syncGrid`) so surviving tiles keep their decoders across layout/page switches.
   * Keying `LiveThumb` reset on snapshot URL instead of JS object identity (`888c5da`) eliminated 15-second poll blanking storms (**`1 → 25 → 25 → 4 → 1` dark tiles of 36** → **flat `2`** genuinely offline tiles).
   * Keyed diffing on the Events rail (`f5021b7`) stopped 5–6 simultaneous thumbnail strobes on every incoming event.
2. **Single-slot "latest frame" coalescing mailbox ([RtspVideoSource.h](../../src/models/RtspVideoSource.h#L158-L171)):**
   * Bounds decode→UI memory to 1 frame per stream instead of letting 16 × 15 fps × ~3.7 MB frames queue to OOM under UI stalls.
3. **Staggered builds + bounded async teardown + global reconnect serialization:**
   * `PipelineBuildPump` ([RtspVideoSource.cpp](../../src/models/RtspVideoSource.cpp#L90-L174)) spaces builds (`120 ms`); `destroyPipelineAsync` (`:221-237`) caps concurrent off-UI teardowns at `kMaxConcurrentTeardowns = 8` (verified across **~600 teardown cycles**, 0 leaks, 0 `G_IS_OBJECT` errors in [2026-06-30-live-wall-oom-deepdive.md](../perf/2026-06-30-live-wall-oom-deepdive.md#L10-L22)); `ReconnectCoordinator` serializes reconnects at 700 ms intervals so fleet-wide drops never wedge the iGPU ([DEVELOPMENT.md](../DEVELOPMENT.md#L228-L229)).
4. **Pipeline parking/handover (`ParkingLot`) + O(1) empty-green NV12 rejection (`isEmptyGreenNV12`):**
   * `isEmptyGreenNV12` ([RtspVideoSource.cpp](../../src/models/RtspVideoSource.cpp#L58-L88)) drops pre-IDR all-zero NV12 green surfaces without rejecting genuine black frames (`chroma ≈ 128`).
   * `ParkingLot` (`:177-302`) hands a lit pipeline across wall↔detail transitions without a ~3.3 s mid-GOP keyframe wait, cutting wall→detail latency from **1.8–2.5 s** to **128–212 ms (median 164 ms)** and detail→wall return to **2–15 ms (median 7 ms)** — **25/25 opens < 500 ms** ([2026-09-08-live-ttff/README.md](../perf/2026-09-08-live-ttff/README.md#L3-L76)). *(Must key strictly on immutable pipeline identity, not requested URL — fixed in `c065a97`, [RtspVideoSource.h](../../src/models/RtspVideoSource.h#L128).)*
5. **Frame-flow liveness, independent backstop watchdog, single startup RTSP probe & adaptive ladder:**
   * Live diagnostics proved TCP sockets stay `ESTABLISHED` forever on dead streams behind a zero receive window (booth: 32 `ESTABLISHED`, ~5.5 delivering; go2rtc: 8 `FIN_WAIT1` — [DEVELOPMENT.md](../DEVELOPMENT.md#L640-L652)). Keying `playing`/`degraded` off actual rendered frames with an independent C++ watchdog (`:630-637`) stops frozen tiles from falsely showing green `LIVE`.
   * A single 3 s startup TCP probe ([LiveProxy.h](../../src/models/LiveProxy.h#L32-L43)) + RTSP→HTTP and HD→SD→OPT step-down keeps off-VPN laptops from timing out 20 tiles sequentially.
6. **Memory safety valve (`MemTelemetry` RSS shedding):**
   * Sheds live decodes to cached snapshots above threshold with 85% hysteresis, verified capping RSS at ~277 MB under a 200 MB test ceiling without flapping or OOM ([2026-06-30-live-wall-oom-deepdive.md](../perf/2026-06-30-live-wall-oom-deepdive.md#L38-L47)).

### 4. Isolated HTTP Connection Pools, In-Pool Priority, Cancel-on-Abandon, Single-Flight & Request Coalescing
* **Why keep it:** Treating bulk thumbnails, speculative read-ahead, control-plane JSON, and playback session creation as distinct QoS traffic classes produced the single largest responsiveness gains in the entire project.
* **Proof:**
  * Moving `CvImageProvider` thumbnails off the shared 6-connection pool ([2026-07-02-events-nam-split.md](../perf/2026-07-02-events-nam-split.md#L21-L58)) dropped shared-pool inflight from **110–112 → 0–5**, raised event-list completions from **2/7 → 7/7 (p50 153 ms)**, and kept playback POSTs at 159–653 ms under churn.
  * Giving `PlaybackClient` its own pool ([PlaybackClient.cpp](../../src/models/PlaybackClient.cpp#L114-L120)) dropped session POSTs from **2.3 s → 0.17 s**.
  * Separating `HlsProxy`'s speculative prefetch pool + `cancelPrefetches()` + `prewarmPlaylist()` across 50 fixed-seed jumps ([2026-09-22-playback-jump-latency-read-ahead.md](../perf/2026-09-22-playback-jump-latency-read-ahead.md#L241-L275)) cut jump p50 **15,844 ms → 1,115 ms (14×)**, GUI freezes > 1 s **46 → 0**, total UI frozen **468 s → 6 s (81×)**, and speculative transfer **4,167 MB → 148 MB (28×)**; single-flight `m_joiners` eliminated **2× duplicate segment downloads** observed in 10/10 probes ([HlsProxy.h](../../src/models/HlsProxy.h#L139-L144)).
  * `head_split` trimmed first segments cut gigabit-link segment-0 latency from **4,295–20,219 ms → 1,715–2,684 ms** ([2026-08-31-win-head-split-and-the-asymmetric-link.md](../perf/2026-08-31-win-head-split-and-the-asymmetric-link.md#L132-L155)).
  * Far-seek coalescing (`d81d887`, [2026-07-03-night-soak-gui-wedge.prompt.md](../perf/2026-07-03-night-soak-gui-wedge.prompt.md#L53-L66)) cut chaotic scrubber-spam recovery from **p90 5.8 s → 0.9 s**, max **11.1 s → 2.1 s**, and 15 s timeouts **3 → 0** (304/480 clicks coalesced).
  * Replacing a 3×30 s retry ladder with **one request** + 20 s `"not responding"` banner / 90 s hard deadline ([PlaybackClient.cpp](../../src/models/PlaybackClient.cpp#L82-L107)) stopped tripling write-load against queued backend DB pools.

### 5. Scoped Unattended Station Sessions, Zero-Touch Self-Enrollment & Never-Blank-on-Expiry
* **Why keep it:** Separating unattended guard-wall display auth (`station:live` via `X-Cilex-Display-Session`, no operator password on the booth PC) from interactive operator logins — plus automatic admin self-enrollment (`POST /client/stations`, [StationEnrolment.h](../../src/models/StationEnrolment.h#L17-L34)) and a strict "never tear down already-flowing live video on API session expiry" rule ([AuthController.cpp](../../src/models/AuthController.cpp#L684-L693)) — matches how real security booths operate.
* **Proof:** Eliminated manual token copying (which had left `wt-office-01` invisible to the fleet until 2026-09-19, [TitleBar.qml](../../qml/TitleBar.qml#L182-L445)), fixed 15-minute display-session expiry drops with 24 passing native Qt checks ([PROJECT_STATUS.md](../PROJECT_STATUS.md#L101-L103)), and ensured out-of-scope 401/403s never blank a live wall ([AuthController.cpp](../../src/models/AuthController.cpp#L833-L845)).

### 6. Field Observability, Crash Evidence, Exact View Restore & Dead-Man Supervision (Conceptually)
* **Why keep it:** Flush-per-write rotating logs (`FlightRecorder`), periodic BuildID/module snapshots, async-signal-safe crash markers + Windows minidumps + 64-bit WER LocalDumps + per-release PDB archiving, debounced view-state restore with hourly freshness heartbeat + explicit `operator_quit` marker ([Settings.h](../../src/models/Settings.h#L181-L193)), restart-loop report folding, dead-man station heartbeat, and exact-measurement-point `[MEMTEL]` telemetry ([DEVELOPMENT.md](../DEVELOPMENT.md#L614-L628)).
* **Proof:**
  * 24-hour chaos endurance ([2026-07-27-warden-endurance-cw15.md](../perf/2026-07-27-warden-endurance-cw15.md#L8-L72)): 16 injected faults → 15 uploaded crash bundles, 0 non-2xx PUTs, **17/17 exact view restores** (~2 s guard-visible blink), while exposing 3 real bugs (24 h idle-age cliff, folded-marker orphan leak, 68,429-line offline-thumb log storm).
  * WER LocalDumps + archived PDBs captured a valid 38.6 MB minidump on the first Windows fast-fail crash (`0xC0000409` bypasses `SetUnhandledExceptionFilter` — [2026-08-07-win-station-bringup-defects.md](../perf/2026-08-07-win-station-bringup-defects.md#L237-L244)) and pinned the `ucrtbase!invoke_watson` booth outage directly to `CvImageProvider.cpp:111` (`752b94e`).

### 7. Durable Worker-Owned SQLite WAL Journal/Outbox + Authoritative Backend Inventory
* **Why keep it:** Slimming [CameraStore.cpp](../../src/models/CameraStore.cpp#L47-L91) to 91 lines storing **only local operator overrides** (`display_name`, `favorite`) kept `/streams` authoritative. Meanwhile [CameraAvailabilityJournal.h](../../src/models/CameraAvailabilityJournal.h#L11-L86) proved a single worker-thread-owned SQLite WAL outbox with immutable batch envelopes, explicit observation-gap honesty, WAL reclamation without history loss, and server-side idempotency. *(Note: Event acks, dispositions, and bookmarks have also been server-backed via `POST /events/{id}/...` since `233229b` — [EventModel.cpp](../../src/models/EventModel.cpp#L393-L464), [events-v2-redesign.md](../agent-memory/events-v2-redesign.md#L29-L35).)*
* **Proof:** Real Booth pilot uploaded **407 genuine observations** and imported **17,626 native records**; two identical saved-batch retries returned **407 duplicates with the identical original receipt**; 156 native journal checks passed ([PROJECT_STATUS.md](../PROJECT_STATUS.md#L81-L106)).

### 8. Transactional Staging, Moving-Video Acceptance & Verified Automatic Rollback on Updates
* **Why keep it:** Staging/validating payloads before downtime, verifying real advancing video (`Video=Verified` requiring advancing frames, fresh delivery, and zero stream errors — not merely "process alive"), and rolling back automatically on failure ([2026-10-13-generic-windows-deployment-specification.md](../plans/2026-10-13-generic-windows-deployment-specification.md#L675-L713)) protected live guard walls during failed rollouts.
* **Proof:** When Office's Oct 2026 update hit `INSTALL_PROCESS_RESPAWNED` at `BeforeReplace`, transactional rollback left the previous installation untouched and restored `1.1.779.0` with `rollbackVerified=true`, `labsStartupRestored=true`, and verified moving video ([2026-10-31-office-process-drain/README.md](../verification/2026-10-31-office-process-drain/README.md#L3-L16), [L99-L105](../verification/2026-10-31-office-process-drain/README.md#L99-L105)).

### 9. Design-First Clickable Prototypes, Embedded i18n/Fonts & Empirical Verification Discipline
* **Why keep it:**
  * Clickable HTML/React prototypes in `designs/` ([design_handoff_watchtower/README.md](../../designs/design_handoff_watchtower/README.md#L24-L33)) gave fast visual iteration strictly as specs (never shipped in a WebView), paired with deterministic screenshot checks.
  * Embedded EN/RU `.qm` translations & OFL fonts ([CMakeLists.txt](../../CMakeLists.txt#L308-L332)) plus mapping all 27 backend error codes to localized UI copy while keeping raw English in logs ([ServerCodes.h](../../src/models/ServerCodes.h#L1-L30), 34/34 tests — [BACKLOG.md](../BACKLOG.md#L34-L44)).
  * Hard verification habits that caught real production bugs: **negative controls** ([DEVELOPMENT.md](../DEVELOPMENT.md#L591-L607)), **server-observed assertions** (catching Qt's `setTransferTimeout` returning `TimeoutError(4)` instead of `OperationCanceledError(5)` — `:314-324`), **mutation-tested wire contracts** (`:272-278`), **synthetic RGB pixel-identity verification** (`c065a97`: 9 passed / 4 failed before → 13/13 passed after, plus 18/18 surface RGB matches — [2026-10-11-live-stream-identity/README.md](../verification/2026-10-11-live-stream-identity/README.md#L34-L39)), **diff-scoped lints** (`window-guard-lint.sh` caught a 5th `NaN`-open guard), **`WT_SETTINGS_DIR` process-isolated test configs** ([main.cpp](../../src/main.cpp#L355-L386)), and **`WT_GIT_SHA-dirty` build provenance** ([CMakeLists.txt](../../CMakeLists.txt#L79-L91)).

---

## Part 2 — What Was a Mistake (Definitely Do NOT Do Again)

### 1. Designing Linux-First & Adopting Unstable Qt Versions (6.4.2, Then Pre-Release 6.12 Beta) Instead of Pinning LTS for Windows 11 + macOS
* **Mistake:** Built around Ubuntu/glibc assumptions and non-LTS Qt releases before validating Windows 11 and macOS as Day-1 targets.
* **Proof:**
  * **Qt 6.4.2 collapse (later banned via CMake 6.8 floor, [CMakeLists.txt](../../CMakeLists.txt#L12-L19)):** libsoup SIGSEGV ~1/15 min under calendar churn, unfixable `VideoOutput` frame-buffer leak (~260 MB/s → earlyoom in ~30 s on 9 tiles), and `GridLayout` SIGSEGV ([DEVELOPMENT.md](../DEVELOPMENT.md#L218)).
  * **Qt 6.12.0 pre-release beta tax ([DEVELOPMENT.md](../DEVELOPMENT.md#L655-L664)):**
    * `qmlcachegen` SIGSEGV in AOT codegen → forced `--only-bytecode` + `QT_QML_GENERATE_AOTSTATS OFF` ([CMakeLists.txt](../../CMakeLists.txt#L56-L60), [L102-L110](../../CMakeLists.txt#L102-L110)).
    * Offscreen QPA SIGBUS (~1/30 actions) → forced maintaining a second parallel Qt 6.8.3 LTS tree ([DEVELOPMENT.md](../DEVELOPMENT.md#L53-L56)).
    * **2.5-minute GUI freeze** inside Qt 6.12's `QV4::GCStateMachine` + `VariantAssociationPrototype::fromQVariantMap` (`d81d887`, [2026-07-03-night-soak-gui-wedge.prompt.md](../perf/2026-07-03-night-soak-gui-wedge.prompt.md#L12-L31)).
    * **`QFFmpegVideoBuffer::map()` null-plane SIGSEGV** forced forking, writing 5 Qt patches, and compiling Qt 6.12 from source ([2026-07-12-delivery-report.md](../qt-upstream/2026-07-12-delivery-report.md#L1-L120)), leaving **31.49 GiB** of stale `.gch` headers on the dev box root disk ([MEMORY.md](../agent-memory/MEMORY.md#L32)).
    * `aqtinstall` 3.3.0 broke on 6.12's arch-split layout, forcing Windows CI onto unpinned `git master` ([windows.yml](../../.github/workflows/windows.yml#L39-L55)).
  * **Cascading Windows 11 & macOS defects from Linux-first assumptions:**
    * **OpenGL RHI hardcoded and left active on Windows** ([main.cpp](../../src/main.cpp#L513-L523)), mismatched against Windows D3D11/DXVA video decode.
    * **Missing `timeBeginPeriod(1)` on Windows** (`af46433`, [main.cpp](../../src/main.cpp#L292-L301)) quantized `rtpjitterbuffer` waits to Windows' 15.6 ms timer tick, creating 2.5 ms push bursts (70% < 20 ms) and **24–28% frame drops** at the coalescing mailbox even on a single stream ([2026-08-16-booth-one-stream-1479.reply2.md](../letters/2026-08-16-booth-one-stream-1479.reply2.md#L60-L101)).
    * **Suspend-biased watchdog clocks aborted BOTH real OSes:** Windows `GetTickCount64()` aborted the booth after a 2,944 s S3 sleep ([2026-08-07-win-station-bringup-defects.md](../perf/2026-08-07-win-station-bringup-defects.md#L151-L178)); macOS `CLOCK_MONOTONIC` aborted the operator's M1 after a 72 s lid nap ([main.cpp](../../src/main.cpp#L430-L439)); unsupervised watchdog aborted the M1 during a recoverable 63 s stall (`:452-486`); wall-clock stall detector mistook Windows Time's nightly +3.8 s clock step for a GUI freeze (`:637-642`).
    * **Guard booth PC entered S3 sleep after ~50 min idle** ([2026-08-07-win-station-bringup-defects.md](../perf/2026-08-07-win-station-bringup-defects.md#L187-L199)) because the app never asserted `SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED)` during live display.
    * **MSVC vs. glibc/POSIX breaks:** `execinfo.h` broke Windows builds for **20 commits** (`854cb4c`); `setvbuf(f, nullptr, _IOLBF, 0)` fast-failed MSVC's CRT (`0xC0000409`) and **took the live booth wall dark** (`752b94e`); MSVC `abort()` raised `STATUS_STACK_BUFFER_OVERRUN` (`0xC0000409`), misfiling intentional hang aborts as stack corruption (**D6**, `:201-214`); Windows `cp1251` broke Cyrillic user profiles (`C:\Users\Охрана\...`, `2e8434d`) while [CMakeLists.txt](../../CMakeLists.txt#L365-L368) still omits UTF-8 `activeCodePage` and `longPathAware` manifests; 4 KB Windows pipes deadlocked `ffmpeg` stderr where Linux's 64 KB pipes hid it ([pre-commit](../../tools/git-hooks/pre-commit#L118-L121)).
    * **macOS-specific breaks:** Homebrew CLT `ffi` missing include dir ([CMakeLists.txt](../../CMakeLists.txt#L30-L52)), empty `Info.plist` bundle ID/version (`3fe4ea8`), BSD `sed` hook breaks ([2026-08-21-events-soak-mac-8h.md](../perf/2026-08-21-events-soak-mac-8h.md#L182-L184)), `cfprefsd` ignoring `HOME`/`CFFIXED_USER_HOME` ([DEVELOPMENT.md](../DEVELOPMENT.md#L499-L504)), and **46,801 Metal texture-cache warnings (60/s flood)** from a render-less `QVideoSink` + `QVideoFrame::toImage()` while Qt's CPU fallback shifted BT.709 colors by up to 32 levels ([2026-09-25-mac-metal-cache-warning.md](../perf/2026-09-25-mac-metal-cache-warning.md#L7-L55)).

### 2. Splitting Media Across Three Engines (GStreamer + QtMultimedia + `ffmpeg.exe` CLI) Plus a 1,420-Line Loopback HTTP Proxy
* **Mistake:** Live LAN ran custom GStreamer (`appsink` → CPU copy → `QVideoSink` because `qml6glsink` was broken on Ubuntu 24.04); playback/mosaic/remote-live ran QtMultimedia (FFmpeg or AVFoundation); export spawned `ffmpeg.exe` via `QProcess`; and playback/remote-live sat behind a **1,420-line loopback TCP proxy** (`HlsProxy.{h,cpp}` + `LiveProxy.{h,cpp}`).
* **Proof:**
  * **GStreamer thread/handle overhead & DLL fragility:** 16 live tiles spawned **124 threads and 2,462 OS handles** ([2026-08-07-win-igpu-decode-baseline.md](../perf/2026-08-07-win-igpu-decode-baseline.md#L68)). Missing 4 transitive DLLs (`gstcodecs`, `gstd3d11`, `gstdxva`, `gstd3dshader`) broke hardware decode on first Windows launch ([2026-07-06-win-gstreamer-d3d11-bundle.md](../perf/2026-07-06-win-gstreamer-d3d11-bundle.md#L18-L28)).
  * **QtMultimedia breakdown on BOTH playback and macOS:**
    * Homebrew Qt on macOS shipped **only `darwin` (AVFoundation)** — no FFmpeg plugin ([2026-09-07-adaptive-live-quality.md](../plans/2026-09-07-adaptive-live-quality.md#L174-L179)). AVFoundation rejected HEVC-in-TS ([main.cpp](../../src/main.cpp#L538-L540)), failed progressive fMP4 with 119 × `"Failed to load media"` (`:169-178`), AND **fetched `playlist.m3u8` synchronously on the GUI thread**, freezing the entire macOS UI for **468 s out of 732 s (64%; 46 stalls > 1 s, max 17.09 s)** when starved by uncanceled read-ahead ([2026-09-22-playback-jump-latency-read-ahead.md](../perf/2026-09-22-playback-jump-latency-read-ahead.md#L132-L190)).
    * On mosaic playback, VA-API died of heap corruption in **6 of 7** wall runs on corrupt TS boundary packets, forcing **all `QMediaPlayer` paths onto software decode globally** because `QT_FFMPEG_DECODING_HW_DEVICE_TYPES` is cached in a process-wide static ([main.cpp](../../src/main.cpp#L310-L327)).
    * `FrameCache` queuing raw `QVideoFrame`s across threads caused deterministic SIGSEGVs on session churn ([2026-07-10-frame-mode-churn-segfault.md](../perf/2026-07-10-frame-mode-churn-segfault.md#L10-L45)); unserialized `MediaPlayer` teardowns stacked **~900 MB of non-heap decoder pools (1,066 MB peak RSS)** under retry storms ([2026-08-21-memory-soak-8h.md](../perf/2026-08-21-memory-soak-8h.md#L34-L48)).
  * **External `ffmpeg.exe` CLI fragility:** GPL `libx264` was absent from LGPL Windows builds ([2026-07-06-win-export-encoder.md](../perf/2026-07-06-win-export-encoder.md#L3-L10)), and an unpinned FFmpeg 7.1.3 bump broke every Windows burn-in export via `drawtext` colon-escaping syntax (`C\:/` vs `C\\:/`, [2026-07-08-win-export-drawtext-ffmpeg71.md](../perf/2026-07-08-win-export-drawtext-ffmpeg71.md#L10-L59)).
  * **Loopback `HlsProxy` complexity tax:** Invented solely because Qt 6.4 `QMediaPlayer` could not attach auth cookies ([HlsProxy.h](../../src/models/HlsProxy.h#L18-L28)), it caused GUI teardown deadlocks (`:39-42`), permanent Windows playback wedges when unbounded upstream GETs pinned `avformat_open_input` ([2026-07-10-windows-fsoak-proxy-wedge.md](../perf/2026-07-10-windows-fsoak-proxy-wedge.md#L50-L157)), FFmpeg EIO demux errors before chunked transfer framing ([DEVELOPMENT.md](../DEVELOPMENT.md#L221)), **14.6× speculative bandwidth waste (4,167 MB pulled vs 286 MB served)** across 51 abandoned sessions ([2026-09-22-playback-jump-latency-read-ahead.md](../perf/2026-09-22-playback-jump-latency-read-ahead.md#L47-L55)), and stale-cookie 401s across private NAMs.
  * **Packaging explosion:** Bundling Qt + GStreamer + FFmpeg + PyInstaller swelled the macOS DMG to **4,576 entries** ([PROJECT_STATUS.md](../PROJECT_STATUS.md#L148)), forced dotted-directory symlink hacks ([ARTIFACTS.md](../../packaging/macos/generic/ARTIFACTS.md#L67-L69)) and a custom Mach-O closure parser, and accidentally locked the DMG to **macOS 26+** due to Homebrew SDK load commands ([packaging/macos/generic/README.md](../../packaging/macos/generic/README.md#L29-L30)).

### 3. Production Security, Secret-Management & Perimeter-Auth Mistakes
* **Mistake:** Committed real camera passwords into git, received plaintext camera passwords in `/streams`, stored JWTs and station tokens in plaintext OS configs, and relied on unauthenticated perimeter RTSP.
* **Proof:**
  * **21 real camera credential tokens were committed across 6+ tracked files** and had to be redacted at HEAD in `3f5d541` — **original bytes still reside in git history** pending history surgery + rotation ([PROJECT_STATUS.md](../PROJECT_STATUS.md#L321-L323)).
  * `GET /streams` shipped `direct_rtsp_url` / `direct_rtsp_sub_url` containing **plaintext passwords for all 133 cameras** on every 209 KB poll (`73ef50c`, [2026-08-07-win-station-bringup-defects.md](../perf/2026-08-07-win-station-bringup-defects.md#L286-L292)).
  * User bearer JWTs (`auth/token`) are persisted in **plaintext `QSettings`** (Windows Registry / macOS plist — [AuthController.cpp](../../src/models/AuthController.cpp#L297-L300), [L796-L800](../../src/models/AuthController.cpp#L796-L800)) and station tokens in plaintext `warden.conf` instead of Windows DPAPI/Credential Manager and macOS Keychain.
  * **Revocation gap:** Because `:8554` RTSP is unauthenticated on the tailnet, revoking a stolen guard-booth PC's station token cuts off HTTP APIs while **the thief keeps streaming all 33 live cameras** ([2026-09-06-two-objections-to-the-defaults-and-one-you-cannot-see.reply.md](../letters/2026-09-06-two-objections-to-the-defaults-and-one-you-cannot-see.reply.md#L55-L60)).

### 4. Python + PyInstaller `--onefile` Supervisor (`Warden`), 32-Bit NSIS/PowerShell Patchwork & Zero Code Signing
* **Mistake:** Shipped an unsigned PyInstaller `--onefile` supervisor managed by 32-bit NSIS + PowerShell scripts instead of a tiny signed native supervisor + signed 64-bit graphical installer.
* **Proof:**
  * **Windows 11 Smart App Control (SAC) production outages:** Unsigned binaries caused SAC to block `warden.exe` on the live booth for **8 consecutive days (2026-08-21 → 08-29)** ([2026-09-06-two-objections-to-the-defaults-and-one-you-cannot-see.reply.md](../letters/2026-09-06-two-objections-to-the-defaults-and-one-you-cannot-see.reply.md#L19-L20), [L93-L96](../letters/2026-09-06-two-objections-to-the-defaults-and-one-you-cannot-see.reply.md#L93-L96)), **cost the booth 5 dead tiles for 10 hours** ([2026-09-23-a4-a6-the-shape-layer-and-the-decode-cost-nobody-has-priced.reply-cilex-watchtower-windows.md](../letters/2026-09-23-a4-a6-the-shape-layer-and-the-decode-cost-nobody-has-priced.reply-cilex-watchtower-windows.md#L176)), blocked fresh builds (`752b94e`) and C++ tests ([PROJECT_STATUS.md](../PROJECT_STATUS.md#L1288-L1297)), and forced bespoke pre-update SAC probes (`2f31e7d`). Gatekeeper similarly blocks unsigned macOS DMGs ([packaging/macos/generic/README.md](../../packaging/macos/generic/README.md#L65-L68)).
  * **PyInstaller `--onefile` process-tree bugs:**
    * Spawned a `bootloader → warden.exe → watchtower.exe` chain where `Stop-ScheduledTask` killed only the bootloader, leaving an orphaned supervisor respawning a **second Watchtower on the same iGPU** (**D3**, [2026-08-07-win-station-bringup-defects.md](../perf/2026-08-07-win-station-bringup-defects.md#L81-L115)).
    * Windows `CTRL_BREAK` failed **3/3 times** (`ERROR_INVALID_PARAMETER`, 87) — leaving **zero clean-stop path** on Windows ([2026-08-10-win-warden-no-deliverable-stop.md](../perf/2026-08-10-win-warden-no-deliverable-stop.md#L7-L93)).
    * Forced a C++ Job Object wrapper (`warden-launcher.cpp`) on Windows and a C exec gate (`darwin_spawn_gate.c`) on macOS — creating a **4-process chain** (`launcher → bootloader → child → watchtower.exe`) whose async drain tripped `INSTALL_PROCESS_RESPAWNED` during Office's Oct 2026 update ([2026-10-31-office-process-drain/README.md](../verification/2026-10-31-office-process-drain/README.md#L4-L36)).
    * Warden sealed crash bundles **before WER finished writing the 38.6 MB `.dmp`**, dropping minidumps from uploaded reports (**D7**, [2026-08-07-win-station-bringup-defects.md](../perf/2026-08-07-win-station-bringup-defects.md#L216-L235)).
  * **32-bit NSIS + PowerShell silent-failure sprawl:**
    * 32-bit NSIS invoked 32-bit PowerShell, silently redirecting `HKLM` WER LocalDumps writes into `WOW6432Node` where 64-bit WER never read them (**D1**, `:21-57`).
    * NSIS `ExecWait` ignored exit codes: non-elevated installs aborted on HKLM WER and **silently skipped installing Warden** (**D2**, `:58-79`), and non-elevated upgrades left walls **dark up to 30 minutes** ([2026-08-10-win-warden-no-deliverable-stop.md](../perf/2026-08-10-win-warden-no-deliverable-stop.md#L113-L150)).
    * `windeployqt --compiler-runtime` silently copied **zero** VC++ CRT DLLs ([deploy.ps1](../../packaging/windows/deploy.ps1#L46-L54)).
    * Updating ONE Office PC in Oct 2026 required **5 successive fix ZIPs** and **457 tests per PowerShell engine** (with PS7 still failing a JSON date-parser check) to get past Restricted ExecutionPolicy (`799396a`), legacy `wt-warden` (`5a3d60b`), idle `wt-labs-start` (`cbbeabe`), omitted XML `<Enabled>true</Enabled>` (`00738ff`), and 4-process drain (`69f7b1c`) — amassing **25,739 text LOC** of packaging scripts and **46 CLI flags** ([PROJECT_STATUS.md](../PROJECT_STATUS.md#L174)) with no complete graphical wizard ([AGENTS.md](../../AGENTS.md#L8-L17)).

### 5. Co-Locating Distributed ML/Analytics Workers (`tools/labs/`) Inside the Desktop Client Repo & Running Them on Guard/Office PCs
* **Mistake:** Placed 15,881 tracked (20,114 on-disk) LOC of Python/OpenCV/NumPy/Torch analytics workers + multi-AI benchmark scaffolding inside `cilex-watchtower` and ran batch video analysis on live Windows guard/office display PCs.
* **Proof:**
  * Labs at Normal priority outranked Office's BelowNormal wall task and **froze the live camera wall for 2,806 ms** (`ad20910`, [PROJECT_STATUS.md](../PROJECT_STATUS.md#L484-L485)); running level froze the wall every 15 s for 0.5–1.2 s (`a0b3dd6`).
  * Windows Power Throttling QoS pinned windowless Labs workers to the i5-14400's 4 E-cores (78–92% busy while 6 P-cores sat at 0–1%), causing **24 720p Vehicles camera-hours to exhaust 20-min leases (`attempts=3`) and be permanently abandoned** (`:460-505`).
  * A held `0.3.8` worker busy-spun **96% of a CPU core** doing nothing (`:562-589`).
  * A 16-day-old idle `wt-labs-start` task **blocked Watchtower's own Office software update** (`:55-66`).
  * Labs Python deps (`numpy`, `cv2`) broke Watchtower's `pre-commit` hook on macOS ([pre-commit](../../tools/git-hooks/pre-commit#L95-L100)).
  * The operator concluded analytics/training belong on a **dedicated machine** ([SESSION_RESTART_2026-11-14.md](../handoffs/SESSION_RESTART_2026-11-14.md#L237)).

### 6. Per-Commit Auto-Version-Bump Hook Destroying CI Budget, Disabling CI, Ungated PR Releases & Zero Staging Environment
* **Mistake:** Mutated `CMakeLists.txt` + 3 Windows files in `pre-commit` on every commit (defeating CI path filters), disabled CI completely, failed to gate PR release publication, and ran destructive soaks against live guard infrastructure.
* **Proof:**
  * **404 first-parent docs-only commits (412 total)** touched `CMakeLists.txt` via the bump hook. As [windows.yml](../../.github/workflows/windows.yml#L12-L15) documents, every letter push burned a 15–25 min Windows build and exhausted the GitHub Actions budget.
  * Disabling Windows CI (`workflow_dispatch`-only since 2026-08-16; macOS CI never existed) left Windows broken for **20 commits** (`854cb4c`), let `setvbuf` crash the live booth (`752b94e`), and left macOS `Info.plist` empty (`3fe4ea8`).
  * Under `git pull --rebase`, the bump hook caused **12 code-changing version collisions** (28 with docs) in 300 commits ([DEVELOPMENT.md](../DEVELOPMENT.md#L101-L118)); missing `if:` gate on `Publish rolling windows-latest release` let PR #2 overwrite the production download channel with an **unmerged `refs/pull/N/merge` commit** (**D8**, [2026-08-07-win-station-bringup-defects.md](../perf/2026-08-07-win-station-bringup-defects.md#L246-L280)); 90-day artifact retention blew GitHub's quota (`52 artifacts, 6.5 GB`, [windows.yml](../../.github/workflows/windows.yml#L232-L235)).
  * **No staging environment:** The 2026-08-08 Windows 8 h monkey soak wrote up to **84 random event dispositions onto the live guard queue** and lost its click log due to Windows file locking ([2026-08-08-win-8h-soak.md](../perf/2026-08-08-win-8h-soak.md#L120-L154)); running `timeout`/`pkill` inside the live `timescaledb` container crash-restarted Postgres 3× and **lost 15 real motion events across 8 cameras** ([DEVELOPMENT.md](../DEVELOPMENT.md#L551-L560)).

### 7. Giant Untyped QML/JS Monoliths, 175 Production `WT_*` Env Hooks & Cold-Start Self-Starvation
* **Mistake:** Embedded complex state machines, 15+ soak drivers, and **175 unique `WT_*` env vars** inside shipping `src/main.cpp` (1,135 lines), `qml/Main.qml` (2,617 lines, 27 `Timer`s), and `qml/PlaybackScreen.qml` (3,626 lines, 40 `Timer`s), relied on untyped JS for safety guards, and let cold-start bursts starve critical queries.
* **Proof:**
  * Runtime type errors in production soaks: **171× `TypeError: Value is undefined`** (`EventsArea.qml:359`) and **60×** (`LiveMonitor.qml:1736`, [2026-08-08-win-8h-soak.md](../perf/2026-08-08-win-8h-soak.md#L84-L90)).
  * `NaN` comparisons (`end <= start`) failed OPEN into uncaught `RangeError` at 5 sites ([DEVELOPMENT.md](../DEVELOPMENT.md#L285-L294)), and `NaN` timestamps in `GroupsStatus.js` misclassified broken cameras as healthy (`:231-244`).
  * Static `Theme.qml` `readonly property` singleton made Light/Dark theme switching the largest unstarted UI refactor ([BACKLOG.md](../BACKLOG.md#L18)).
  * Animation-driven QML `Timer` left the booth clock showing the pre-hide timestamp (14 h 21 m old) as a **≤10 s wake-up transient** on re-expose ([2026-08-08-win-8h-soak.md](../perf/2026-08-08-win-8h-soak.md#L101-L109)).
  * Cold-start burst made 1 KB `/review/coverage` take **9.8–27.7 s** (9.6× slower than idle 1.0 s) and fetched it **twice**, forcing the first day-open of a process into a **22.3 s** 2,882-fragment whole-day fallback ([2026-09-01-win-the-app-starves-the-request-that-gates-its-own-first-open.md](../perf/2026-09-01-win-the-app-starves-the-request-that-gates-its-own-first-open.md#L8-L35)).
  * Unconditional `DeepLink::ensureSchemeRegistered()` on every launch ([main.cpp](../../src/main.cpp#L685)) let test runs hijack the operator's `cilex://` handler ([DEVELOPMENT.md](../DEVELOPMENT.md#L64-L68)); `QSettings` is per-OS-user rather than per-Watchtower-account ([Settings.h](../../src/models/Settings.h#L66-L69)) and shared globally via `cfprefsd` on macOS (`DEVELOPMENT.md:499-504`).

### 8. Implicit/Weak Client–Backend Contracts & LAN-Only Bandwidth Assumptions
* **Mistake:** Worked around missing/leaky backend contracts in client code and sized live walls for LAN-speed TCP-RTSP without designing to real remote WAN link budgets.
* **Proof:**
  * **WAN link-budget collapse:** Pushing 32 × 720p TCP-RTSP streams across a remote booth link whose actual clean ceiling was **~1.5–2 Mbit/s** (`0%` ICMP loss at 1–2 streams → `2%` at 3 → `5%` at 4 → `30%` at 6 streams) caused TCP congestion collapse and killed **83%** of sessions regardless of client engine ([2026-08-16-booth-path-capacity-and-where-im-blocked.md](../letters/2026-08-16-booth-path-capacity-and-where-im-blocked.md#L13-L65)). *(Earlier Aug 16 drafts blamed GStreamer cross-stream contention, which later same-day tests in [2026-08-16-booth-one-stream-1479.reply2.md](../letters/2026-08-16-booth-one-stream-1479.reply2.md#L36-L58) explicitly retracted — 1 bare GStreamer stream ran `14.79 fps`, matching ffmpeg's `15.05 fps`.)*
  * **Cookie-only media auth** (`Authorization: Bearer` rejected on `/streams/live/*` and `/review/*` — [2026-09-07-adaptive-live-quality.md](../plans/2026-09-07-adaptive-live-quality.md#L100-L101)) forced the 1,420-line loopback proxy and cross-NAM cookie syncing.
  * **Per-segment PTS resets / `#EXT-X-DISCONTINUITY` on every mosaic segment** (3,590 discontinuities in 3,591 segments) rendered the 16-camera playback wall **completely unseekable in-stream** — setting position moved the clock while video stayed on segments 0→62 ([2026-09-24-win-wall-seek-does-not-seek.md](../perf/2026-09-24-win-wall-seek-does-not-seek.md#L12-L84)).
  * **No per-tile mosaic fault isolation:** A **class defect across all 67 armed cameras** caused HTTP 200 with a **0-byte body** (2/2 armed placements failed vs 135/135 continuous-only walls clean), silently blanking all 16 cells ([2026-08-29-wall-soak-mac.md](../perf/2026-08-29-wall-soak-mac.md#L28-L65)).
  * **Fragile hostname-based station identity (`X-Watchtower-Station`):** Human-typed enrollment strings created permanent `unknown` rows, and Warden vs. App could point at different backends silently ([TitleBar.qml](../../qml/TitleBar.qml#L188-L205), [L303-L311](../../qml/TitleBar.qml#L303-L311)).
  * **Hardcoded lab-LAN defaults** (`http://192.168.1.79:8000` — [2026-08-07-win-station-bringup-defects.md](../perf/2026-08-07-win-station-bringup-defects.md#L117-L137)) broke off-LAN first runs.
  * **Missing server contracts forced misleading UI or local-only intent:** 17,218 snapshot 404s in 8 h ([2026-08-08-win-8h-soak.md](../perf/2026-08-08-win-8h-soak.md#L74-L82)); Standard-tier exports failed on **62% (23/37)** of motion episodes while [ExportDrawer.qml](../../qml/ExportDrawer.qml#L500-L515) promised `"always available"` ([2026-08-21-events-soak-mac-8h.md](../perf/2026-08-21-events-soak-mac-8h.md#L150-L163)); retention holds stayed local-only ([Settings.h](../../src/models/Settings.h#L74-L80)); and continuous-profile cameras with dead VMD stayed green for 5 hours ([BACKLOG.md](../BACKLOG.md#L94-L117)).

---

## Part 3 — Clean-Sheet Architecture & Tech Stack (Windows 11 + macOS)

Designing strictly for **Windows 11 (x64/ARM64 guard booths & office desks)** and **macOS (Apple Silicon laptops & desks)** — without Linux-first legacy — removes the bulk of Watchtower's accidental complexity.

```text
┌──────────────────────────────────────────────────────────────────────────────┐
│  UI Presentation Shell (Single-Viewport GPU Wall + Reactive Views Only)      │
│  Option A (1 team): Qt 6.8 LTS thin QML + QQuickRhiItem (D3D11 / Metal)      │
│  Option B (Win+Mac teams): WinUI 3 (D3D11) + SwiftUI/AppKit (Metal)          │
│  Zero business logic, zero JS state machines, zero QtMultimedia/WebView      │
└───────────────────────────────────────┬──────────────────────────────────────┘
                                        │ Typed state snapshots + GPU Texture Handles
┌───────────────────────────────────────▼──────────────────────────────────────┐
│  watchtower-core (Rust)                                                      │
│  • 4 Isolated HTTP/2 Pools (Auth, Playback, Prefetch, Thumbs) + SingleFlight │
│  • Unified Media Engine: Direct LGPL libav* + Custom AVIOContext             │
│    - Win11: D3D11VA -> ID3D11Texture2D -> 1 shared D3D11 NV12->RGB pass      │
│    - macOS: VideoToolbox -> CVPixelBuffer/IOSurface -> 1 shared Metal pass   │
│    - Export: In-process h264_mf (Win11) / h264_videotoolbox (macOS)          │
│    - Proven primitives: Coalescing Mailbox, ParkingLot, BuildPump, Reconnect │
│  • Worker-Owned SQLite WAL (machine_config, account_prefs, view_state,       │
│    availability_journal) + DPAPI/CredMan (Win11) / Keychain (macOS)          │
│  • Platform Module: Unbiased clocks, timeBeginPeriod(1), wake locks, UTF-8   │
└───────────────────────────────────────┬──────────────────────────────────────┘
                                        │ Named Pipe (Win11) / Unix Socket (macOS)
┌───────────────────────────────────────▼──────────────────────────────────────┐
│  cilex-warden (Single Static ~5 MB Rust Supervisor — Zero Python/PyInstaller) │
│  • Win11: Win32 Job Object (KILL_ON_JOB_CLOSE) + 64-bit COM ITaskService     │
│  • macOS: launchd LaunchAgent + flock                                        │
│  • Crash/WER settle wait + PDB/dSYM upload + Transactional Auto-Update Gate  │
└──────────────────────────────────────────────────────────────────────────────┘
```

### Layer A — Shared Core Engine: **Rust (`watchtower-core`)**
* **Why Rust:** Directly eliminates Watchtower's worst bug classes: cross-thread video-frame UAFs (`FrameCache`), manual `aliveSet` pointer tracking (`RtspVideoSource`), glibc-vs-MSVC CRT mismatches (`execinfo.h`, `setvbuf`), 231 runtime JS `TypeError`s, 5 `NaN` open-guards, and Qt 6.12's 2.5-minute `QV4` GC wedge.
* **Networking (`reqwest`/`hyper` + `rustls` over HTTP/2 + `rustls-platform-verifier`):**
  * **4 isolated pools by construction** (Auth/Control-Plane, Playback Control-Plane, Speculative Prefetch, Thumbnails/Snapshots), with in-pool request priority (`Focal > Visible > Fallback`), single-flight deduplication, session-generation cancel-on-abandon, far-seek coalescing, startup burst pacing (so `/review/coverage` is never starved by thumbnails), and separate `announce_after` vs `hard_deadline` timeouts.
  * Standard `Authorization: Bearer` + distinct `X-Cilex-Display-Session` headers on all API and media routes — no cross-pool cookie syncing.
* **Storage & Secrets (App-Owned SQLite WAL + OS Secret Stores):**
  * Replaces `QSettings` (which leaked across Watchtower accounts on Windows and ignored `$HOME` via `cfprefsd` on macOS) with **one worker-owned SQLite WAL database** cleanly split into `machine_config`, `account_prefs` keyed by `(server_id, user_id)`, `view_state` (debounced WAL commit + hourly freshness heartbeat + explicit `operator_quit` marker), and `availability_journal` (keeping `CameraAvailabilityJournal`'s immutable-batch outbox).
  * **Zero plaintext secrets on disk:** Store user refresh tokens and station credentials strictly in **Windows Credential Manager / DPAPI** and **macOS Keychain**.
* **Platform Hygiene (One Audited `platform/` Module):**
  * **Suspend-excluding monotonic clocks:** `QueryUnbiasedInterruptTime` (Windows 11) and `CLOCK_UPTIME_RAW` (macOS).
  * **Strict wire time:** `jiff` / `chrono::DateTime<Utc>` rejecting timezone-naive timestamps at deserialization.
  * **Windows 11 startup essentials:** `timeBeginPeriod(1)` for real-time frame pacing; `SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED)` while displaying a live wall (and `IOPMAssertion` / `ProcessInfo.beginActivity` on macOS); embedded Windows manifest with `<activeCodePage>UTF-8</activeCodePage>`, `<longPathAware>true</longPathAware>`, and `PerMonitorV2` DPI.
  * **Structured hang termination (fixing D6):** Never use `abort()` for intentional hang recovery on Windows (`0xC0000409` stack-corruption misfiling); write a structured hang marker + `MiniDumpWriteDump` and exit with a dedicated hang exit code (`0xE000DEAD`).

### Layer B — Unified Media & Export Engine: **Direct LGPL `libav*` (Pinned FFmpeg 7.x/8.x) → Zero-Copy Native GPU Surfaces**
* **Why one engine:** Eliminates GStreamer (124 threads / 2,462 handles / missing transitive DLLs / 4,576-file DMG bloat), QtMultimedia (AVFoundation synchronous GUI-thread playlist freeze, HEVC-in-TS rejection, global software-decode static lock, 900 MB decoder-pool stacking), external `ffmpeg.exe` (`drawtext` escaping breaks, missing `libx264`), and the **1,420-line loopback `HlsProxy`/`LiveProxy`**.
* **Live RTSP (`libavformat` + `libavcodec`):**
  * 1 lightweight reader thread per active stream with non-blocking `AVIOInterruptCB` for millisecond teardown.
  * Preserves every proven Watchtower primitive: single-slot coalescing mailbox, `ParkingLot` keyed strictly on immutable `(camera_id, stream_variant, url)` identity, `PipelineBuildPump` stagger, bounded async teardown, `ReconnectCoordinator` serialization, O(1) `isEmptyGreenNV12` rejection, frame-flow liveness, and adaptive RTSP→HTTP / HD→SD→OPT / snapshot-grid ladder sized to measured link capacity.
* **Recorded Playback, 16-Cam Server Mosaic & Remote Live (HLS / fMP4):**
  * Custom **`AVIOContext`** backed directly by `watchtower-core`'s pooled, authenticated, single-flight, cancel-on-abandon HTTP/2 client — zero loopback proxy, zero GUI-thread playlist blocking.
  * **Serialized player generations** (waiting on generation `N` decoder release before allocating `N+1` to prevent 900 MB pool spikes).
* **Zero-Copy Hardware Decode & Single-Viewport Multi-Tile Compositing:**
  * **Windows 11:** `AV_HWDEVICE_TYPE_D3D11VA` → `ID3D11Texture2D` (NV12) sampled directly in a **Direct3D 11** NV12→RGB shader (eliminating OpenGL RHI mismatch and directly attacking the measured 35.7% 3D compositing engine cost).
  * **macOS (Apple Silicon):** `AV_HWDEVICE_TYPE_VIDEOTOOLBOX` → `CVPixelBuffer` (`IOSurface`) → `CVMetalTextureCacheCreateTextureFromImage` sampled directly in a **Metal** shader (zero CPU readbacks, zero Metal cache warning floods, full HEVC-in-TS support bypassing AVFoundation).
  * **Critical GPU rule:** Render all 16–36 live tiles inside **ONE shared GPU swapchain/render pass** (`QQuickRhiItem`, single D3D11 `SwapChainPanel`, or single `CAMetalLayer`) — never 16–36 independent swapchains or `MTKView`s.
  * **Per-decoder HW/SW policy:** Hardware decode mandatory for live walls; per-stream graceful fallback only for corrupt archive segments (never a process-wide static env var).
* **In-Process Export & Filmstrip Harvesting (Clean H.264 Licensing):**
  * Use the same `libav*` libraries with **OS-native hardware encoders** (**Media Foundation `h264_mf`** on Windows 11; **VideoToolbox `h264_videotoolbox`** on macOS). This avoids GPL `libx264` AND avoids Cisco OpenH264's BSD-2-Clause caveat (Cisco's H.264 patent license covers only Cisco's runtime-downloaded prebuilt binary, not self-compiled bundled copies).
  * Render burn-in text overlays in-process (Direct2D / CoreGraphics / `tiny-skia` alpha-blended onto `AVFrame`) — zero `ffmpeg.exe` subprocesses or `drawtext` escaping breaks.
  * Harvest filmstrip thumbnails on a background worker via D3D11 `VideoProcessor` / `VTPixelTransferSession` — decoupled from UI rendering sinks.

### Layer C — UI Layer: Calibrated to Watchtower's Measured **61% UI Share**

**Why NOT Electron / Tauri / WebView:** Watchtower proved 3D compositing (35.7%) is already ~4× heavier than decode (9.2%) on Intel UHD 730. A Chromium WebView adds heavy DOM/Skia compositing overhead and cannot natively consume 16–36 raw RTSP H.264/HEVC streams with zero-copy D3D11/Metal texture sharing, sub-200 ms latency, frame-accurate stepping, and coalescing mailboxes without severe overhead or native-overlay airspace issues.

Because **61% of Watchtower's tracked client code (`35,385 / 58,099` LOC)** is specialized VMS UI (zoomable LOD timeline scrubber, filmstrip frame-stepper, 16-cam mosaic cell map, drag-and-drop cell-merge Live Arrange grid, 4-view Events workspace), the right UI layer depends directly on team structure:

| Option | Stack | Best When… | Pros (Backed by Watchtower Data) | Risks & Mitigations |
|---|---|---|---|---|
| **Option A — Recommended for a small/medium single team** | **Rust `watchtower-core` + Direct LGPL `libav*`** + **Qt 6.8 LTS (strictly LTS, NEVER beta)** with **thin declarative QML only** (`QQuickRhiItem` zero-copy D3D11/Metal textures; reactive `Theme`; zero JS state machines) | One team ships both Windows 11 & macOS and cannot duplicate ~35k LOC of specialized VMS UI twice | Preserves everything Qt did well in Watchtower (2.9% CPU on UHD 730, embedded `.qm`/fonts, reactive UI, **only 12/91 C++ files OS-guarded**) while **deleting** every Qt pain point: no QtMultimedia, no GStreamer, no 6.12 beta, no `QVariantMap` GC wedges, no untyped JS business logic, explicit D3D11 (Win11) / Metal (macOS) RHI. | Must observe Qt LGPLv3 (dynamic linking + relinking notice) or buy Qt Commercial; include standard `com.apple.security.cs.allow-jit` entitlement on macOS (or `QV4_FORCE_INTERPRETER=1`); strictly ban business logic & `Timer` state machines in QML. |
| **Option B — Recommended if dedicated Win + Mac UI teams exist** | **Rust `watchtower-core` + Direct LGPL `libav*`** (UniFFI / C-ABI) + **WinUI 3 (C++/WinRT or .NET 9 self-contained)** + **SwiftUI / AppKit** (each using ONE shared D3D11 / Metal wall viewport) | Best-in-class OS polish & zero Qt licensing/runtime footprint outweigh dual UI development | Native window chrome (no frameless `TitleBar.qml` resize hacks), native DPI/Cyrillic shaping, native dark/light modes, smallest signed bundles (~40–60 MB vs 4,576-file Qt+GStreamer DMG), zero Qt LGPL/commercial obligation. | Duplicates **~50–60% of total engineering effort** across two UI stacks; avoid `.NET 8 NativeAOT + WinUI 3` (use `.NET 9+` self-contained or C++/WinRT); enforce single-viewport GPU compositing. |
| **Option C — Single-codebase without Qt** | **Rust `watchtower-core` + Direct `libav*`** + **Flutter Desktop** (Dart + Impeller D3D11/Metal external textures) | Single statically-typed UI codebase with zero Qt licensing | Statically typed UI (eliminates JS `TypeError` & `NaN` open-guards), permissive BSD license, single codebase, native D3D11/Metal texture interop. | Dense desktop VMS widgets (multi-pane splitters, data grids, native OS menus, keyboard-first workflows) require more bespoke UI engineering than Qt or WinUI/AppKit; keep Dart GC off video hot paths. |

*(Whichever option is chosen, keep Watchtower's winning **clickable HTML/React prototype in `designs/`** strictly as the visual/UX specification and screenshot-diff acceptance oracle.)*

### Layer D — Native Supervision, Crash Capture, Signing & Packaging (Windows 11 + macOS)

| Concern | Windows 11 (Clean-Sheet) | macOS Apple Silicon (Clean-Sheet) |
|---|---|---|
| **Supervisor (`cilex-warden`)** | Single static **Rust** binary (~5 MB, zero Python/PyInstaller). Owns a **Win32 Job Object** (`KILL_ON_JOB_CLOSE`) directly — **2-process tree** (`warden → watchtower`, not 4-process `launcher → bootloader → child → watchtower`), named single-instance Mutex, and **named-pipe IPC** for clean `stop`/status/heartbeat (killing `CTRL_BREAK` error 87 & orphan respawns). Registers logon task via native 64-bit COM `ITaskService` (zero 32-bit WOW64 redirection, zero XML string fragility). | Single static **Rust** binary (~5 MB) managed by a user **`launchd` LaunchAgent** (`KeepAlive` + Unix domain socket IPC + `flock`). Zero `darwin_spawn_gate` / PyInstaller hacks. |
| **Crash & Symbol Pipeline** | Structured hang exit code + `MiniDumpWriteDump` + **64-bit WER LocalDumps** (`KEY_WOW64_64KEY` + read-back) + **dump-settle wait before sealing crash bundles** (fixing D7) + per-release **PDB archiving**. | In-app crash marker + `~/Library/Logs/DiagnosticReports` settle/harvest + per-release **dSYM archiving**. |
| **Graphical Installer & Auto-Update** | **Authenticode-signed 64-bit GUI Wizard** (**WiX v4 Burn/MSI** or **Inno Setup 6 64-bit**) meeting every operator requirement in [AGENTS.md](../../AGENTS.md#L8-L17): Detect existing install → Preserve config/identity → Server enrollment → Startup mode (`AfterSignIn` vs `UnattendedReboot` pre-flight check) → Transactional stage/swap → **Moving-video acceptance check** → Verified automatic rollback. **Zero PowerShell on target PCs** (never hits Restricted ExecutionPolicy). Auto-updates via **Velopack** or signed MSI orchestrated by `cilex-warden`. | **Developer-ID Signed & Notarized `.pkg` / `.dmg` + native SwiftUI Setup Wizard** installing `Watchtower.app` + `cilex-warden` LaunchAgent in one flow. Built against **pinned Xcode `MACOSX_DEPLOYMENT_TARGET=14.0`** with relocatable/static FFmpeg+deps — **NEVER linked against host Homebrew** (preventing accidental macOS 26+ floors). Auto-updates via **Sparkle 2** (EdDSA-signed appcast) integrated with rollback. |
| **Code Signing (Day-1 Budget)** | **Azure Trusted Signing** (~$10/mo) or EV Authenticode cert — non-negotiable on Windows 11 to stop **Smart App Control (SAC)** & SmartScreen from blocking fresh builds. | **Apple Developer ID** ($99/yr) + CI `notarytool` stapling — non-negotiable to eliminate Gatekeeper blocks. |

### Layer E — Build, CI/CD, Repo Hygiene & Backend Contracts to Lock Upfront
1. **Strict repo & machine isolation:** Keep ML/analytics workers (`tools/labs/`) in a separate repository and on dedicated compute hardware — never inside the desktop client repo or scheduled on live guard/office display PCs.
2. **Separate test/soak harnesses from shipping binaries:** Compile synthetic test drivers behind an explicit build feature (`--features test-harness`), never 175 `WT_*` env vars inside production code. Keep read-only runtime telemetry (`[MEMTEL]`, flight recorder) always compiled in.
3. **Never mutate tracked files in `pre-commit`:** Derive semantic version from **git tags + commit distance/SHA at build time** (`git describe --tags --dirty` into a build-generated header/manifest regenerated on every build). Eliminates 404 docs-triggered CI builds, rebase collisions, and BSD-vs-GNU `sed` failures.
4. **Always-on dual-OS CI (Windows 11 + macOS) + Dedicated Staging Environment:**
   * Path-filtered PR/push builds (`core/**`, `media/**`, `ui/**`, `warden/**`) with `sccache` + 3-day artifact retention (or self-hosted Mac mini + Windows runners) so neither OS ever goes uncompiled.
   * **Tag-gated releases only:** Never publish station channels from `pull_request` workflows; pin all toolchains/libs by SHA-256.
   * **Dedicated staging Cilex Vision instance** (with synthetic/replayed cameras) so monkey soaks and DB experiments never touch live guard queues or production TimescaleDB.
5. **Lock clean Cilex Vision backend contracts before writing client workarounds:**
   * Accept `Authorization: Bearer` (and `X-Cilex-Display-Session`) on ALL API and media routes (`/streams/live/*`, `/review/*`, snapshots) AND require short-lived signed tokens on RTSP/media ingest so revoking a stolen station actually terminates live video.
   * Never return plaintext camera passwords in `/streams`.
   * Continuously timestamped, seekable server mosaic segments with per-tile fault isolation (never 0-byte HTTP 200 across 16 tiles on armed-camera gaps; never 3,590 `#EXT-X-DISCONTINUITY` PTS resets blocking seek).
   * Server-backed retention holds, explicit per-camera export-tier availability metadata, camera VMD-silence health fields, cryptographic station IDs minted at enrollment, and mutation-tested RFC 3339 UTC-offset wire timestamps.

---

## Evidence Gaps & Open Decisions to Close Before Starting

1. **No 8-hour sustained 16-stream live-wall soak exists on either Windows 11 or macOS:** [2026-08-08-win-8h-soak.md](../perf/2026-08-08-win-8h-soak.md#L52-L70) ran `livePipes=16` for only 2% of samples (~10 min) and ended with an unresolved +444 MB private-bytes retention delta, while [2026-08-21-events-soak-mac-8h.md](../perf/2026-08-21-events-soak-mac-8h.md#L99) ran `livePipes=0`. Make a wall-pinned 8-hour 16-stream soak on both OSes the first benchmark gate of any clean-sheet build.
2. **Unverified fresh-PC & unattended-reboot installation baselines:** Clean-machine Windows 11 installation, unattended post-reboot startup, and second-Mac remote installation remain unverified at `bc73950` ([PROJECT_STATUS.md](../PROJECT_STATUS.md#L10), [L152](../PROJECT_STATUS.md#L152), [L216](../PROJECT_STATUS.md#L216)).
3. **Unmeasured software 1440p HEVC playback CPU cost on Windows 11 i5-12400:** [main.cpp](../../src/main.cpp#L322) notes this was never measured after flipping `QMediaPlayer` to software decode globally.
4. **Cilex Vision transport roadmap:** Confirm Cilex Vision's roadmap for authenticated RTSP / WebRTC (WHEP) / LL-HLS / continuous-PTS mosaic segments so the unified `libav*` ingest aligns with the server from Day 1.
5. **Team structure & Qt licensing decision:** Choosing between **Option A (Rust/`libav*` + Qt 6.8 LTS thin QML)**, **Option B (Rust/`libav*` + WinUI 3 + SwiftUI)**, and **Option C (Rust/`libav*` + Flutter Desktop)** hinges directly on whether you have dedicated Windows + macOS UI engineers and your LGPLv3 vs. commercial Qt posture.
