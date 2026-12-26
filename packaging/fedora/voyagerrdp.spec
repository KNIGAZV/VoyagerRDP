# SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
%global __provides_exclude_from ^%{_libdir}/voyagerrdp/.*$
Name:           voyagerrdp
Version:        6.6.4
Release:        1%{?dist}
Summary:        VoyagerRDP remote desktop server for KDE Plasma 6 Wayland
License:        LGPL-2.1-only OR LGPL-3.0-only
URL:            https://invent.kde.org/plasma/krdp
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  cmake
BuildRequires:  ninja-build
BuildRequires:  gcc-c++
BuildRequires:  pkgconf-pkg-config
BuildRequires:  extra-cmake-modules
BuildRequires:  qt6-qtbase-devel >= 6.10.0
BuildRequires:  qt6-qtbase-private-devel >= 6.10.0
BuildRequires:  qt6-qtdeclarative-devel
BuildRequires:  qt6-qtwayland-devel
BuildRequires:  qtkeychain-qt6-devel
BuildRequires:  kf6-kconfig-devel
BuildRequires:  kf6-kdbusaddons-devel
BuildRequires:  kf6-kcmutils-devel
BuildRequires:  kf6-ki18n-devel
BuildRequires:  kf6-kcoreaddons-devel
BuildRequires:  kf6-kstatusnotifieritem-devel
BuildRequires:  kf6-kcrash-devel
BuildRequires:  kf6-kguiaddons-devel
BuildRequires:  kpipewire-devel
BuildRequires:  pipewire-devel
BuildRequires:  freerdp-devel >= 3.1
BuildRequires:  freerdp
BuildRequires:  plasma-wayland-protocols-devel
BuildRequires:  ffmpeg-free-devel
BuildRequires:  pam-devel

Requires:       python3
Requires:       openssl
Requires:       libkscreen
Requires:       qt6-qttools
Requires:       ffmpeg-free
Requires:       freerdp-libs
Requires:       kpipewire
Requires:       qtkeychain-qt6
Requires:       kf6-kstatusnotifieritem
Requires:       kf6-kcrash
Requires:       kf6-kguiaddons
Requires:       kf6-kconfig
Requires:       kf6-kcoreaddons
Requires:       kf6-ki18n

%description
Fork of KDE KRdp with low-latency H.264 NVENC/x264, dual-monitor DesktopMap,
RFX Progressive mobile codec, built-in NLA/CredSSP via SAM, client-driven
virtual monitors (phone & 2-monitor), exclusive Windows-like display mode,
and optional local console takeover.

After installation, run "Setup VoyagerRDP" from your app menu (or run
krdp-enhanced-setup in a terminal).

%prep
%autosetup

%build
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_TESTING=OFF \
  -DBUILD_EXAMPLES=OFF \
  -DCMAKE_SKIP_RPATH=ON
cmake --build build --target KRdp krdpserver

%install
install -Dm755 build/bin/krdpserver %{buildroot}%{_libdir}/voyagerrdp/krdpserver
cp -a build/bin/libKRdp.so* %{buildroot}%{_libdir}/voyagerrdp/

install -dm755 %{buildroot}%{_bindir}
cat > %{buildroot}%{_bindir}/krdpserver-enhanced << 'WRAP_EOF'
#!/usr/bin/env bash
set -euo pipefail
export LD_LIBRARY_PATH="%{_libdir}/voyagerrdp${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec %{_libdir}/voyagerrdp/krdpserver "$@"
WRAP_EOF
chmod 755 %{buildroot}%{_bindir}/krdpserver-enhanced

install -Dm755 contrib/krdp-display-mode %{buildroot}%{_bindir}/krdp-display-mode
install -Dm755 contrib/krdp-setup-sam %{buildroot}%{_bindir}/krdp-setup-sam
install -Dm755 packaging/krdp-enhanced-setup %{buildroot}%{_bindir}/krdp-enhanced-setup

install -dm755 %{buildroot}%{_datadir}/applications
cat > %{buildroot}%{_datadir}/applications/org.kde.krdpserver-enhanced.desktop << 'KWIN_DSK'
[Desktop Entry]
Type=Application
Name=VoyagerRDP Server
Exec=%{_libdir}/voyagerrdp/krdpserver
NoDisplay=true
X-KDE-Wayland-Interfaces=zkde_screencast_unstable_v1,org_kde_kwin_fake_input
KWIN_DSK

cat > %{buildroot}%{_datadir}/applications/voyagerrdp-setup.desktop << 'SETUP_DSK'
[Desktop Entry]
Type=Application
Name=Setup VoyagerRDP
Name[ru]=Настроить VoyagerRDP
Comment=Configure VoyagerRDP remote desktop for your KDE Wayland session
Comment[ru]=Настройка удалённого рабочего стола VoyagerRDP для вашей сессии KDE Wayland
Exec=%{_bindir}/krdp-enhanced-setup
Icon=preferences-desktop-remote-desktop
Terminal=false
Categories=System;
SETUP_DSK

%files
%license LICENSE
%doc README.md README.ru.md CHANGELOG.md
%{_libdir}/voyagerrdp/
%{_bindir}/krdpserver-enhanced
%{_bindir}/krdp-display-mode
%{_bindir}/krdp-setup-sam
%{_bindir}/krdp-enhanced-setup
%{_datadir}/applications/org.kde.krdpserver-enhanced.desktop
%{_datadir}/applications/voyagerrdp-setup.desktop

%changelog
* Wed Dec 23 2026 VoyagerRDP <noreply@users.noreply.github.com> - 6.6.4-1
- Initial VoyagerRDP release package
