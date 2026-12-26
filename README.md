# VoyagerRDP (KDE Plasma 6 Wayland)

[English](README.md) | [Русский](README.ru.md)

An enhanced fork of KDE [`krdp`](https://invent.kde.org/plasma/krdp) (based on `6.6.4`) designed for daily remote desktop use on **KDE Plasma 6 Wayland** from **Windows (`mstsc /multimon`)** and **Android (Microsoft Windows App)**.

> **Quick start (one click, no build needed on Ubuntu/Kubuntu 26.04 x86_64):** download **`voyagerrdp-6.6.4-linux-x86_64.tar.gz`** (or the `.deb`) from [**Releases**](https://github.com/KNIGAZV/VoyagerRDP/releases/latest), unpack it, and double-click **`Install VoyagerRDP.desktop`** — or run `./install.sh`.
>
> **Building from source on other distros:** requires KDE Plasma 6 Wayland, **Qt 6.10+**, and **KF6 6.22+**.

## Quick install

1. Download/unpack a release archive or clone this repository.
2. Double-click **`Install VoyagerRDP.desktop`** — or run `./install.sh`.
3. Follow the prompts (confirm system password if packages need installing, and choose your RDP password).

`install.sh` automatically selects **English or Russian** based on your system locale (override with `--lang en` or `--lang ru`) and handles:
- Checking KDE Plasma 6 Wayland, Qt6/KF6 versions, `kscreen-doctor`, `qdbus6`, `ffmpeg` (`libx264`), free port (`3389`, or `3391` if busy), firewall status (`ufw`/`firewalld`), `xrdp` isolation, and keyboard remappers (`keyd`/`kanata`).
- Installing missing packages on Ubuntu/Kubuntu/Debian (`apt`), Fedora (`dnf`), or Arch (`pacman`).
- Using a prebuilt `dist/` bundle when present (zero compilation), otherwise building the **paired** `krdpserver` + `libKRdp.so*` targets so the ABI always matches.
- Installing a managed fallback `org.kde.krdpserver.desktop` if the distro `krdp` package is not installed, so KWin Wayland grants screencast/`FakeInput` access.
- Generating a self-signed TLS certificate, creating the NLA SAM database (`--stdin`, mode `600`, no password in argv), enabling `SystemUserEnabled=true` in `~/.config/krdpserverrc` (with backup), optionally adding your user to the `input` group for local takeover, and starting `krdp-enhanced.service`.
- Verifying bundle ABI (`dist/BUNDLE_INFO.txt`), installing missing runtime libraries (`freerdp3`, `kpipewire`, `qt6keychain`, `kf6*`, `ffmpeg`), checking `ldd` for zero missing `.so` files, optionally opening the port for **private LAN/VPN subnets only** (`192.168.0.0/16`, `10.0.0.0/8`, `172.16.0.0/12`), and generating a ready-to-use **`VoyagerRDP.rdp`** file (multi-monitor + audio + NLA pre-enabled).

Useful flags:
- `./install.sh --check` — read-only environment check.
- `./install.sh --lang en` / `--lang ru` — force installer output language.
- `./install.sh --bundle ./dist` — install from a prebuilt `krdpserver` + `libKRdp.so*` directory.
- `./install.sh --address 10.x.x.x --port 3391` — bind to a specific VPN/LAN address and port.
- `./install.sh --no-firewall` — do not modify `ufw` / `firewalld` rules.
- `./uninstall.sh` (or `~/.local/bin/krdp-uninstall`) — cleanly stop and remove VoyagerRDP.

> **Security note:** never expose the raw RDP port directly to the public internet. Use WireGuard, Tailscale, or another VPN (see [SECURITY.md](SECURITY.md)).

## What this fork adds over upstream KRdp

- **Low-latency H.264 NVENC VBR + zero-copy `RGB0`** (auto-falls back to `x264` on non-NVIDIA GPUs or when `KRDP_DESKTOP_VIDEO=software`).
- **True dual-monitor geometry** (`DesktopMap`): spatial left-to-right ordering, smooth scaling for mixed-DPI monitors, and instant IDR re-send on reconnect without black screens.
- **RFX Progressive encoder (64x64 tile diff)** with cumulative ACK tracking and adaptive backpressure for mobile/high-RTT links (Android Windows App).
- **NLA/CredSSP via `KRDP_SAM_FILE`** (`NtlmSamFile`) — works out of the box with native Windows `mstsc` and Android Windows App without `LD_PRELOAD` shims.
- **Single-client / phone virtual monitor (`MS-RDPEDISP`)** with HiDPI rendering (`KRDP_PHONE_SCALE=1.5`), slim left vertical Plasma panel during narrow phone sessions, dynamic resize, and rotation.
- **Client-driven multi-monitor virtual outputs** (`KRDP_MULTI_VIRTUAL=1`): when a 2-monitor client connects to a 1-monitor host (e.g. a laptop/VM), creates matching `KRDP-*` virtual outputs.
- **Optional Windows-like exclusive mode (`KRDP_VIRTUAL_EXCLUSIVE=1`)** via `contrib/krdp-display-mode`: disables physical outputs during a session, fits windows, saves/restores `maximizeMode` and Plasma panel state (including crash recovery on service start/stop).
- **Input & cursor fixes**: `FakeInput::authenticate()` on async activation, `RDPEI` multitouch channel, mouse button release fix, and Android system cursor (`SYSPTR_DEFAULT`).
- **Optional local console takeover (`KRDP_LOCAL_TAKEOVER=1`)**: on local physical input (`/dev/input/event*`), locks the screen (and wakes physical displays if in solo mode) without losing window state; on local unlock, disconnects active RDP sessions with `ERRINFO_DISCONNECTED_BY_OTHER_CONNECTION` without re-locking. Remote unlocks never kick the session.
- **Audio redirection (`RDPSND` + PipeWire virtual sink)**: automatically redirects PC audio to Windows/Android clients (`audiomode:i:0` enabled by default) over static `rdpsnd` or dynamic `AUDIO_PLAYBACK_DVC` (`48 kHz / 44.1 kHz / 22.05 kHz` 16-bit PCM). Switches only the runtime `default.audio.sink` (never the persistent configured device), moves active app streams (skipping PipeWire filter-chain loopbacks), drops pure idle silence to save bandwidth, and restores local speakers cleanly on disconnect or crash. Tunable via `KRDP_AUDIO`, `KRDP_AUDIO_DVC`, `KRDP_AUDIO_REDIRECT_DEFAULT`, `KRDP_AUDIO_LATENCY_MS`, and `KRDP_AUDIO_SILENCE_MS`.
- **Clipboard & keyboard layout**: bidirectional clipboard (with empty-payload bounds guard) and RU/EN layout switching via KDE D-Bus.
- **Socket & cleanup fixes**: explicit `shutdown()` + `close()` on external socket handles to prevent leaked `ESTAB`/`CLOSE-WAIT` descriptors across reconnects.

## Requirements & limitations

- **KDE Plasma 6 on Wayland** (relies on KWin screencast, `FakeInput`, `kscreen-doctor`, KWin Scripting, `qdbus6`, and `org.freedesktop.ScreenSaver`). GNOME/X11/wlroots are not supported.
- Building from source requires **Qt >= 6.10.0**, **KF6 >= 6.22.0**, **FreeRDP >= 3.1**, `qt6keychain`, and FFmpeg dev libraries (`libavcodec`, `libavutil`, `libswscale`). Tested on Kubuntu 26.04 LTS.
- Prebuilt `dist/` bundles depend on the system Qt/KF6/FFmpeg ABI of the distro they were built on (e.g. Kubuntu/Ubuntu 26.04 `x86_64`).
- For `KRDP_LOCAL_TAKEOVER=1`, the user running `krdpserver` needs read access to `/dev/input/event*` (re-login once after joining the `input` group). Without it, the server logs a single warning and continues working normally.
- On non-NVIDIA GPUs, `ffmpeg` must be built with `libx264` encoder support for H.264.

## Troubleshooting

- **Android Microsoft Windows App taps hit the center of the screen:** by default the fresh app starts in *Mouse pointer* mode. Open its top floating menu bar and switch to the **Touch** (finger) icon.
- **File manager or apps open invisibly when `xrdp` is also installed:** default `/etc/xrdp/startwm.sh` sources `/etc/X11/Xsession.d/95dbus_update-activation-env`, which overwrites the main Wayland `systemd --user` environment with `DISPLAY=:10.0` and `XDG_SESSION_TYPE=x11`. Let `install.sh` isolate `/etc/xrdp/startwm.sh` so `~/.xsession` runs inside its own `dbus-run-session` without touching the main session bus.
- **Local keyboard takeover does not trigger yet:** log out and log back in once after `install.sh` adds your user to the `input` group. If you use `keyd`/`kanata`, verify `KRDP_INPUT_ALLOW_VIRTUAL` is set in `~/.config/systemd/user/krdp-enhanced.service`.
- **Always keep `krdpserver` and `libKRdp.so*` paired:** the private frame representation differs from distro packages. `install.sh` handles this automatically.

## Environment variables

| Variable | Default | Description |
| --- | --- | --- |
| `KRDP_DESKTOP_VIDEO` | unset | `nvenc` or `software` (enables the custom compositor/encoder path). |
| `KRDP_SAM_FILE` | unset | Path to WinPR SAM file to enable NLA/CredSSP. |
| `KRDP_SINGLE_CLIENT_VIRTUAL` | unset | Enable virtual monitor mode for 1-monitor/mobile clients. |
| `KRDP_VIRTUAL_EXCLUSIVE` | unset | Disable physical outputs during virtual solo sessions (uses `krdp-display-mode`). |
| `KRDP_DISPLAY_HELPER` | auto | Path to `krdp-display-mode` (falls back to `$PATH`, then `~/.local/bin/krdp-display-mode`). |
| `KRDP_DISPLAY_STATE_FILE` | `$XDG_RUNTIME_DIR/krdp-display-state.json` | Where `krdp-display-mode` saves physical outputs & window geometries. |
| `KRDP_PHONE_TARGET_WIDTH` | `704` | Target short side (px, `600..1280`) for phone-like virtual screens (`install.sh` sets `600`). |
| `KRDP_PHONE_SCALE` | `1.0` | HiDPI render DPR for phone-like virtual screens (`install.sh` sets `1.5`). |
| `KRDP_PHONE_PANEL_LOCATION` | `left` | Temporary Plasma panel edge during narrow (`<900 px`) phone solo sessions (`left`/`right`/`top`/`bottom`). |
| `KRDP_PHONE_PANEL_HEIGHT` | `56` | Temporary Plasma panel thickness (px) during narrow phone solo sessions. |
| `KRDP_PHONE_PANEL_ROWS` | `1` | Temporary `icontasks` row count (`maxStripes`) during narrow phone solo sessions. |
| `KRDP_MULTI_VIRTUAL` | `1` | Set `0` to disable client-driven 2-monitor virtual outputs and use direct capture instead. |
| `KRDP_LOCK_ON_DISCONNECT` | `0` | `1` locks the KDE screen when the last active session disconnects. |
| `KRDP_LOCAL_TAKEOVER` | `0` | `1` enables local wake/lock on physical input and disconnect on local unlock. |
| `KRDP_INPUT_ALLOW_VIRTUAL` | empty | Comma-separated substrings of virtual `/dev/input` device names to include (e.g. `keyd virtual keyboard`). |
| `KRDP_INPUT_IGNORE_DEVICES` | empty | Comma-separated substrings of `/dev/input` device names to ignore. |
| `KRDP_STATS` | unset | `1` enables periodic FPS/latency logging. |
| `KRDP_FAST_SCALE` | unset | `1` uses fast LUT scaling instead of smooth scaling for mixed-DPI monitors. |

## Packages & release bundles

- **Kubuntu / Ubuntu 26.04 (`.deb`, recommended):** install `voyagerrdp_6.6.4-1_amd64.deb` via `sudo apt install ./voyagerrdp_6.6.4-1_amd64.deb` (or double-click), then run **Setup VoyagerRDP** from the app menu (or `krdp-enhanced-setup`). Build your own with `./packaging/make-deb.sh ./build/bin`.
- **Arch Linux:** `makepkg -si` inside `packaging/arch/` (verified container build on `archlinux:latest`, Qt 6.12 / KF 6.33 / `libavcodec 63`).
- **Fedora:** RPM spec at `packaging/fedora/voyagerrdp.spec` (verified `rpmbuild -bb` on `fedora:43`, Qt 6.10.3 / KF 6.30 / `libavcodec 61`).
- **Portable `.tar.gz` bundle:** build `KRdp` and `krdpserver`, then run:

```bash
./packaging/make-bundle.sh ./build/bin
```

This creates a verified `dist/` bundle (`krdpserver`, `libKRdp.so*`, `SHA256SUMS`) and a ready-to-upload `.tar.gz` release archive containing the installer and prebuilt binaries.

## Project docs

- [CHANGELOG.md](CHANGELOG.md) — fork changes over KDE `krdp` 6.6.4
- [CONTRIBUTING.md](CONTRIBUTING.md) — building, testing (`lab/loopback.sh`), and PR rules
- [SECURITY.md](SECURITY.md) — hardening, VPN recommendations, and vulnerability reporting
- [UPSTREAM_README.md](UPSTREAM_README.md) — original KDE `krdp` README ([license](UPSTREAM_README.md.license))

## Upstream & License

Based on KDE `krdp` 6.6.4.
Licensed under `LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL` — see [LICENSE](LICENSE), [`LICENSES/`](LICENSES/), and per-file SPDX headers.
