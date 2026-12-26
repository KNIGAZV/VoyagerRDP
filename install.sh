#!/usr/bin/env bash
# SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
# VoyagerRDP — one-click installer for KDE Plasma 6 Wayland (EN/RU).
# Automatically checks the system, installs packages, builds or copies the paired
# krdpserver + libKRdp bundle, generates TLS cert & NLA SAM DB, and starts the service.
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PREFIX_BIN="$HOME/.local/bin"
PREFIX_LIB="$HOME/.local/lib/krdp-enhanced"
DATA_DIR="$HOME/.local/share/krdp"
UNIT_DIR="$HOME/.config/systemd/user"
UNIT_FILE="$UNIT_DIR/krdp-enhanced.service"
CONFIG_FILE="$HOME/.config/krdpserverrc"
WRAPPER_BIN="$PREFIX_BIN/krdpserver-enhanced"
HELPER_BIN="$PREFIX_BIN/krdp-display-mode"
SAM_BIN="$PREFIX_BIN/krdp-setup-sam"
UNINSTALL_BIN="$PREFIX_BIN/krdp-uninstall"
CERT_FILE="$DATA_DIR/server.crt"
KEY_FILE="$DATA_DIR/server.key"
SAM_FILE="$DATA_DIR/sam.db"

MODE_CHECK=0
ASSUME_YES=0
OPT_PORT=""
OPT_ADDRESS="0.0.0.0"
OPT_VIDEO="auto"
BUNDLE_DIR=""
SKIP_BUILD=0
PASSWORD_STDIN=0
DO_INPUT_GROUP=1
DO_XRDP_FIX=1
DO_FIREWALL=1
USE_GUI=0
START_SERVICE=1
LANG_MODE=""

# Pre-scan --lang so --help and errors match the requested language
ARGS=("$@")
for ((i=0; i<${#ARGS[@]}; i++)); do
  if [[ "${ARGS[$i]}" == "--lang" && $((i+1)) -lt ${#ARGS[@]} ]]; then
    LANG_MODE="${ARGS[$((i+1))]}"
  elif [[ "${ARGS[$i]}" == --lang=* ]]; then
    LANG_MODE="${ARGS[$i]#*=}"
  fi
done
if [[ -z "$LANG_MODE" ]]; then
  LOC="${LC_ALL:-${LC_MESSAGES:-${LANG:-en}}}"
  if [[ "${LOC,,}" == ru* ]]; then LANG_MODE="ru"; else LANG_MODE="en"; fi
fi
case "$LANG_MODE" in
  en|ru) ;;
  *) echo "Invalid --lang value '$LANG_MODE' (expected: en or ru)." >&2; exit 2 ;;
esac
t() { if [[ "$LANG_MODE" == "ru" ]]; then printf '%s' "$2"; else printf '%s' "$1"; fi; }

usage() {
  if [[ "$LANG_MODE" == "ru" ]]; then
    cat << 'USAGE_RU'
Использование: ./install.sh [параметры]
  --check             Только проверить систему (ничего не менять)
  --yes               Не спрашивать подтверждений (брать значения по умолчанию)
  --port N            Задать порт RDP (1..65535; по умолчанию 3389, либо 3391 если занят)
  --address ADDR      Адрес прослушивания (по умолчанию: 0.0.0.0)
  --video MODE        auto | nvenc | software (по умолчанию: auto)
  --bundle DIR        Взять готовые krdpserver и libKRdp.so* из DIR (без сборки)
  --skip-build        Использовать уже собранные файлы из ./build/bin
  --password-stdin    Прочитать пароль для RDP из stdin (для автоматизации)
  --no-input-group    Не добавлять пользователя в группу input
  --no-xrdp-fix       Не предлагать изоляцию /etc/xrdp/startwm.sh
  --no-firewall       Не менять правила фаервола (ufw/firewalld)
  --no-start          Настроить, но не запускать службу
  --lang en|ru        Язык сообщений (по умолчанию определяется по локали)
  -h, --help          Показать эту справку
USAGE_RU
  else
    cat << 'USAGE_EN'
Usage: ./install.sh [options]
  --check             Read-only system check (makes no changes)
  --yes               Accept defaults without prompting
  --port N            RDP port (1..65535; default: 3389, or 3391 if busy)
  --address ADDR      Bind address (default: 0.0.0.0)
  --video MODE        auto | nvenc | software (default: auto)
  --bundle DIR        Install prebuilt krdpserver + libKRdp.so* from DIR (no build)
  --skip-build        Use already built binaries from ./build/bin
  --password-stdin    Read RDP password from stdin (for automation)
  --no-input-group    Do not add user to the input group
  --no-xrdp-fix       Do not offer /etc/xrdp/startwm.sh isolation
  --no-firewall       Do not modify firewall rules (ufw/firewalld)
  --no-start          Configure without starting the service
  --lang en|ru        Output language (auto-detected from locale by default)
  -h, --help          Show this help
USAGE_EN
  fi
}

need_arg() {
  local flag="$1" count="$2"
  if [[ "$count" -lt 2 ]]; then
    echo "$(t "Missing value for" "Не указано значение для") $flag" >&2
    usage >&2
    exit 2
  fi
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --check) MODE_CHECK=1; shift ;;
    --yes|-y) ASSUME_YES=1; shift ;;
    --port) need_arg "$1" "$#"; OPT_PORT="$2"; shift 2 ;;
    --address) need_arg "$1" "$#"; OPT_ADDRESS="$2"; shift 2 ;;
    --video) need_arg "$1" "$#"; OPT_VIDEO="$2"; shift 2 ;;
    --bundle) need_arg "$1" "$#"; BUNDLE_DIR="$2"; shift 2 ;;
    --skip-build) SKIP_BUILD=1; shift ;;
    --password-stdin) PASSWORD_STDIN=1; shift ;;
    --no-input-group) DO_INPUT_GROUP=0; shift ;;
    --no-xrdp-fix) DO_XRDP_FIX=0; shift ;;
    --no-firewall) DO_FIREWALL=0; shift ;;
    --no-start) START_SERVICE=0; shift ;;
    --lang) need_arg "$1" "$#"; shift 2 ;;
    --lang=*) shift ;;
    -h|--help) usage; exit 0 ;;
    *) echo "$(t "Unknown option" "Неизвестный параметр"): $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [[ -n "$OPT_PORT" ]]; then
  if ! [[ "$OPT_PORT" =~ ^[0-9]+$ ]] || (( OPT_PORT < 1 || OPT_PORT > 65535 )); then
    echo "$(t "Invalid --port value (expected 1..65535):" "Некорректный порт --port (ожидается 1..65535):") $OPT_PORT" >&2
    exit 2
  fi
fi
if ! python3 -c 'import ipaddress, sys; ipaddress.ip_address(sys.argv[1])' "$OPT_ADDRESS" >/dev/null 2>&1; then
  echo "$(t "Invalid --address value (expected IPv4/IPv6 literal):" "Некорректный --address (ожидается IPv4/IPv6 адрес):") $OPT_ADDRESS" >&2
  exit 2
fi
case "$OPT_VIDEO" in
  auto|nvenc|software) ;;
  *)
    echo "$(t "Invalid --video value (expected auto|nvenc|software):" "Некорректный --video (ожидается auto|nvenc|software):") $OPT_VIDEO" >&2
    exit 2 ;;
esac

GUI_TOOL=""
if command -v kdialog >/dev/null 2>&1; then
  GUI_TOOL="kdialog"
elif command -v zenity >/dev/null 2>&1; then
  GUI_TOOL="zenity"
fi
if [[ ! -t 0 && $ASSUME_YES -eq 0 && $PASSWORD_STDIN -eq 0 && $MODE_CHECK -eq 0 && -n "${DISPLAY:-${WAYLAND_DISPLAY:-}}" && -n "$GUI_TOOL" ]]; then
  USE_GUI=1
fi

if [[ -t 1 ]]; then
  C_OK=$'\033[1;32m'; C_WARN=$'\033[1;33m'; C_ERR=$'\033[1;31m'; C_INFO=$'\033[1;36m'; C_RST=$'\033[0m'
else
  C_OK=''; C_WARN=''; C_ERR=''; C_INFO=''; C_RST=''
fi

say()  { printf '%s==> %s%s\n' "$C_INFO" "$*" "$C_RST"; }
ok()   { printf '%s[OK] %s%s\n' "$C_OK" "$*" "$C_RST"; }
warn() { printf '%s[!] %s%s\n' "$C_WARN" "$*" "$C_RST"; }

# gui_dialog MODE TEXT [TITLE] — single place for kdialog/zenity differences.
# MODE: error | yesno | password | sorry | info. TITLE is used by zenity --password.
gui_dialog() {
  local mode="$1" text="$2" title="${3:-VoyagerRDP}"
  if [[ "$GUI_TOOL" == "kdialog" ]]; then
    case "$mode" in
      error)    kdialog --title "VoyagerRDP" --error "$text" ;;
      yesno)    kdialog --title "VoyagerRDP" --yesno "$text" ;;
      password) kdialog --title "VoyagerRDP" --password "$text" ;;
      sorry)    kdialog --title "VoyagerRDP" --sorry "$text" ;;
      info)     kdialog --title "VoyagerRDP" --msgbox "$text" ;;
    esac
  else
    case "$mode" in
      error)    zenity --error --no-markup --title="VoyagerRDP" --text="$text" ;;
      yesno)    zenity --question --no-markup --title="VoyagerRDP" --text="$text" ;;
      password) zenity --password --title="$title" ;;
      sorry)    zenity --warning --no-markup --title="VoyagerRDP" --text="$text" ;;
      info)     zenity --info --no-markup --title="VoyagerRDP" --text="$text" ;;
    esac
  fi
}

fail() {
  local tag
  tag="$(t "ERROR" "ОШИБКА")"
  printf '%s[%s] %s%s\n' "$C_ERR" "$tag" "$*" "$C_RST" >&2
  if [[ $USE_GUI -eq 1 ]]; then
    gui_dialog error "$*" >/dev/null 2>&1 || true
  fi
  exit 1
}

ask_yes_no() {
  local prompt="$1"
  local def="${2:-y}"
  if [[ $ASSUME_YES -eq 1 ]]; then
    [[ "$def" == "y" ]]
    return
  fi
  if [[ $USE_GUI -eq 1 ]]; then
    gui_dialog yesno "$prompt" >/dev/null 2>&1
    return
  fi
  local hint="[Y/n]"
  [[ "$def" == "n" ]] && hint="[y/N]"
  local ans=""
  read -r -p "$prompt $hint: " ans || true
  ans="${ans,,}"
  if [[ -z "$ans" ]]; then
    [[ "$def" == "y" ]]
    return
  fi
  [[ "$ans" == "y" || "$ans" == "yes" || "$ans" == "д" || "$ans" == "да" ]]
}

ask_password() {
  local p1="" p2=""
  if [[ $PASSWORD_STDIN -eq 1 ]]; then
    IFS= read -r p1 || true
    [[ -n "$p1" ]] || fail "$(t "Empty password passed on stdin." "Передан пустой пароль через stdin.")"
    printf '%s' "$p1"
    return
  fi
  if [[ $USE_GUI -eq 1 ]]; then
    while true; do
      p1="$(gui_dialog password "$(t "Choose an RDP login password (user: $USER)" "Придумайте пароль для входа по удалёнке (пользователь: $USER)")" "VoyagerRDP — $(t "RDP password for $USER" "пароль RDP для $USER")")" || fail "$(t "Installation cancelled." "Установка отменена.")"
      p2="$(gui_dialog password "$(t "Confirm password" "Повторите пароль для проверки")" "VoyagerRDP — $(t "confirm password" "повторите пароль")")" || fail "$(t "Installation cancelled." "Установка отменена.")"
      if [[ -z "$p1" ]]; then
        warn "$(t "Password cannot be empty." "Пароль не может быть пустым.")"
        continue
      fi
      if [[ "$p1" != "$p2" ]]; then
        gui_dialog sorry "$(t "Passwords do not match. Please try again." "Пароли не совпали. Попробуйте ещё раз.")" >/dev/null 2>&1 || true
        continue
      fi
      printf '%s' "$p1"
      return
    done
  fi
  if [[ $ASSUME_YES -eq 1 && ! -t 0 ]]; then
    fail "$(t "For non-interactive install, pass --password-stdin (or ensure $SAM_FILE already exists)." "Для неинтерактивной установки передайте пароль через --password-stdin (либо $SAM_FILE уже должен существовать).")"
  fi
  while true; do
    read -r -s -p "$(t "Choose an RDP password (user '$USER'): " "Придумайте пароль для входа по RDP (пользователь '$USER'): ")" p1; echo >&2
    read -r -s -p "$(t "Confirm password: " "Повторите пароль: ")" p2; echo >&2
    if [[ -z "$p1" ]]; then
      echo "$(t "Password cannot be empty." "Пароль не может быть пустым.")" >&2
      continue
    fi
    if [[ "$p1" != "$p2" ]]; then
      echo "$(t "Passwords do not match, please try again." "Пароли не совпали, попробуйте ещё раз.")" >&2
      continue
    fi
    printf '%s' "$p1"
    return
  done
}

run_root() {
  if [[ $(id -u) -eq 0 ]]; then
    "$@"
  elif [[ $USE_GUI -eq 1 ]] && command -v pkexec >/dev/null 2>&1; then
    pkexec "$@"
  else
    sudo "$@"
  fi
}

port_in_use() {
  local port="$1"
  if command -v ss >/dev/null 2>&1; then
    local out
    out="$(ss -tln 2>/dev/null | awk '{print $4}' || true)"
    grep -qE "[:.]${port}$" <<<"$out"
  else
    python3 - "$port" << 'PY_PORT'
import socket, sys
p = int(sys.argv[1])
s = socket.socket()
try:
    s.bind(("0.0.0.0", p))
    s.close()
    sys.exit(1)
except OSError:
    sys.exit(0)
PY_PORT
  fi
}

get_primary_ip() {
  local ip=""
  if command -v ip >/dev/null 2>&1; then
    ip="$(ip -4 route get 1.1.1.1 2>/dev/null | awk '{for(i=1;i<=NF;i++) if($i=="src"){print $(i+1); exit}}' || true)"
  fi
  if [[ -z "$ip" ]] && command -v hostname >/dev/null 2>&1; then
    ip="$(hostname -I 2>/dev/null | awk '{print $1}' || true)"
  fi
  printf '%s' "${ip:-$(t "<this-PC-IP>" "<IP-этого-ПК>")}"
}

detect_distro_family() {
  if [[ ! -f /etc/os-release ]]; then
    echo "unknown"
    return
  fi
  # Subshell: /etc/os-release variables must not leak into the installer.
  (
    # shellcheck disable=SC1091
    . /etc/os-release
    case " ${ID:-} ${ID_LIKE:-} " in
      *" ubuntu "*|*" debian "*) echo "debian" ;;
      *" fedora "*|*" rhel "*|*" centos "*) echo "fedora" ;;
      *" arch "*|*" manjaro "*|*" endeavouros "*|*" cachyos "*) echo "arch" ;;
      *) echo "unknown" ;;
    esac
  )
}

# bundle_info KEY: first value of KEY= from the prebuilt BUNDLE_INFO.txt.
bundle_info() {
  local key="$1"
  [[ -f "$USE_PREBUILT/BUNDLE_INFO.txt" ]] || return 0
  sed -n "s/^${key}=//p" "$USE_PREBUILT/BUNDLE_INFO.txt" | head -n1 || true
}

# bundle_soname LIB KEY: SONAME suffix after "LIB." (empty if the value doesn't match).
bundle_soname() {
  local lib="$1" val
  val="$(bundle_info "$2")"
  case "$val" in
    "$lib".*) printf '%s' "${val#"$lib".}" ;;
  esac
}

ver_ge() {
  python3 - "$1" "$2" << 'PY_VER'
import sys
def parse(v):
    nums = []
    for part in v.split("."):
        d = "".join(ch for ch in part if ch.isdigit())
        if d:
            nums.append(int(d))
    return tuple(nums + [0] * (3 - len(nums)))[:3]
sys.exit(0 if parse(sys.argv[1]) >= parse(sys.argv[2]) else 1)
PY_VER
}

say "$(t "VoyagerRDP — system check" "VoyagerRDP — проверка системы")"

[[ "$(uname -s)" == "Linux" ]] || fail "$(t "Only Linux (KDE Plasma 6 Wayland) is supported." "Поддерживается только Linux (KDE Plasma 6 Wayland).")"

DE="${XDG_CURRENT_DESKTOP:-}"
SESSION_TYPE="${XDG_SESSION_TYPE:-}"
if [[ "${DE,,}" == *kde* ]]; then
  ok "$(t "Desktop environment" "Рабочий стол"): $DE"
else
  warn "$(t "Current desktop '$DE' does not look like KDE Plasma 6. VoyagerRDP requires KDE Plasma 6 on Wayland." "Текущая среда '$DE' не похожа на KDE Plasma 6. VoyagerRDP работает только в KDE Plasma 6 на Wayland.")"
fi
if [[ "$SESSION_TYPE" == "wayland" ]]; then
  ok "$(t "Session: Wayland" "Сессия: Wayland")"
elif [[ -n "${WAYLAND_DISPLAY:-}" ]]; then
  ok "$(t "Detected Wayland socket" "Обнаружен Wayland-сокет"): $WAYLAND_DISPLAY"
else
  warn "$(t "Session is not Wayland ('$SESSION_TYPE'). Please log into Plasma (Wayland)." "Сессия не Wayland ('$SESSION_TYPE'). Для работы нужен вход в Plasma (Wayland).")"
fi

for cmd in python3 openssl systemctl; do
  if command -v "$cmd" >/dev/null 2>&1; then
    ok "$(t "Found" "Найден"): $cmd"
  else
    warn "$(t "Missing" "Не найден"): $cmd ($(t "will try to install" "попробуем установить"))"
  fi
done

if command -v kscreen-doctor >/dev/null 2>&1; then
  ok "$(t "Found" "Найден"): kscreen-doctor"
else
  warn "$(t "Missing: kscreen-doctor (needed for virtual displays and phone mode)" "Не найден: kscreen-doctor (нужен для переключения экранов и режима телефона)")"
fi

QDBUS_BIN=""
for cand in qdbus6 qdbus-qt6 qdbus; do
  if command -v "$cand" >/dev/null 2>&1; then QDBUS_BIN="$cand"; break; fi
done
if [[ -n "$QDBUS_BIN" ]]; then
  ok "$(t "Found" "Найден"): $QDBUS_BIN"
else
  warn "$(t "Missing: qdbus6 (needed for adapting the Plasma panel in phone mode)" "Не найден: qdbus6 (нужен для адаптации панели задач под телефон)")"
fi

USE_PREBUILT=""
if [[ -n "$BUNDLE_DIR" ]]; then
  [[ -x "$BUNDLE_DIR/krdpserver" ]] || fail "$(t "Executable krdpserver not found in --bundle" "В --bundle не найден исполняемый krdpserver"): '$BUNDLE_DIR'"
  compgen -G "$BUNDLE_DIR/libKRdp.so*" >/dev/null || fail "$(t "libKRdp.so* not found in --bundle" "В --bundle не найдена libKRdp.so*"): '$BUNDLE_DIR'"
  USE_PREBUILT="$BUNDLE_DIR"
  ok "$(t "Using prebuilt bundle" "Используется готовый бандл"): $BUNDLE_DIR"
elif [[ -x "$REPO_DIR/dist/krdpserver" ]] && compgen -G "$REPO_DIR/dist/libKRdp.so*" >/dev/null; then
  USE_PREBUILT="$REPO_DIR/dist"
  ok "$(t "Detected prebuilt bundle (no compilation needed!)" "Обнаружена готовая парная сборка (компиляция не понадобится!)"): $REPO_DIR/dist"
elif [[ $SKIP_BUILD -eq 1 ]]; then
  [[ -x "$REPO_DIR/build/bin/krdpserver" ]] || fail "$(t "Missing $REPO_DIR/build/bin/krdpserver (drop --skip-build)." "Не найден $REPO_DIR/build/bin/krdpserver (уберите --skip-build).")"
  compgen -G "$REPO_DIR/build/bin/libKRdp.so*" >/dev/null || fail "$(t "Missing libKRdp.so* in $REPO_DIR/build/bin." "Не найдена libKRdp.so* в $REPO_DIR/build/bin.")"
  USE_PREBUILT="$REPO_DIR/build/bin"
  ok "$(t "Using existing build pair from" "Используется уже собранная пара из") $USE_PREBUILT"
fi

DISTRO_FAMILY="$(detect_distro_family)"
ok "$(t "Distro family" "Семейство дистрибутива"): $DISTRO_FAMILY"

if [[ -n "$USE_PREBUILT" && -f "$USE_PREBUILT/BUNDLE_INFO.txt" ]]; then
  BUNDLE_ARCH="$(bundle_info ARCH)"
  CUR_ARCH="$(uname -m)"
  if [[ -n "$BUNDLE_ARCH" && "$BUNDLE_ARCH" != "$CUR_ARCH" ]]; then
    fail "$(t "Prebuilt bundle architecture ($BUNDLE_ARCH) does not match this system ($CUR_ARCH)." "Архитектура готового бандла ($BUNDLE_ARCH) не совпадает с этой системой ($CUR_ARCH).")"
  fi
  BUNDLE_DISTRO="$(bundle_info DISTRO)"
  if [[ -f /etc/os-release && "$DISTRO_FAMILY" == "debian" ]]; then
    MISSING_ABI=()
    REFRESHED_APT=0
    for abi_pair in "AVCODEC_SONAME:libavcodec" "SWSCALE_SONAME:libswscale" "AVUTIL_SONAME:libavutil"; do
      abi_key="${abi_pair%%:*}"
      abi_pkg_prefix="${abi_pair#*:}"
      abi_soname="$(bundle_info "$abi_key")"
      [[ -n "$abi_soname" ]] || continue
      abi_num="${abi_soname##*.}"
      abi_pkg="${abi_pkg_prefix}${abi_num}"
      if apt-cache show "$abi_pkg" >/dev/null 2>&1 || [[ -n "$(find /usr/lib -maxdepth 3 -name "$abi_soname" 2>/dev/null | head -n1 || true)" ]]; then
        continue
      fi
      if [[ $MODE_CHECK -eq 0 && $REFRESHED_APT -eq 0 ]]; then
        # On a fresh install / empty apt cache, refresh package lists before declaring ABI mismatch
        run_root apt-get update -qq >/dev/null 2>&1 || true
        REFRESHED_APT=1
        if apt-cache show "$abi_pkg" >/dev/null 2>&1; then
          continue
        fi
      fi
      MISSING_ABI+=("$abi_soname")
    done
    if [[ ${#MISSING_ABI[@]} -gt 0 ]]; then
      MISSING_STR="${MISSING_ABI[*]}"
      warn "$(t "This prebuilt bundle targets ${BUNDLE_DISTRO:-a newer distro} (${MISSING_STR}), which is not available in your apt repositories. Building from source or using a matching distro (e.g. Kubuntu 26.04) is required." "Этот готовый архив собран под ${BUNDLE_DISTRO:-более свежий дистрибутив} (${MISSING_STR}), которого нет в ваших apt-репозиториях. Нужна Kubuntu 26.04 (или сборка из исходников).")"
      if [[ $MODE_CHECK -eq 0 ]]; then
        fail "$(t "Incompatible system ABI for prebuilt bundle (${MISSING_STR} missing)." "Несовместимые системные библиотеки для готового архива (нет ${MISSING_STR}).")"
      fi
    elif [[ -n "$(bundle_info AVCODEC_SONAME)" || -n "$(bundle_info SWSCALE_SONAME)" || -n "$(bundle_info AVUTIL_SONAME)" ]]; then
      ok "$(t "Prebuilt bundle ABI matches system" "Версия системных библиотек подходит для бандла"): $(bundle_info AVCODEC_SONAME) $(bundle_info SWSCALE_SONAME) $(bundle_info AVUTIL_SONAME)"
    fi
  fi
fi
if [[ -z "$USE_PREBUILT" ]]; then
  QT_VER=""
  if command -v pkg-config >/dev/null 2>&1; then
    QT_VER="$(pkg-config --modversion Qt6Core 2>/dev/null || true)"
  fi
  if [[ -z "$QT_VER" ]]; then
    for qf in /usr/lib/*/cmake/Qt6/Qt6ConfigVersion.cmake /usr/lib64/cmake/Qt6/Qt6ConfigVersion.cmake /usr/share/cmake/Qt6/Qt6ConfigVersion.cmake; do
      if [[ -f "$qf" ]]; then
        QT_VER="$(grep -oE 'PACKAGE_VERSION "[0-9.]+"' "$qf" | head -n1 | grep -oE '[0-9.]+' || true)"
        if [[ -n "$QT_VER" ]]; then break; fi
      fi
    done
  fi
  if [[ -n "$QT_VER" ]]; then
    if ver_ge "$QT_VER" "6.10.0"; then
      ok "Qt6: $QT_VER (>= 6.10.0)"
    else
      warn "Qt6: $QT_VER ($(t "building requires >= 6.10.0, e.g. Kubuntu 26.04, Arch, or recent Fedora" "для сборки требуется >= 6.10.0 — нужна свежая система вроде Kubuntu 26.04, Arch или свежей Fedora"))"
    fi
  fi
fi

VIDEO_BACKEND="$OPT_VIDEO"
if [[ "$VIDEO_BACKEND" == "auto" ]]; then
  if command -v nvidia-smi >/dev/null 2>&1 && nvidia-smi -L >/dev/null 2>&1; then
    VIDEO_BACKEND="nvenc"
    ok "$(t "NVIDIA GPU detected -> hardware H.264 (nvenc)" "Найдена видеокарта NVIDIA -> аппаратный режим H.264 (nvenc)")"
  else
    VIDEO_BACKEND="software"
    ok "$(t "No NVIDIA GPU detected -> software H.264 (x264)" "Видеокарта NVIDIA не обнаружена -> программный режим H.264 (x264)")"
  fi
else
  ok "$(t "Video backend set manually" "Режим видео задан вручную"): $VIDEO_BACKEND"
fi

CHOSEN_PORT="$OPT_PORT"
if [[ -z "$CHOSEN_PORT" ]]; then
  if systemctl --user is-active --quiet krdp-enhanced.service 2>/dev/null; then
    CUR_PORT="$(grep -oE '\-\-port [0-9]+' "$UNIT_FILE" 2>/dev/null | awk '{print $2}' | head -n1 || true)"
    CHOSEN_PORT="${CUR_PORT:-3389}"
    ok "$(t "Existing krdp-enhanced service found, keeping port" "Обнаружена уже установленная служба krdp-enhanced, сохраняем порт"): $CHOSEN_PORT"
  elif ! port_in_use 3389; then
    CHOSEN_PORT=3389
    ok "$(t "Port 3389 is free" "Порт 3389 свободен")"
  elif ! port_in_use 3391; then
    CHOSEN_PORT=3391
    warn "$(t "Port 3389 is busy (e.g. xrdp or stock KRdp) -> selected port 3391" "Порт 3389 занят (например, xrdp или штатным KRdp) -> автоматически выбран порт 3391")"
  else
    fail "$(t "Ports 3389 and 3391 are both busy. Free one or pass --port." "Порты 3389 и 3391 уже заняты. Освободите один из них или укажите другой через --port.")"
  fi
else
  ok "$(t "Selected port" "Выбран порт"): $CHOSEN_PORT"
fi

IN_INPUT_GROUP=0
if [[ " $(id -nG "$USER") " == *" input "* ]]; then
  IN_INPUT_GROUP=1
  ok "$(t "User '$USER' is already in the input group (local takeover ready)" "Пользователь '$USER' уже состоит в группе input (перехват консоли готов)")"
else
  warn "$(t "User '$USER' is not in the input group yet (needed for local keyboard takeover)" "Пользователь '$USER' пока не в группе input (нужно для перехвата консоли с локальной клавиатуры)")"
fi

XRDP_NEEDS_ISOLATION=0
if [[ -f /etc/xrdp/startwm.sh ]] && grep -q '/etc/X11/Xsession' /etc/xrdp/startwm.sh && ! grep -q 'DBUS_SESSION_BUS_ADDRESS' /etc/xrdp/startwm.sh; then
  if systemctl is-active --quiet xrdp 2>/dev/null || [[ -x "$HOME/.xsession" ]]; then
    XRDP_NEEDS_ISOLATION=1
    warn "$(t "Detected xrdp with unisolated /etc/xrdp/startwm.sh (can break launching apps in Wayland)" "Обнаружен xrdp с неизолированным /etc/xrdp/startwm.sh (может ломать открытие проводника/окон в Wayland)")"
  fi
fi

if command -v ffmpeg >/dev/null 2>&1; then
  FF_ENC="$(ffmpeg -hide_banner -encoders 2>/dev/null || true)"
  if grep -q 'libx264' <<<"$FF_ENC"; then
    ok "$(t "ffmpeg supports libx264" "ffmpeg поддерживает libx264")"
  else
    warn "$(t "ffmpeg lacks libx264 (NVIDIA nvenc still works; AMD/Intel need libx264)" "ffmpeg без libx264 (на NVIDIA с nvenc всё равно будет работать; на AMD/Intel потребуется пакет с x264)")"
  fi
fi

FIREWALL_HINT=""
FIREWALL_NEEDS_RULE=""
if command -v ufw >/dev/null 2>&1; then
  UFW_OUT="$(ufw status 2>/dev/null || true)"
  if grep -qi '^Status: active' <<<"$UFW_OUT"; then
    if ! grep -qE "(^|[[:space:]])${CHOSEN_PORT}(/tcp)?[[:space:]].*ALLOW" <<<"$UFW_OUT"; then
      FIREWALL_NEEDS_RULE="ufw"
      FIREWALL_HINT="$(t "UFW appears active — allow LAN/VPN only, e.g.: sudo ufw allow from 192.168.0.0/16 to any port ${CHOSEN_PORT} proto tcp" "UFW активен — разрешите порт только для LAN/VPN, например: sudo ufw allow from 192.168.0.0/16 to any port ${CHOSEN_PORT} proto tcp")"
      warn "$FIREWALL_HINT"
    fi
  elif [[ -z "$UFW_OUT" && -f /etc/ufw/ufw.conf ]] && grep -qi '^ENABLED=yes' /etc/ufw/ufw.conf 2>/dev/null; then
    FIREWALL_NEEDS_RULE="ufw"
    FIREWALL_HINT="$(t "UFW appears enabled (/etc/ufw/ufw.conf) — allow LAN/VPN only, e.g.: sudo ufw allow from 192.168.0.0/16 to any port ${CHOSEN_PORT} proto tcp" "UFW включён (/etc/ufw/ufw.conf) — разрешите порт только для LAN/VPN, например: sudo ufw allow from 192.168.0.0/16 to any port ${CHOSEN_PORT} proto tcp")"
    warn "$FIREWALL_HINT"
  fi
elif command -v firewall-cmd >/dev/null 2>&1; then
  if firewall-cmd --state >/dev/null 2>&1; then
    FW_PORTS="$(firewall-cmd --list-ports 2>/dev/null || true)"
    FW_RICH="$(firewall-cmd --list-rich-rules 2>/dev/null || true)"
    if ! grep -qw "${CHOSEN_PORT}/tcp" <<<"$FW_PORTS" && ! grep -qE "port=\"${CHOSEN_PORT}\"[[:space:]]+protocol=\"tcp\"[[:space:]]+accept" <<<"$FW_RICH"; then
      FIREWALL_NEEDS_RULE="firewalld"
      FIREWALL_HINT="$(t "firewalld appears active — allow port on your trusted zone if needed (port ${CHOSEN_PORT}/tcp)." "firewalld активен — при необходимости разрешите порт ${CHOSEN_PORT}/tcp в доверенной зоне.")"
      warn "$FIREWALL_HINT"
    fi
  fi
fi

if [[ $MODE_CHECK -eq 1 ]]; then
  say "$(t "Check complete (--check): no changes made." "Проверка завершена (--check): система не изменялась.")"
  exit 0
fi

if ! ask_yes_no "$(t "Install VoyagerRDP for '$USER' on ${OPT_ADDRESS}:${CHOSEN_PORT} (video: ${VIDEO_BACKEND})?" "Установить VoyagerRDP для '$USER' на ${OPT_ADDRESS}:${CHOSEN_PORT} (видео: ${VIDEO_BACKEND})?")" "y"; then
  echo "$(t "Installation cancelled." "Установка отменена.")"
  exit 0
fi

# pkg_installed FAMILY PACKAGE: true when the distro package is installed.
pkg_installed() {
  case "$1" in
    debian)
      local st
      st="$(dpkg-query -W -f='${Status}' "$2" 2>/dev/null || true)"
      [[ "$st" == *"install ok installed"* ]] ;;
    fedora) rpm -q "$2" >/dev/null 2>&1 ;;
    arch)   pacman -Qi "$2" >/dev/null 2>&1 ;;
    *) return 1 ;;
  esac
}

# install_runtime_packages FAMILY PKG...: install only the missing runtime packages.
install_runtime_packages() {
  local family="$1" pkg
  shift
  local missing=()
  for pkg in "$@"; do
    pkg_installed "$family" "$pkg" || missing+=("$pkg")
  done
  if [[ ${#missing[@]} -eq 0 ]]; then
    return 0
  fi
  say "$(t "Installing missing runtime packages" "Устанавливаю недостающие системные пакеты"): ${missing[*]}"
  case "$family" in
    debian)
      run_root apt-get update -qq
      run_root env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends "${missing[@]}" \
        || warn "$(t "Could not install automatically" "Некоторые пакеты не удалось поставить автоматически"): ${missing[*]}" ;;
    fedora)
      run_root dnf install -y "${missing[@]}" \
        || warn "$(t "Could not install automatically" "Не удалось автоматически поставить"): ${missing[*]}" ;;
    arch)
      run_root pacman -S --needed --noconfirm "${missing[@]}" \
        || warn "$(t "Could not install automatically" "Не удалось автоматически поставить"): ${missing[*]}" ;;
  esac
}

install_deps_debian() {
  if [[ -n "$USE_PREBUILT" ]]; then
    local av_pkgs=(libavcodec62 libavutil60 libswscale9)
    if [[ -f "$USE_PREBUILT/BUNDLE_INFO.txt" ]]; then
      local c_av s_sw u_av
      c_av="$(bundle_soname libavcodec.so AVCODEC_SONAME)"
      s_sw="$(bundle_soname libswscale.so SWSCALE_SONAME)"
      u_av="$(bundle_soname libavutil.so AVUTIL_SONAME)"
      if [[ -n "$c_av" && -n "$s_sw" && -n "$u_av" ]]; then
        av_pkgs=("libavcodec${c_av}" "libavutil${u_av}" "libswscale${s_sw}")
      fi
    fi
    local rt_pkgs=(
      python3 openssl libkscreen-bin ffmpeg
      libfreerdp-server3-3 libfreerdp3-3 libwinpr3-3
      libkpipewire6 libkpipewirerecord6 libqt6keychain1
      libkf6statusnotifieritem6 libkf6crash6 libkf6guiaddons6
      libkf6configcore6 libkf6configgui6 libkf6coreaddons6 libkf6i18n6
      libqt6waylandclient6 libqt6network6 libqt6widgets6 libqt6gui6
      libqt6dbus6 libqt6core6t64 libxkbcommon0 libpam0g libwayland-client0
      "${av_pkgs[@]}"
    )
    if [[ -z "$QDBUS_BIN" ]]; then
      rt_pkgs+=(qdbus-qt6)
    fi
    install_runtime_packages debian "${rt_pkgs[@]}"
  else
    say "$(t "Installing build and runtime dependencies (apt)..." "Устанавливаю зависимости сборки и запуска (apt)...")"
    run_root bash -c '
      set -euo pipefail
      export DEBIAN_FRONTEND=noninteractive
      for src_file in /etc/apt/sources.list.d/ubuntu.sources /etc/apt/sources.list.d/debian.sources; do
        if [ -f "$src_file" ] && ! grep -q "deb-src" "$src_file"; then
          mkdir -p /var/backups
          cp -p "$src_file" "/var/backups/$(basename "$src_file").bak_$(date +%Y%m%d)"
          sed -i "s/^Types: deb$/Types: deb deb-src/" "$src_file"
        fi
      done
      apt-get -o Acquire::Retries=2 update
      apt-get -y --no-install-recommends build-dep krdp || {
        echo "ERROR: 'apt-get build-dep krdp' failed. Enable deb-src repositories or download a prebuilt release archive." >&2
        exit 1
      }
      apt-get -y --no-install-recommends install ninja-build g++ cmake pkg-config libavcodec-dev libavutil-dev libswscale-dev libpipewire-0.3-dev ffmpeg python3 openssl libkscreen-bin qt6-tools-dev-tools || \
      apt-get -y --no-install-recommends install ninja-build g++ cmake pkg-config libavcodec-dev libavutil-dev libswscale-dev libpipewire-0.3-dev ffmpeg python3 openssl
    '
  fi
}

install_deps_fedora() {
  if [[ -n "$USE_PREBUILT" ]]; then
    local rt_pkgs=(python3 openssl libkscreen qt6-qttools ffmpeg-free freerdp-libs kpipewire qtkeychain-qt6 kf6-kstatusnotifieritem kf6-kcrash kf6-kguiaddons kf6-kconfig kf6-kcoreaddons kf6-ki18n)
    install_runtime_packages fedora "${rt_pkgs[@]}"
  else
    say "$(t "Installing build and runtime dependencies (dnf)..." "Устанавливаю зависимости сборки и запуска (dnf)...")"
    local fedora_pkgs=(ninja-build gcc-c++ cmake pkgconf-pkg-config ffmpeg-free-devel pipewire-devel qtkeychain-qt6-devel python3 openssl libkscreen qt6-qttools)
    if ! run_root dnf builddep -y krdp; then
      warn "$(t "dnf builddep krdp failed — installing explicit -devel dependency list." "dnf builddep krdp не сработал — ставлю полный список -devel пакетов.")"
      fedora_pkgs+=(extra-cmake-modules qt6-qtbase-private-devel freerdp-devel kpipewire-devel plasma-wayland-protocols-devel pam-devel libxkbcommon-devel)
    fi
    run_root dnf install -y "${fedora_pkgs[@]}" || \
      fail "$(t "Failed to install build dependencies via dnf." "Не удалось установить зависимости сборки через dnf.")"
  fi
}

install_deps_arch() {
  if [[ -n "$USE_PREBUILT" ]]; then
    local rt_pkgs=(python openssl libkscreen qt6-tools ffmpeg freerdp kpipewire qtkeychain-qt6 kstatusnotifieritem kcrash kguiaddons kconfig kcoreaddons ki18n)
    install_runtime_packages arch "${rt_pkgs[@]}"
  else
    say "$(t "Installing build and runtime dependencies (pacman)..." "Устанавливаю зависимости сборки и запуска (pacman)...")"
    run_root pacman -S --needed --noconfirm cmake ninja gcc pkgconf ffmpeg freerdp kpipewire plasma-wayland-protocols qt6-base qt6-wayland qt6-declarative qt6-tools qtkeychain-qt6 extra-cmake-modules kconfig kdbusaddons kcmutils ki18n kcoreaddons kstatusnotifieritem kcrash kguiaddons libkscreen python openssl pipewire
  fi
}

case "$DISTRO_FAMILY" in
  debian) install_deps_debian ;;
  fedora) install_deps_fedora ;;
  arch)   install_deps_arch ;;
  *)
    if [[ -z "$USE_PREBUILT" ]]; then
      warn "$(t "Unknown distro — attempting build with installed packages." "Неизвестный дистрибутив — попробую собрать из уже установленных пакетов.")"
    fi
    ;;
esac

if [[ -z "$USE_PREBUILT" ]]; then
  say "$(t "Building VoyagerRDP (krdpserver + libKRdp) — this takes a couple of minutes..." "Собираю VoyagerRDP (krdpserver + libKRdp) — это займёт пару минут...")"
  cmake -S "$REPO_DIR" -B "$REPO_DIR/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING=OFF \
    -DBUILD_EXAMPLES=OFF
  cmake --build "$REPO_DIR/build" -j"$(nproc)" --target KRdp krdpserver
  USE_PREBUILT="$REPO_DIR/build/bin"
  ok "$(t "Build complete" "Сборка завершена")"
fi

if command -v ldd >/dev/null 2>&1; then
  MISSING_LIBS="$(LD_LIBRARY_PATH="$USE_PREBUILT${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" ldd "$USE_PREBUILT/krdpserver" "$USE_PREBUILT"/libKRdp.so.[0-9]*.[0-9]*.[0-9]* 2>/dev/null | grep '=> not found' | sort -u || true)"
  if [[ -n "$MISSING_LIBS" ]]; then
    printf '%s\n' "$MISSING_LIBS" >&2
    fail "$(t "Missing shared libraries listed above — install matching packages or build from source." "Не хватает системных библиотек (список выше) — установите нужные пакеты или соберите из исходников.")"
  fi
  ok "$(t "All shared libraries resolved (ldd OK)" "Все системные библиотеки на месте (ldd OK)")"
fi

say "$(t "Installing files to $PREFIX_BIN and $PREFIX_LIB..." "Устанавливаю файлы в $PREFIX_BIN и $PREFIX_LIB...")"
mkdir -p "$PREFIX_BIN" "$PREFIX_LIB" "$UNIT_DIR"
mkdir -p "$DATA_DIR"
chmod 700 "$DATA_DIR"

if systemctl --user is-active --quiet krdp-enhanced.service 2>/dev/null; then
  systemctl --user stop krdp-enhanced.service || true
fi

rm -f "$PREFIX_LIB"/libKRdp.so*
cp -a "$USE_PREBUILT"/libKRdp.so* "$PREFIX_LIB/"
install -m 755 "$USE_PREBUILT/krdpserver" "$PREFIX_BIN/krdpserver-enhanced.bin"
install -m 755 "$REPO_DIR/contrib/krdp-display-mode" "$HELPER_BIN"
install -m 755 "$REPO_DIR/contrib/krdp-setup-sam" "$SAM_BIN"

cat > "$WRAPPER_BIN" << 'WRAP_EOF'
#!/usr/bin/env bash
set -euo pipefail
export LD_LIBRARY_PATH="$HOME/.local/lib/krdp-enhanced${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "$HOME/.local/bin/krdpserver-enhanced.bin" "$@"
WRAP_EOF
chmod 755 "$WRAPPER_BIN"

if [[ -f "$REPO_DIR/uninstall.sh" ]]; then
  install -m 755 "$REPO_DIR/uninstall.sh" "$UNINSTALL_BIN"
fi

# Always install a dedicated desktop file whose Exec matches our real binary path,
# otherwise KWin Wayland denies zkde_screencast_unstable_v1 and org_kde_kwin_fake_input
# when a distro /usr/share/applications/org.kde.krdpserver.desktop points to /usr/bin/krdpserver.
mkdir -p "$HOME/.local/share/applications"
cat > "$HOME/.local/share/applications/org.kde.krdpserver-enhanced.desktop" << KDESK_EOF
# Managed-By: VoyagerRDP
[Desktop Entry]
Type=Application
Name=VoyagerRDP Server
Exec=${PREFIX_BIN}/krdpserver-enhanced.bin
NoDisplay=true
X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1,org_kde_kwin_fake_input
KDESK_EOF
if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database "$HOME/.local/share/applications" 2>/dev/null || true
fi
if command -v kbuildsycoca6 >/dev/null 2>&1; then
  kbuildsycoca6 >/dev/null 2>&1 || true
fi
ok "$(t "Binaries and helpers installed" "Бинарники и помощники установлены")"

if [[ -f "$CERT_FILE" && -f "$KEY_FILE" ]]; then
  ok "$(t "TLS certificate already exists" "Сертификат уже существует"): $CERT_FILE"
else
  say "$(t "Generating TLS certificate..." "Создаю сертификат шифрования...")"
  SSL_ERR=""
  if ! SSL_ERR="$(umask 077; openssl req -x509 -newkey rsa:4096 -nodes -days 3650 -subj "/CN=$(hostname -s 2>/dev/null || echo krdp)" \
    -keyout "$KEY_FILE" -out "$CERT_FILE" 2>&1 >/dev/null)"; then
    rm -f "$KEY_FILE" "$CERT_FILE"
    fail "$(t "Failed to generate TLS certificate:" "Не удалось создать TLS-сертификат:") ${SSL_ERR}"
  fi
  chmod 600 "$KEY_FILE"
  ok "$(t "TLS certificate created" "Сертификат создан")"
fi

# set_sam_password: ask for a password and store it in the SAM DB (kept in a local var).
set_sam_password() {
  local pw
  pw="$(ask_password)"
  printf '%s\n' "$pw" | "$SAM_BIN" --stdin "$USER" "$SAM_FILE"
}

if [[ -f "$SAM_FILE" && $PASSWORD_STDIN -eq 0 ]]; then
  if ask_yes_no "$(t "RDP password file ($SAM_FILE) already exists. Keep current password?" "Файл пароля RDP ($SAM_FILE) уже есть. Оставить текущий пароль?")" "y"; then
    ok "$(t "Existing RDP password kept" "Текущий пароль RDP сохранён")"
  else
    set_sam_password
  fi
else
  set_sam_password
fi

python3 - "$CONFIG_FILE" << 'PY_RC'
import datetime, os, pathlib, shutil, sys, tempfile
p = pathlib.Path(sys.argv[1])
p.parent.mkdir(parents=True, exist_ok=True)
today = datetime.date.today().strftime("%Y%m%d")

def atomic_write(target: pathlib.Path, content: str) -> None:
    fd, tmp_name = tempfile.mkstemp(dir=target.parent, prefix=target.name + ".")
    tmp = pathlib.Path(tmp_name)
    try:
        if target.exists():
            os.fchmod(fd, target.stat().st_mode & 0o777)
        else:
            os.fchmod(fd, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(content)
    except Exception:
        tmp.unlink(missing_ok=True)
        raise
    os.replace(tmp, target)

if p.exists():
    txt = p.read_text(encoding="utf-8", errors="replace")
    lines = txt.splitlines()
    in_gen = False
    already_enabled = False
    for line in lines:
        s = line.strip()
        if s.startswith("[") and s.endswith("]"):
            in_gen = (s.lower() == "[general]")
            continue
        if in_gen and not s.startswith(("#", ";")) and s.replace(" ", "") == "SystemUserEnabled=true":
            already_enabled = True
            break
    if already_enabled:
        sys.exit(0)
    shutil.copy2(p, p.with_name(p.name + f".bak_{today}"))
    out = []
    in_gen = False
    wrote = False
    for line in lines:
        s = line.strip()
        if s.startswith("[") and s.endswith("]"):
            if in_gen and not wrote:
                out.append("SystemUserEnabled=true")
                wrote = True
            in_gen = (s.lower() == "[general]")
            out.append(line)
            continue
        if in_gen and not s.startswith(("#", ";")) and s.startswith("SystemUserEnabled="):
            if not wrote:
                out.append("SystemUserEnabled=true")
                wrote = True
            continue
        out.append(line)
    if not wrote:
        if not in_gen:
            if out and out[-1].strip() != "":
                out.append("")
            out.append("[General]")
        out.append("SystemUserEnabled=true")
    atomic_write(p, "\n".join(out) + "\n")
else:
    atomic_write(p, "[General]\nSystemUserEnabled=true\n")
PY_RC
ok "$(t "Configured ~/.config/krdpserverrc (SystemUserEnabled=true)" "Настроен ~/.config/krdpserverrc (SystemUserEnabled=true)")"

NEED_RELOGIN=0
if [[ $IN_INPUT_GROUP -eq 0 && $DO_INPUT_GROUP -eq 1 ]]; then
  if ask_yes_no "$(t "Add '$USER' to the input group so local keyboard unlock takes over from RDP?" "Добавить '$USER' в группу input, чтобы ПК сам выкидывал удалёнку при вводе пароля за столом?")" "y"; then
    if run_root usermod -aG input "$USER"; then
      NEED_RELOGIN=1
      ok "$(t "Added '$USER' to input group (takes effect after next login/reboot)" "Пользователь '$USER' добавлен в группу input (заработает после выхода/перезагрузки)")"
    else
      warn "$(t "Could not add user to input group — remote desktop will still work." "Не удалось добавить в группу input — остальная удалёнка всё равно будет работать.")"
    fi
  fi
fi

if [[ $XRDP_NEEDS_ISOLATION -eq 1 && $DO_XRDP_FIX -eq 1 ]]; then
  if ask_yes_no "$(t "Isolate /etc/xrdp/startwm.sh so xrdp cannot break app launching in Wayland?" "Изолировать /etc/xrdp/startwm.sh, чтобы xrdp не ломал открытие окон и проводника в основном Wayland-столе?")" "y"; then
    # Quoted heredoc: $HOME and \t stay literal for the inner bash and Python.
    run_root bash -s -- "$(date +%Y%m%d)" << 'XRDP_FIX' || warn "$(t "Could not isolate /etc/xrdp/startwm.sh — you can do this later." "Не удалось изолировать /etc/xrdp/startwm.sh — можно сделать позже.")"
set -euo pipefail
cp -p /etc/xrdp/startwm.sh "/etc/xrdp/startwm.sh.bak_$1"
python3 - << 'PY_XRDP'
p = '/etc/xrdp/startwm.sh'
s = open(p, encoding='utf-8').read()
hook = '''if [ -x "$HOME/.xsession" ]; then
\tunset DBUS_SESSION_BUS_ADDRESS
\tunset WAYLAND_DISPLAY
\tunset SESSION_MANAGER
\texec "$HOME/.xsession"
fi

'''
marker = 'test -x /etc/X11/Xsession'
if marker in s:
    s = s.replace(marker, hook + marker, 1)
    open(p, 'w', encoding='utf-8').write(s)
PY_XRDP
XRDP_FIX
  fi
fi

# add_firewall_rules TOOL PORT: open PORT for LAN/VPN subnets only.
add_firewall_rules() {
  local tool="$1" port="$2"
  case "$tool" in
    ufw)
      run_root bash -c 'set -e; for net in 192.168.0.0/16 10.0.0.0/8 172.16.0.0/12; do ufw allow from "$net" to any port "$1" proto tcp comment "VoyagerRDP LAN/VPN"; done' _ "$port" ;;
    firewalld)
      run_root bash -c 'set -e; for net in 192.168.0.0/16 10.0.0.0/8 172.16.0.0/12; do firewall-cmd --permanent --add-rich-rule="rule family=\"ipv4\" source address=\"$net\" port port=\"$1\" protocol=\"tcp\" accept"; done; firewall-cmd --reload' _ "$port" ;;
    *) return 1 ;;
  esac
}

if [[ -n "$FIREWALL_NEEDS_RULE" && $DO_FIREWALL -eq 1 ]]; then
  if ask_yes_no "$(t "Open port ${CHOSEN_PORT}/tcp in ${FIREWALL_NEEDS_RULE} for private LAN/VPN subnets only (192.168.0.0/16, 10.0.0.0/8, 172.16.0.0/12)?" "Открыть порт ${CHOSEN_PORT}/tcp в ${FIREWALL_NEEDS_RULE} только для домашней сети и VPN (192.168.0.0/16, 10.0.0.0/8, 172.16.0.0/12)?")" "y"; then
    if add_firewall_rules "$FIREWALL_NEEDS_RULE" "$CHOSEN_PORT"; then
      FIREWALL_HINT=""
      FW_LABEL="$FIREWALL_NEEDS_RULE"
      if [[ "$FW_LABEL" == "ufw" ]]; then FW_LABEL="UFW"; fi
      ok "$(t "${FW_LABEL} rules added for LAN/VPN on port" "Правила ${FW_LABEL} для LAN/VPN добавлены на порт"): ${CHOSEN_PORT}"
    else
      warn "$(t "Could not update ${FIREWALL_NEEDS_RULE} automatically." "Не удалось автоматически обновить ${FIREWALL_NEEDS_RULE}.")"
    fi
  fi
fi

say "$(t "Writing user service" "Создаю пользовательскую службу") $UNIT_FILE..."
if [[ -f "$UNIT_FILE" ]]; then
  cp -p "$UNIT_FILE" "${UNIT_FILE}.bak_$(date +%Y%m%d)"
fi

{
  cat << UNIT_EOF
[Unit]
Description=VoyagerRDP Server (KDE Plasma 6 Wayland)
After=plasma-core.target

[Service]
Type=simple
ExecStartPre=-%h/.local/bin/krdp-display-mode restore-if-needed
ExecStart=%h/.local/bin/krdpserver-enhanced --plasma --desktopfile org.kde.krdpserver-enhanced --address ${OPT_ADDRESS} --port ${CHOSEN_PORT} --certificate %h/.local/share/krdp/server.crt --certificate-key %h/.local/share/krdp/server.key
ExecStopPost=-%h/.local/bin/krdp-display-mode restore-if-needed

Environment=KRDP_DESKTOP_VIDEO=${VIDEO_BACKEND}
Environment=KRDP_SPLIT_H264=1
Environment=KRDP_SAM_FILE=%h/.local/share/krdp/sam.db

Environment=KRDP_SINGLE_CLIENT_VIRTUAL=1
Environment=KRDP_VIRTUAL_EXCLUSIVE=1
Environment=KRDP_PHONE_TARGET_WIDTH=600
Environment=KRDP_PHONE_SCALE=1.5
Environment=KRDP_PHONE_PANEL_LOCATION=left
Environment=KRDP_PHONE_PANEL_HEIGHT=56
Environment=KRDP_PHONE_PANEL_ROWS=1

Environment=KRDP_LOCK_ON_DISCONNECT=1
Environment=KRDP_LOCAL_TAKEOVER=1
UNIT_EOF
  cat << 'UNIT_TAIL'

Environment=QT_QPA_PLATFORM=wayland
Environment=QT_LOGGING_RULES=org.kde.krdp*=true
LimitNOFILE=524288
MemoryMax=2G
Restart=always
RestartSec=2

[Install]
WantedBy=plasma-workspace.target
UNIT_TAIL
} > "$UNIT_FILE"

if [[ $START_SERVICE -eq 1 ]]; then
  say "$(t "Starting krdp-enhanced.service..." "Запускаю службу krdp-enhanced.service...")"
  systemctl --user daemon-reload
  systemctl --user enable --now krdp-enhanced.service
  sleep 2
  if systemctl --user is-active --quiet krdp-enhanced.service; then
    ok "$(t "krdp-enhanced.service is active" "Служба krdp-enhanced.service запущена")"
  else
    journalctl --user -u krdp-enhanced.service -n 20 --no-pager >&2 || true
    fail "$(t "Service failed to start — see logs above." "Служба не запустилась — смотри лог выше.")"
  fi
  if port_in_use "$CHOSEN_PORT"; then
    ok "$(t "Listening on port" "Порт слушается"): $CHOSEN_PORT"
  else
    warn "$(t "Port $CHOSEN_PORT is not listening yet (check: journalctl --user -u krdp-enhanced -n 30)" "Порт $CHOSEN_PORT пока не открылся (проверьте: journalctl --user -u krdp-enhanced -n 30)")"
  fi
else
  systemctl --user daemon-reload || true
  ok "$(t "Service configured (not started due to --no-start)" "Служба настроена (запуск отложен из-за --no-start)")"
fi

IP="$(get_primary_ip)"
RDP_FILE="$DATA_DIR/VoyagerRDP.rdp"
(umask 077; cat > "$RDP_FILE" << RDP_EOF
full address:s:${IP}:${CHOSEN_PORT}
username:s:${USER}
use multimon:i:1
span monitors:i:0
screen mode id:i:2
enablecredsspsupport:i:1
authentication level:i:2
prompt for credentials:i:1
desktopwidth:i:1920
desktopheight:i:1080
audiomode:i:0
audiocapturemode:i:0
redirectclipboard:i:1
RDP_EOF
)
chmod 600 "$RDP_FILE"
if [[ -d "$HOME/Desktop" ]]; then
  cp -f "$RDP_FILE" "$HOME/Desktop/VoyagerRDP.rdp"
  chmod 600 "$HOME/Desktop/VoyagerRDP.rdp"
fi
ok "$(t "Ready-to-use Windows client shortcut saved" "Готовый ярлык для Windows сохранён"): $RDP_FILE"
if [[ "$LANG_MODE" == "ru" ]]; then
  SUMMARY="$(cat << SUM_RU
VoyagerRDP установлен и готов к работе!

Как подключиться:
  Адрес:  ${IP}:${CHOSEN_PORT}
  Логин:  ${USER}
  Пароль: тот, что вы только что задали

Советы:
  - На Windows: просто скопируйте и запустите готовый файл VoyagerRDP.rdp (все мониторы уже включены) — либо введите ${IP}:${CHOSEN_PORT} в mstsc.
  - На Android (Microsoft Windows App): после входа нажмите меню сверху и переключитесь с мыши на палец (Touch).
  - При первом подключении подтвердите самоподписанный сертификат.
  - Безопасность: не пробрасывайте порт RDP напрямую в интернет — используйте WireGuard / Tailscale / VPN.
  - Удалить всё в один клик: запустите ~/.local/bin/krdp-uninstall (или uninstall.sh).
SUM_RU
)"
  if [[ $NEED_RELOGIN -eq 1 ]]; then
    SUMMARY+=$'\n\nВажно: чтобы заработал автоперехват с клавиатуры ПК, один раз выйдите из системы и войдите заново (или перезагрузитесь).'
  fi
else
  SUMMARY="$(cat << SUM_EN
VoyagerRDP is installed and ready!

How to connect:
  Address:  ${IP}:${CHOSEN_PORT}
  Username: ${USER}
  Password: the password you just configured

Tips:
  - On Windows: copy and double-click the generated VoyagerRDP.rdp file (multi-monitor is pre-enabled) — or enter ${IP}:${CHOSEN_PORT} in mstsc.
  - On Android (Microsoft Windows App): open the top floating menu and switch from Mouse pointer to Touch (finger).
  - Accept the self-signed TLS certificate on first connect.
  - Security: never expose the raw RDP port directly to the public internet — use WireGuard / Tailscale / VPN.
  - Uninstall cleanly: run ~/.local/bin/krdp-uninstall (or ./uninstall.sh).
SUM_EN
)"
  if [[ $NEED_RELOGIN -eq 1 ]]; then
    SUMMARY+=$'\n\nImportant: log out and back in once (or reboot) for local keyboard takeover to take effect.'
  fi
fi
if [[ -n "$FIREWALL_HINT" ]]; then
  SUMMARY+=$'\n\n'"$FIREWALL_HINT"
fi

echo
printf '%s\n' "$SUMMARY"
if [[ $USE_GUI -eq 1 ]]; then
  gui_dialog info "$SUMMARY" >/dev/null 2>&1 || true
fi
