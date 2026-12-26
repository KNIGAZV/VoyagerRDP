#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
# VoyagerRDP — clean one-click uninstaller (EN/RU auto-detected by locale or --lang).
set -euo pipefail

LANG_MODE=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --lang)
      [[ $# -ge 2 ]] || { echo "Missing value for --lang (en|ru)" >&2; exit 2; }
      LANG_MODE="$2"; shift 2 ;;
    --lang=*) LANG_MODE="${1#*=}"; shift ;;
    -h|--help)
      echo "Usage: ./uninstall.sh [--lang en|ru]"
      exit 0 ;;
    *) echo "Unknown option: $1" >&2; exit 2 ;;
  esac
done

if [[ -z "$LANG_MODE" ]]; then
  LOC="${LC_ALL:-${LC_MESSAGES:-${LANG:-en}}}"
  if [[ "${LOC,,}" == ru* ]]; then LANG_MODE="ru"; else LANG_MODE="en"; fi
fi
t() { if [[ "$LANG_MODE" == "ru" ]]; then printf '%s' "$2"; else printf '%s' "$1"; fi; }

PREFIX_BIN="$HOME/.local/bin"
PREFIX_LIB="$HOME/.local/lib/krdp-enhanced"
DATA_DIR="$HOME/.local/share/krdp"
UNIT_FILE="$HOME/.config/systemd/user/krdp-enhanced.service"
DESKTOP_ENHANCED="$HOME/.local/share/applications/org.kde.krdpserver-enhanced.desktop"
DESKTOP_FALLBACK="$HOME/.local/share/applications/org.kde.krdpserver.desktop"

echo "==> $(t "Stopping krdp-enhanced.service..." "Останавливаю krdp-enhanced.service...")"
systemctl --user disable --now krdp-enhanced.service 2>/dev/null || true
if [[ -x "$PREFIX_BIN/krdp-display-mode" ]]; then
  "$PREFIX_BIN/krdp-display-mode" restore-if-needed 2>/dev/null || true
fi

rm -f "$UNIT_FILE" "$HOME/.config/systemd/user/krdp-enhanced.service.bak_"*
systemctl --user daemon-reload 2>/dev/null || true

echo "==> $(t "Removing installed files..." "Удаляю установленные файлы...")"
rm -rf "$PREFIX_LIB"
rm -f "$PREFIX_BIN/krdpserver-enhanced" "$PREFIX_BIN/krdpserver-enhanced.bin" \
      "$PREFIX_BIN/krdp-display-mode" "$PREFIX_BIN/krdp-setup-sam" "$PREFIX_BIN/krdp-uninstall" \
      "$HOME/Desktop/VoyagerRDP.rdp" "/run/user/$(id -u)/krdp-"*

for df in "$DESKTOP_ENHANCED" "$DESKTOP_FALLBACK"; do
  if [[ -f "$df" ]] && grep -q '^# Managed-By: VoyagerRDP' "$df"; then
    rm -f "$df"
    echo "[OK] $(t "Removed managed desktop entry" "Удалён управляемый ярлык"): $df"
  fi
done
if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database "$HOME/.local/share/applications" 2>/dev/null || true
fi
if command -v kbuildsycoca6 >/dev/null 2>&1; then
  kbuildsycoca6 >/dev/null 2>&1 || true
fi

if [[ -d "$DATA_DIR" ]]; then
  ans="n"
  if [[ -t 0 ]]; then
    read -r -p "$(t "Also delete certificate and password ($DATA_DIR)? [y/N]: " "Удалить также сертификат и пароль ($DATA_DIR)? [y/N]: ")" ans || true
  fi
  if [[ "${ans,,}" == "y" || "${ans,,}" == "yes" || "${ans,,}" == "д" || "${ans,,}" == "да" ]]; then
    rm -rf "$DATA_DIR"
    echo "[OK] $(t "Removed" "Удалено"): $DATA_DIR"
  else
    echo "[OK] $(t "Kept" "Оставлено"): $DATA_DIR"
  fi
fi

note_backup() {
  local pattern="$1" en="$2" ru="$3"
  if compgen -G "$pattern" >/dev/null 2>&1; then
    echo "[!] $(t "$en" "$ru")"
  fi
}
note_backup "/etc/xrdp/startwm.sh.bak_*" \
  "Note: backup of /etc/xrdp/startwm.sh was kept in /etc/xrdp/ (not modified during uninstall)." \
  "Примечание: резервная копия /etc/xrdp/startwm.sh оставлена в /etc/xrdp/ (при удалении не менялась)."
note_backup "$HOME/.config/krdpserverrc.bak_*" \
  "Note: backup of ~/.config/krdpserverrc exists in ~/.config/." \
  "Примечание: резервная копия ~/.config/krdpserverrc оставлена в ~/.config/."

echo "[OK] $(t "VoyagerRDP removed." "VoyagerRDP удалён.")"
