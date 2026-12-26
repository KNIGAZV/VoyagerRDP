#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
# Build a standalone .deb package for Kubuntu/Ubuntu 26.04 (amd64).
# Usage: ./packaging/make-deb.sh [build_bin_dir] [output_dir] [deb_revision]
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_BIN="${1:-$REPO_DIR/build/bin}"
OUT_DIR="${2:-$REPO_DIR/release}"
DEB_REV="${3:-1}"
VERSION="${VERSION:-$(sed -n 's/^set(PROJECT_VERSION "\([^"]*\)").*/\1/p' "$REPO_DIR/CMakeLists.txt" | head -n1)}"
VERSION="${VERSION:-6.6.4}"
ARCH="$(dpkg --print-architecture 2>/dev/null || echo amd64)"
PKG_DIR_NAME="voyagerrdp_${VERSION}-${DEB_REV}_${ARCH}"

[[ -x "$BUILD_BIN/krdpserver" ]] || { echo "Error: missing $BUILD_BIN/krdpserver" >&2; exit 1; }
compgen -G "$BUILD_BIN/libKRdp.so*" >/dev/null || { echo "Error: missing libKRdp.so* in $BUILD_BIN" >&2; exit 1; }

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
ROOT="$STAGE/$PKG_DIR_NAME"
mkdir -p "$ROOT/DEBIAN" \
  "$ROOT/usr/lib/voyagerrdp" \
  "$ROOT/usr/bin" \
  "$ROOT/usr/share/applications" \
  "$ROOT/usr/share/doc/voyagerrdp" \
  "$OUT_DIR"

# Install paired binaries cleanly isolated from distro krdp
install -m 755 "$BUILD_BIN/krdpserver" "$ROOT/usr/lib/voyagerrdp/krdpserver"
cp -a "$BUILD_BIN"/libKRdp.so* "$ROOT/usr/lib/voyagerrdp/"
if command -v strip >/dev/null 2>&1; then
  strip --strip-unneeded "$ROOT/usr/lib/voyagerrdp/krdpserver" || true
  for f in "$ROOT/usr/lib/voyagerrdp"/libKRdp.so.*; do
    [[ -f "$f" && ! -L "$f" ]] && strip --strip-unneeded "$f" || true
  done
fi
if command -v patchelf >/dev/null 2>&1; then
  patchelf --remove-rpath "$ROOT/usr/lib/voyagerrdp/krdpserver" || true
fi

cat > "$ROOT/usr/bin/krdpserver-enhanced" << 'WRAP_EOF'
#!/usr/bin/env bash
set -euo pipefail
export LD_LIBRARY_PATH="/usr/lib/voyagerrdp${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec /usr/lib/voyagerrdp/krdpserver "$@"
WRAP_EOF
chmod 755 "$ROOT/usr/bin/krdpserver-enhanced"

install -m 755 "$REPO_DIR/contrib/krdp-display-mode" "$ROOT/usr/bin/krdp-display-mode"
install -m 755 "$REPO_DIR/contrib/krdp-setup-sam" "$ROOT/usr/bin/krdp-setup-sam"
install -m 755 "$REPO_DIR/packaging/krdp-enhanced-setup" "$ROOT/usr/bin/krdp-enhanced-setup"

# KWin Wayland permission desktop entry (Exec matches real binary path!)
cat > "$ROOT/usr/share/applications/org.kde.krdpserver-enhanced.desktop" << 'KWIN_DSK'
[Desktop Entry]
Type=Application
Name=VoyagerRDP Server
Exec=/usr/lib/voyagerrdp/krdpserver
NoDisplay=true
X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1,org_kde_kwin_fake_input
KWIN_DSK

# User-facing menu entry (no untrusted prompt since installed in /usr/share/applications)
cat > "$ROOT/usr/share/applications/voyagerrdp-setup.desktop" << 'SETUP_DSK'
[Desktop Entry]
Type=Application
Name=Setup VoyagerRDP
Name[ru]=Настроить VoyagerRDP
Comment=Configure VoyagerRDP remote desktop for your KDE Wayland session
Comment[ru]=Настройка удалённого рабочего стола VoyagerRDP для вашей сессии KDE Wayland
Exec=/usr/bin/krdp-enhanced-setup
Icon=preferences-desktop-remote-desktop
Terminal=false
Categories=System;
SETUP_DSK

cp "$REPO_DIR/README.md" "$REPO_DIR/README.ru.md" "$REPO_DIR/CHANGELOG.md" "$REPO_DIR/LICENSE" "$ROOT/usr/share/doc/voyagerrdp/"
cat > "$ROOT/usr/share/doc/voyagerrdp/copyright" << 'COPY_EOF'
Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/
Upstream-Name: VoyagerRDP
Comment: Fork of KDE krdp 6.6.4

Files: *
License: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
 See /usr/share/doc/voyagerrdp/LICENSE and repository LICENSES/ directory.
COPY_EOF

# Compute exact FFmpeg SONAME deps dynamically from libKRdp
LIBKRDP_REAL="$(find "$ROOT/usr/lib/voyagerrdp" -maxdepth 1 -type f -name 'libKRdp.so.*' | head -n1)"
AVCODEC_NUM="$(readelf -d "$LIBKRDP_REAL" | sed -n 's/.*Shared library: \[libavcodec\.so\.\([0-9]*\)\].*/\1/p' | head -n1)"
SWSCALE_NUM="$(readelf -d "$LIBKRDP_REAL" | sed -n 's/.*Shared library: \[libswscale\.so\.\([0-9]*\)\].*/\1/p' | head -n1)"
AVUTIL_NUM="$(readelf -d "$LIBKRDP_REAL" | sed -n 's/.*Shared library: \[libavutil\.so\.\([0-9]*\)\].*/\1/p' | head -n1)"
for var in AVCODEC_NUM SWSCALE_NUM AVUTIL_NUM; do
  if ! [[ "${!var}" =~ ^[0-9]+$ ]]; then
    echo "Error: failed to determine numeric ${var} from ${LIBKRDP_REAL} (got '${!var}')" >&2
    exit 1
  fi
done

INSTALLED_KB="$(du -sk "$ROOT/usr" | awk '{print $1}')"

cat > "$ROOT/DEBIAN/control" << CTRL_EOF
Package: voyagerrdp
Version: ${VERSION}-${DEB_REV}
Section: net
Priority: optional
Architecture: ${ARCH}
Installed-Size: ${INSTALLED_KB}
Maintainer: VoyagerRDP <noreply@users.noreply.github.com>
Depends: python3, openssl, libkscreen-bin, qdbus-qt6, ffmpeg, libfreerdp-server3-3, libfreerdp3-3, libwinpr3-3, libkpipewire6, libkpipewirerecord6, libpipewire-0.3-0t64, libqt6keychain1, libkf6statusnotifieritem6, libkf6crash6, libkf6guiaddons6, libkf6configcore6, libkf6configgui6, libkf6coreaddons6, libkf6i18n6, libqt6waylandclient6, libqt6network6, libqt6widgets6, libqt6gui6, libqt6dbus6, libqt6core6t64, libxkbcommon0, libpam0g, libwayland-client0, libavcodec${AVCODEC_NUM}, libavutil${AVUTIL_NUM}, libswscale${SWSCALE_NUM}
Description: VoyagerRDP remote desktop server for KDE Plasma 6 Wayland
 Fork of KDE KRdp with low-latency H.264 NVENC/x264, dual-monitor DesktopMap,
 RFX Progressive mobile codec, built-in NLA/CredSSP via SAM, client-driven
 virtual monitors (phone & 2-monitor), exclusive Windows-like display mode,
 and optional local console takeover.
 .
 After installation, run "Setup VoyagerRDP" from your app menu (or run
 krdp-enhanced-setup in a terminal) to set your password and start the service.
CTRL_EOF

cat > "$ROOT/DEBIAN/postinst" << 'POST_EOF'
#!/bin/sh
set -e
if [ "$1" = "configure" ] && command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database /usr/share/applications >/dev/null 2>&1 || true
fi
exit 0
POST_EOF
chmod 755 "$ROOT/DEBIAN/postinst"

cat > "$ROOT/DEBIAN/postrm" << 'POSTRM_EOF'
#!/bin/sh
set -e
if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database /usr/share/applications >/dev/null 2>&1 || true
fi
exit 0
POSTRM_EOF
chmod 755 "$ROOT/DEBIAN/postrm"

DEB_PATH="$OUT_DIR/${PKG_DIR_NAME}.deb"
dpkg-deb --root-owner-group --build "$ROOT" "$DEB_PATH" >/dev/null
(cd "$OUT_DIR" && sha256sum "$(basename "$DEB_PATH")" > "$(basename "$DEB_PATH").sha256")
echo "[OK] Created .deb: $DEB_PATH"
dpkg-deb --info "$DEB_PATH"
echo "--- contents ---"
dpkg-deb --contents "$DEB_PATH"
