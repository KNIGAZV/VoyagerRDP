# VoyagerRDP (KDE Plasma 6 Wayland)

[English](README.md) | [Русский](README.ru.md)

Доработанный форк KDE [`krdp`](https://invent.kde.org/plasma/krdp) (на базе `6.6.4`) для ежедневной работы по удалённому рабочему столу в **KDE Plasma 6 Wayland** с **Windows (`mstsc /multimon`)** и **Android (Microsoft Windows App)**.

> **Быстрый старт (в один клик, без сборки на Ubuntu/Kubuntu 26.04 x86_64):** скачайте **`voyagerrdp-6.6.4-linux-x86_64.tar.gz`** (или `.deb`) из раздела [**Releases**](https://github.com/KNIGAZV/VoyagerRDP/releases/latest), распакуйте и **дважды кликните `Install VoyagerRDP.desktop`** — либо запустите `./install.sh`.
>
> **Сборка из исходников на других дистрибутивах:** нужна KDE Plasma 6 на Wayland, **Qt 6.10+** и **KF6 6.22+**.

## Быстрая установка

1. Скачайте и распакуйте архив релиза (или клонируйте репозиторий).
2. Дважды кликните **`Install VoyagerRDP.desktop`** — или запустите `./install.sh`.
3. Следуйте подсказкам (подтвердите пароль системы, если нужно доставить пакеты, и придумайте пароль для RDP).

`install.sh` сам определяет язык (**русский/английский**) по локали системы (можно задать вручную через `--lang ru` / `--lang en`) и автоматически делает всё остальное:
- Проверяет KDE Plasma 6 Wayland, версии Qt6/KF6, `kscreen-doctor`, `qdbus6`, `ffmpeg` (`libx264`), свободный порт (`3389`, либо `3391` если занят), статус фаервола (`ufw`/`firewalld`), изоляцию `xrdp` и ремапперы клавиатуры (`keyd`/`kanata`).
- Ставит недостающие пакеты на Ubuntu/Kubuntu/Debian (`apt`), Fedora (`dnf`) или Arch (`pacman`).
- Использует готовый бандл `dist/`, если он рядом (без компиляции), либо собирает **парную** сборку `krdpserver` + `libKRdp.so*`, чтобы ABI всегда совпадал.
- Ставит отдельный `org.kde.krdpserver-enhanced.desktop` (с меткой `# Managed-By: VoyagerRDP`), чтобы KWin Wayland разрешал захват экрана и `FakeInput` для `~/.local/bin/krdpserver-enhanced.bin`.
- Создаёт самоподписанный TLS-сертификат, базу NLA SAM (`--stdin`, права `600`, без пароля в аргументах), включает `SystemUserEnabled=true` в `~/.config/krdpserverrc` (с бэкапом), при согласии добавляет пользователя в группу `input` для перехвата консоли и запускает `krdp-enhanced.service`.
- Проверяет совместимость ABI готового архива (`dist/BUNDLE_INFO.txt`), доставляет недостающие системные библиотеки (`freerdp3`, `kpipewire`, `qt6keychain`, `kf6*`, `ffmpeg`), проверяет `ldd` (0 потерянных `.so`), предлагает открыть порт в `ufw`/`firewalld` **только для домашних и VPN-подсетей** (`192.168.0.0/16`, `10.0.0.0/8`, `172.16.0.0/12`) и создаёт готовый файл **`VoyagerRDP.rdp`** (сразу со всеми мониторами, звуком и NLA).

Полезные флаги:
- `./install.sh --check` — только проверить систему (ничего не меняет).
- `./install.sh --lang ru` / `--lang en` — явно выбрать язык сообщений.
- `./install.sh --bundle ./dist` — установить из готовой папки с `krdpserver` + `libKRdp.so*`.
- `./install.sh --address 10.x.x.x --port 3391` — слушать только выбранный VPN/LAN-адрес и порт.
- `./install.sh --no-firewall` — не трогать правила фаервола (`ufw` / `firewalld`).
- `./uninstall.sh` (или `~/.local/bin/krdp-uninstall`) — аккуратно остановить и удалить VoyagerRDP.

> **Важно про безопасность:** никогда не открывайте порт RDP напрямую в публичный интернет. Используйте WireGuard, Tailscale или другой VPN (подробнее в [SECURITY.md](SECURITY.md)).

## Что добавлено относительно оригинального KDE KRdp

- **Низколатентный H.264 NVENC VBR + zero-copy `RGB0`** (автоматический откат на программный `x264`, если нет NVIDIA или задан `KRDP_DESKTOP_VIDEO=software`).
- **Честная геометрия двух мониторов** (`DesktopMap`): правильный порядок слева направо, аккуратное масштабирование при разном DPI и мгновенный повтор IDR при переподключении без чёрного экрана.
- **Кодек RFX Progressive (дифф тайлами 64×64)** с кумулятивными ACK и адаптивной обратной связью для мобильных и высоких задержек (Android Windows App).
- **Встроенная проверка NLA/CredSSP через `KRDP_SAM_FILE`** (`NtlmSamFile`) — работает со штатным `mstsc` и Android Windows App без `LD_PRELOAD`-костылей.
- **Виртуальный монитор для телефона/1-экранного клиента (`MS-RDPEDISP`)** с HiDPI (`KRDP_PHONE_SCALE=1.5`), узкой вертикальной панелью Plasma слева на телефоне, динамическим ресайзом и поворотом экрана.
- **2 виртуальных монитора по запросу клиента** (`KRDP_MULTI_VIRTUAL=1`): если 2-мониторный клиент подключается к 1-мониторному хосту (ноутбук/ВМ), создаются виртуальные экраны `KRDP-*` под геометрию клиента.
- **Режим «как на Windows RDP» (`KRDP_VIRTUAL_EXCLUSIVE=1`)** через `contrib/krdp-display-mode`: временно выключает физические экраны, подгоняет окна, сохраняет/восстанавливает `maximizeMode` и состояние панели Plasma (с аварийным восстановлением при старте/остановке службы).
- **Исправления ввода и курсора**: `FakeInput::authenticate()` при асинхронной активации, мультитач `RDPEI`, фикс залипания кнопок мыши и системный курсор Android (`SYSPTR_DEFAULT`).
- **Локальный перехват консоли (`KRDP_LOCAL_TAKEOVER=1`)**: при вводе с физической клавиатуры/мыши за столом экран блокируется (и включает физические мониторы из solo-режима); при локальной разблокировке активная RDP-сессия отключается с `ERRINFO_DISCONNECTED_BY_OTHER_CONNECTION` без повторной блокировки. Удалённая разблокировка сессию не сбрасывает.
- **Перенаправление звука (`RDPSND` + виртуальный `PipeWire`-приёмник)**: звук с ПК автоматически уходит на клиент (Windows / Android, `audiomode:i:0` включён по умолчанию) и не остаётся играть на колонках ПК. Работает по статическому каналу `rdpsnd` и динамическому `AUDIO_PLAYBACK_DVC` (`48 / 44.1 / 22.05 кГц`, 16-bit PCM). Меняется только временный `default.audio.sink` (постоянное устройство не трогается), активные потоки переносятся без поломки фильтров `filter-chain`, в паузах тишина не гоняет трафик, а при отключении или сбое звук сам возвращается на колонки. Переменные: `KRDP_AUDIO`, `KRDP_AUDIO_DVC`, `KRDP_AUDIO_REDIRECT_DEFAULT`, `KRDP_AUDIO_LATENCY_MS`, `KRDP_AUDIO_SILENCE_MS`.
- **Буфер обмена и раскладка**: двусторонний буфер (с защитой от переполнения на пустых данных) и переключение RU/EN через KDE D-Bus.
- **Исправление утечки TCP-сокетов**: явные `shutdown()` + `close()` на внешнем сокете `RdpConnection` при закрытии/ошибках, без залипших `ESTAB`/`CLOSE-WAIT`.

## Требования и ограничения

- **Только KDE Plasma 6 на Wayland** (используются KWin screencast, `FakeInput`, `kscreen-doctor`, KWin Scripting, `qdbus6`, `org.freedesktop.ScreenSaver`). GNOME/X11/wlroots не поддерживаются.
- Для сборки из исходников нужны **Qt >= 6.10.0**, **KF6 >= 6.22.0**, **FreeRDP >= 3.1**, `qt6keychain` и dev-библиотеки FFmpeg (`libavcodec`, `libavutil`, `libswscale`). Проверено на Kubuntu 26.04 LTS.
- Готовые бандлы `dist/` привязаны к ABI Qt/KF6/FFmpeg того дистрибутива, на котором собраны (например, Kubuntu/Ubuntu 26.04 `x86_64`).
- Для `KRDP_LOCAL_TAKEOVER=1` нужен доступ к чтению `/dev/input/event*` (после добавления в группу `input` один раз перезайдите в систему). Без него сервер напишет одно предупреждение и продолжит работать.
- На видеокартах без NVIDIA у `ffmpeg` должна быть поддержка кодировщика `libx264`.

## Частые проблемы

- **В Android Microsoft Windows App нажатия бьют в центр экрана:** свежее приложение стартует в режиме *Указатель мыши*. Откройте верхнюю панель меню и переключитесь на **Касание** (палец).
- **После установки `xrdp` проводник и окна открываются невидимо:** стандартный `/etc/xrdp/startwm.sh` вызывает `/etc/X11/Xsession.d/95dbus_update-activation-env`, который перезаписывает основную Wayland-сессию `systemd --user` на `DISPLAY=:10.0` и `XDG_SESSION_TYPE=x11`. Согласитесь на изоляцию `/etc/xrdp/startwm.sh` в `install.sh` (либо сделайте её вручную, чтобы `~/.xsession` запускался в отдельном `dbus-run-session`).
- **Перехват с клавиатуры ПК ещё не срабатывает:** один раз выйдите и войдите обратно после добавления пользователя в группу `input`. Если используете `keyd`/`kanata`, проверьте `KRDP_INPUT_IGNORE_DEVICES` в `~/.config/systemd/user/krdp-enhanced.service` (физические клавиатуры опрашиваются напрямую через `EVIOCGKEY`).
- **Всегда держите `krdpserver` и `libKRdp.so*` парой:** внутреннее представление кадра отличается от системного пакета дистрибутива. `install.sh` делает это автоматически.

## Пакеты и сборка релиза

- **Kubuntu / Ubuntu 26.04 (`.deb`, самый удобный вариант):** поставьте `voyagerrdp_6.6.4-1_amd64.deb` через `sudo apt install ./voyagerrdp_6.6.4-1_amd64.deb` (или двойным кликом), затем откройте **Настроить VoyagerRDP** в меню приложений (или запустите `krdp-enhanced-setup`). Собрать свой пакет: `./packaging/make-deb.sh ./build/bin`.
- **Arch Linux:** `makepkg -si` из `packaging/arch/` (сборка проверена в `archlinux:latest`, Qt 6.12 / KF 6.33 / `libavcodec 63`).
- **Fedora:** RPM-спека в `packaging/fedora/voyagerrdp.spec` (сборка `rpmbuild -bb` проверена в `fedora:43`, Qt 6.10.3 / KF 6.30 / `libavcodec 61`).
- **Портативный архив `.tar.gz`:** после сборки `KRdp` и `krdpserver`:

```bash
./packaging/make-bundle.sh ./build/bin
```

Скрипт соберёт проверенный бандл `dist/` (`krdpserver`, `libKRdp.so*`, `SHA256SUMS`) и архив `.tar.gz` с установщиком и готовыми бинарниками для публикации в GitHub Releases.

## Документация проекта

- [README.md](README.md) — таблица всех переменных окружения и описание на английском
- [CHANGELOG.md](CHANGELOG.md) — список изменений форка поверх KDE `krdp` 6.6.4
- [CONTRIBUTING.md](CONTRIBUTING.md) — сборка, тесты (`lab/loopback.sh`) и правила PR
- [SECURITY.md](SECURITY.md) — рекомендации по безопасности, VPN и отчётам об уязвимостях
- [UPSTREAM_README.md](UPSTREAM_README.md) — оригинальный README KDE `krdp`

## Лицензия

На базе KDE `krdp` 6.6.4. Лицензия: `LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL` (`src/DesktopEncoder.h` — `GPL-2.0-or-later`) — см. [LICENSE](LICENSE), [`LICENSES/`](LICENSES/) и SPDX-заголовки файлов.
