#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
# Package a paired VoyagerRDP release bundle (dist/ + BUNDLE_INFO.txt + SHA256SUMS + tarball).
# Usage: ./packaging/make-bundle.sh [build_bin_dir] [output_dir] [distro_label]
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_BIN="${1:-$REPO_DIR/build/bin}"
OUT_DIR="${2:-$REPO_DIR/release}"
DISTRO_LABEL="${3:-Ubuntu/Kubuntu 26.04}"
VERSION="${VERSION:-$(sed -n 's/^set(PROJECT_VERSION "\([^"]*\)").*/\1/p' "$REPO_DIR/CMakeLists.txt" | head -n1)}"
VERSION="${VERSION:-6.6.4}"
ARCH="$(uname -m)"
PKG_NAME="voyagerrdp-${VERSION}-linux-${ARCH}"

[[ -x "$BUILD_BIN/krdpserver" ]] || { echo "Error: missing executable $BUILD_BIN/krdpserver" >&2; exit 1; }
compgen -G "$BUILD_BIN/libKRdp.so*" >/dev/null || { echo "Error: missing libKRdp.so* in $BUILD_BIN" >&2; exit 1; }

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT

mkdir -p "$STAGE/$PKG_NAME/dist" "$OUT_DIR"

# Copy repository files (excluding VCS, builds, local dist/release)
tar -C "$REPO_DIR" \
  --exclude='.git' \
  --exclude='./build*' \
  --exclude='./dist' \
  --exclude='./release' \
  --exclude='*.bak*' \
  --exclude='*.db' \
  --exclude='*.key' \
  --exclude='*.crt' \
  --exclude='*.pem' \
  --exclude='*.rdp' \
  --exclude='.env*' \
  --exclude='*.tmp' \
  --exclude='*.pyc' \
  --exclude='__pycache__' \
  -cf - . | tar -C "$STAGE/$PKG_NAME" -xf -

# Copy paired binaries
install -m 755 "$BUILD_BIN/krdpserver" "$STAGE/$PKG_NAME/dist/krdpserver"
cp -a "$BUILD_BIN"/libKRdp.so* "$STAGE/$PKG_NAME/dist/"

# Optionally strip unstripped binaries to keep the release archive small
if command -v strip >/dev/null 2>&1; then
  strip --strip-unneeded "$STAGE/$PKG_NAME/dist/krdpserver" || true
  for f in "$STAGE/$PKG_NAME/dist"/libKRdp.so.*; do
    if [[ -f "$f" && ! -L "$f" ]]; then
      strip --strip-unneeded "$f" || true
    fi
  done
fi

# Optionally remove build RUNPATH if patchelf is installed
if command -v patchelf >/dev/null 2>&1; then
  patchelf --remove-rpath "$STAGE/$PKG_NAME/dist/krdpserver" || true
fi

# Record exact ABI metadata so install.sh can verify compatibility cleanly
LIBKRDP_REAL="$(find "$STAGE/$PKG_NAME/dist" -maxdepth 1 -type f -name 'libKRdp.so.*' | head -n1)"
AVCODEC_SONAME="$(readelf -d "$LIBKRDP_REAL" | sed -n 's/.*Shared library: \[\(libavcodec\.so\.[0-9]*\)\].*/\1/p' | head -n1 || true)"
SWSCALE_SONAME="$(readelf -d "$LIBKRDP_REAL" | sed -n 's/.*Shared library: \[\(libswscale\.so\.[0-9]*\)\].*/\1/p' | head -n1 || true)"
AVUTIL_SONAME="$(readelf -d "$LIBKRDP_REAL" | sed -n 's/.*Shared library: \[\(libavutil\.so\.[0-9]*\)\].*/\1/p' | head -n1 || true)"

cat > "$STAGE/$PKG_NAME/dist/BUNDLE_INFO.txt" << INFO_EOF
DISTRO=${DISTRO_LABEL}
ARCH=${ARCH}
VERSION=${VERSION}
AVCODEC_SONAME=${AVCODEC_SONAME}
SWSCALE_SONAME=${SWSCALE_SONAME}
AVUTIL_SONAME=${AVUTIL_SONAME}
BUILT_UTC=$(date -u +"%Y-%m-%dT%H:%M:%SZ")
INFO_EOF

# Plain-language quick guide right inside the unpacked release folder
cat > "$STAGE/$PKG_NAME/README-FIRST.txt" << FIRST_EOF
VoyagerRDP (${VERSION}, ${DISTRO_LABEL}, ${ARCH})
=======================================================

[RU] Как установить (простыми шагами):
1. Распакуйте весь архив в любую папку (например, Загрузки).
2. Дважды кликните "Install VoyagerRDP.desktop".
   Если KDE спросит о доверии/запуске — нажмите "Продолжить" / "Запустить".
   Либо откройте терминал в этой папке и выполните: bash install.sh
3. Следуйте подсказкам: введите пароль системы (если нужно поставить пакеты),
   придумайте пароль для удалённого входа и согласитесь открыть порт для домашней сети.
4. В конце появится готовый файл VoyagerRDP.rdp (в ~/.local/share/krdp/ и на Рабочем столе).
   Скопируйте его на Windows-компьютер и запустите — все мониторы уже включены!

Примечание: для подключения не из домашней сети используйте VPN (WireGuard / Tailscale).
Удалить всё: ~/.local/bin/krdp-uninstall (или ./uninstall.sh).

[EN] Quick install:
1. Unpack this archive to any folder.
2. Double-click "Install VoyagerRDP.desktop" (click Continue/Execute if KDE asks),
   or open a terminal here and run: bash install.sh
3. Follow the prompts to install runtime dependencies, set your RDP password,
   and optionally open the port for private LAN/VPN subnets only.
4. Copy the generated VoyagerRDP.rdp file to Windows and double-click it
   (multi-monitor and NLA are pre-enabled).

Note: do not expose raw RDP to the public internet — use WireGuard / Tailscale / VPN.
Uninstall: ~/.local/bin/krdp-uninstall (or ./uninstall.sh).
FIRST_EOF

(
  cd "$STAGE/$PKG_NAME/dist"
  sha256sum krdpserver libKRdp.so.* BUNDLE_INFO.txt > SHA256SUMS
)

TARBALL="$OUT_DIR/${PKG_NAME}.tar.gz"
tar -C "$STAGE" -czf "$TARBALL" "$PKG_NAME"
(
  cd "$OUT_DIR"
  sha256sum "$(basename "$TARBALL")" > "$(basename "$TARBALL").sha256"
)

echo "[OK] Created release archive: $TARBALL"
echo "[OK] Checksum file:           ${TARBALL}.sha256"
ls -lh "$TARBALL" "${TARBALL}.sha256"
