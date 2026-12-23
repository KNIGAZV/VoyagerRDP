# Enhanced KRdp Windows Client

Lightweight single-file Windows GUI launcher (`EnhancedKRdp.exe`, no installer or runtime needed) for connecting to an Enhanced KRdp host over `MS-RDPEGFX` H.264/AVC420 with:

- **One-click 2-monitor / multi-monitor mode** (`use multimon:i:1`).
- **Auto-tuned low-latency LAN `.rdp` profile** (H.264 video playback mode, font smoothing, desktop composition, dynamic resolution, clipboard).
- **Secure credential storage** via Windows Credential Manager (`CredWriteW` / `TERMSRV/<host>`) — passwords are never written in plaintext to disk and never passed on the command line.
- **No registry tweaks required** (`DWMFRAMEINTERVAL` applies only to a Windows RDP *host*, not to the `mstsc.exe` client connecting to Linux).
- Auto-detected **EN / RU** interface language.

## Build (from Linux or Windows)

```bash
GOOS=windows GOARCH=amd64 CGO_ENABLED=0 go build -trimpath -ldflags="-H=windowsgui -s -w" -o EnhancedKRdp.exe .
```
