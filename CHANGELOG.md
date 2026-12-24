# Changelog

## 0.1.0 (VoyagerRDP, based on KDE `krdp` 6.6.4)

### Added
- **Audio redirection (`src/AudioStream.h`, `src/AudioStream.cpp`, `src/RdpConnection.cpp`):** implemented server-side `RDPSND` (static `rdpsnd` + `AUDIO_PLAYBACK_DVC` fallback) backed by a temporary virtual PipeWire `Audio/Sink` (`libpipewire-0.3`). Negotiates 16-bit PCM (`48/44.1/22.05 kHz`), skips idle silence to save WAN bandwidth, moves active non-filter streams away from local speakers, switches only runtime `default.audio.sink`, and cleanly restores speakers on disconnect/crash. Enabled `audiomode:i:0` by default in `windows-client/config.go` and `install.sh`-generated `VoyagerRDP.rdp`. Added `lab/audio_probe.cpp` and `lab/audio_loopback.sh` (verified both static `rdpsnd` and DVC modes).
- **Auto refresh-rate FPS & high-FPS pacing (`src/FramePacing.h`, `src/AbstractSession.cpp`, `src/VideoStream.cpp`):** remove hardcoded `60 FPS` cap; auto-detect max monitor refresh rate from `qGuiApp->screens()` (override with `KRDP_TARGET_FPS`, `15-240`), propagate to PipeWire `setMaxFramerate`, scale `gopSize = fps * 2` and `maxPending` (`4-12`), and remove artificial pacing sleeps when ACKs are active.
- **Dual-surface parallel H.264 NVENC (`src/VideoStream.cpp`, `src/DesktopEncoder.h`):** bypass NVIDIA `h264_nvenc`'s hard `4096 px` max width limit on wide dual-monitor setups (`4480x1440`, `5056x1440`, etc.) by creating two `MS-RDPEGFX` surfaces (`CreateSurface` + `MapSurfaceToOutput`) and encoding both monitors in parallel via zero-copy ROI slices on two independent `h264_nvenc` contexts (no CPU fallback).
- **NVENC low-latency tuning (`src/DesktopEncoder.h`):** disable `spatial-aq`/`temporal-aq`, reuse `AVFrame`, and scale `maxrate` dynamically by pixel area and FPS (`KRDP_NVENC_MAXRATE_MBPS`).
- Low-latency H.264 NVENC VBR video path with zero-copy `RGB0` and automatic `x264` software fallback (`KRDP_DESKTOP_VIDEO=nvenc|software`).
- Dual-monitor spatial composition (`DesktopMap`) with mixed-DPI smooth scaling and instant IDR resend on reconnect.
- RFX Progressive 64x64 tile-diff encoder with cumulative ACKs and adaptive backpressure for mobile/high-RTT clients.
- Built-in NLA/CredSSP authentication via `KRDP_SAM_FILE` (`NtlmSamFile`) and `contrib/krdp-setup-sam` (with pure-Python RFC 1320 MD4 fallback and `--stdin`).
- Single-client / phone virtual monitor mode (`MS-RDPEDISP`) with HiDPI scaling (`KRDP_PHONE_SCALE=1.5`), narrow vertical left Plasma panel, dynamic resize, and rotation.
- Client-driven multi-monitor virtual outputs (`KRDP_MULTI_VIRTUAL=1`) for 2-monitor clients connecting to 1-monitor hosts.
- Windows-like exclusive virtual mode (`KRDP_VIRTUAL_EXCLUSIVE=1`) via `contrib/krdp-display-mode` with `maximizeMode`/panel save, restore, and crash recovery.
- Optional local console takeover (`KRDP_LOCAL_TAKEOVER=1`) with evdev device filtering (`KRDP_INPUT_ALLOW_VIRTUAL`, `KRDP_INPUT_IGNORE_DEVICES`) and lock-on-disconnect (`KRDP_LOCK_ON_DISCONNECT=1`).
- One-click bilingual (EN/RU) installer (`install.sh`, `Install VoyagerRDP.desktop`), clean uninstaller (`uninstall.sh`), release bundler (`packaging/make-bundle.sh`), and `lab/` isolated loopback test suite.

### Fixed
- **Low-RTT frame pacing & pending-frame accounting (`src/FramePacing.h`, `src/VideoStream.cpp`):** compute the in-flight window from `maxRate` (RTT clamped `1-250 ms`) with a floor matching `VideoStream::maxPendingFrames()` (`backoff >= 4`, `recover >= 3`) so normal ACK batching (`pending=3` at `12 ms` RTT) does not throttle `req_fps` down to `11-30 FPS`; update `frameDelay` when `dropQueuedFrame()` removes a failed frame.
- `FakeInput::authenticate()` on async activation, `RDPEI` multitouch handling, mouse button release, and Android system cursor (`SYSPTR_DEFAULT`).
- Bidirectional clipboard empty-payload unsigned underflow guard (`dataLen < 4`).
- External TCP socket leak (`ESTAB`/`CLOSE-WAIT`) in `RdpConnection` via explicit `shutdown()` and `close()`.
- XDG validation errors in `Install VoyagerRDP.desktop` and terminal closing before users can read connection details.
- Atomic `0600` creation for `sam.db.tmp` in `contrib/krdp-setup-sam`.
- Fixed critical KWin Wayland permission denial / `SIGSEGV` when installing alongside stock `krdp`: `install.sh` now installs a dedicated `org.kde.krdpserver-enhanced.desktop` matching the real `krdpserver-enhanced.bin` path.
- Added `d->isActive()` null-proxy guards to `Screencasting::createRegionStream()` and `createVirtualMonitorStream()` (`src/screencasting.cpp`).
- Fixed `set -o pipefail` + `grep -q` false negatives in `install.sh` (including `ffmpeg` `libx264` detection) and switched `qt6-tools-dev-tools` to lightweight `qdbus-qt6`.
- Prebuilt `dist/` installs now automatically install all required runtime libraries (`freerdp3`, `kpipewire`, `qt6keychain`, `kf6*`, `ffmpeg`), verify ABI via `dist/BUNDLE_INFO.txt`, and verify zero missing `.so` files with `ldd`.
- `install.sh` now offers LAN/VPN-only firewall rules (`ufw`/`firewalld`), generates a ready-to-use `VoyagerRDP.rdp` (`use multimon:i:1`, NLA), and `make-bundle.sh` includes a plain-language `README-FIRST.txt`.

### Packaging
- Added Kubuntu/Ubuntu 26.04 `.deb` builder (`packaging/make-deb.sh`) and per-user GUI/CLI setup wizard (`packaging/krdp-enhanced-setup`) with menu entry `Setup VoyagerRDP`.
- Added Arch Linux (`packaging/arch/PKGBUILD`) and Fedora (`packaging/fedora/voyagerrdp.spec`) packaging recipes.
- Verified bare `ubuntu:26.04` `.deb` and `.tar.gz` installs from scratch; fixed empty `apt` cache ABI check in `install.sh`.
- Verified Arch (`makepkg`) and Fedora 43 (`rpmbuild`) package builds; added `qt6-qtbase-private-devel` and `freerdp` `BuildRequires` to Fedora spec and `-DCMAKE_SKIP_RPATH=ON` to Arch/Fedora recipes.


- **Zero-copy & zero-swap PipeWire capture (`src/PlasmaScreencastV1Session.cpp`, `src/VideoFrame.h`):** wrap `BGRA`/`BGRx`/`RGBA`/`RGBx` PipeWire buffers directly with `VideoFrame::rawOwner` lifetime pinning instead of `libKPipeWire`'s `toImage()` (`QImage::rgbSwapped_inplace()`) + `.copy()`. Cuts per-frame capture overhead at `5056x1440` from `56-129 ms` to `0.011-0.018 ms` (~5,000x faster). Verified exact R/G/B pixel order in both `H264_AVC420` and `RFX_PROGRESSIVE`.
- **Two-monitor identity zero-copy (`src/DesktopMap.h`):** extend the zero-copy fast path to 2-monitor identity layouts (`compose_avg_ms`: `4.30 ms` -> `0.002 ms`).
- **RFX progressive diff optimizations (`src/VideoStream.cpp`):** use `PipeWireFrame::damage` when provided by the compositor, switch fallback scanning to cache-friendly row-major order, and copy only dirty `64x64` tiles into `prevProgressiveImage` instead of full-frame `image.copy()`.
- **Software H.264 (`libx264`) tuning (`src/DesktopEncoder.h`):** capped CRF (`KRDP_X264_CRF`, default `24`), up to 4 threads, and reusable `AVFrame`/`AVPacket` buffers (avoids near-lossless `QP 0.53` CPU/bandwidth spikes: `1600x600` encode `33 ms` -> `12-16 ms`, P-frame size `20.9 KB` -> `1.1 KB`, `10.75 Mbps` -> `1.08 Mbps`; `5056x1440` encode `224-334 ms` -> `78-125 ms`).
- **Faster & safer display helper (`contrib/krdp-display-mode`):** avoid duplicate `save-state` (`--skip-save`) and redundant `kscreen-doctor -o` calls (`solo-multi` `7 s` -> `3 s`, connect `14 s` -> `7 s`, `restore` `9-12 s` -> `6 s`), increase disconnect `restore` timeout to `20 s`, detect `"applying config failed"` even when `kscreen-doctor` exits `0`, verify outputs are actually enabled, and exit `2` with `RESTORE_FAILED` otherwise.
