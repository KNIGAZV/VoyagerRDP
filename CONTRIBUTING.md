# Contributing

Thank you for helping improve Enhanced KRdp!

## Key invariants

1. **Always keep `krdpserver` and `libKRdp.so*` paired.** The private frame representation differs from distro packages. Never mix a forked `krdpserver` with a system `libKRdp.so*` or vice versa.
2. **SPDX headers:** include `SPDX-License-Identifier:` headers in new source/script files matching existing repository licensing (`LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL`).
3. **No personal data or secrets:** do not commit certificates, `sam.db`, IPs, hostnames, usernames, or backup files (`*.bak*`).

## Building from source

Requires **KDE Plasma 6 Wayland**, **Qt >= 6.10.0**, **KF6 >= 6.22.0**, **FreeRDP >= 3.1**, `qt6keychain`, and FFmpeg dev libraries (`libavcodec`, `libavutil`, `libswscale`).

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DBUILD_EXAMPLES=OFF
cmake --build build -j"$(nproc)" --target KRdp krdpserver
```

## Checks & testing

Before opening a pull request, run:

```bash
bash -n install.sh uninstall.sh packaging/*.sh lab/*.sh
python3 -m py_compile contrib/krdp-setup-sam contrib/krdp-display-mode
desktop-file-validate "Install Enhanced KRdp.desktop"
```

For protocol/wire-level tests in an isolated container namespace, see [`lab/README.md`](lab/README.md).
Note that `lab/loopback.sh` only exercises the wire path; real KWin capture, mixed-DPI mapping, Windows `mstsc`, Android Windows App, NVENC, and reconnects should be verified separately when changing those paths.

## Pull requests

Keep PRs focused and describe:
- What changed and why.
- Which distro, Plasma version, GPU, and client (e.g. Windows `mstsc`, Android Windows App, `xfreerdp3`) you tested on.
