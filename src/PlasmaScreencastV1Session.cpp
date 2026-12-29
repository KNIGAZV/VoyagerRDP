// SPDX-FileCopyrightText: 2023 Aleix Pol Gonzalez <aleix.pol_gonzalez@mercedes-benz.com>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "PlasmaScreencastV1Session.h"
#include "UInputInjector.h"

#include <QClipboard>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusReply>
#include <QDateTime>
#include <QDir>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QMimeData>
#include <QMouseEvent>
#include <QProcess>
#include <QScreen>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QTimer>
#include <QWheelEvent>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <linux/input.h>
#include <memory>
#include <mutex>
#include <optional>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
std::atomic<int> s_liveSessions{0};
std::atomic<int> s_liveSoloSessions{0};
std::atomic<int> s_virtualSeq{0};
std::atomic<qint64> s_lastLocalUnlockMs{0};

qint64 localTakeoverCooldownMs()
{
    bool ok = false;
    const int secs = qEnvironmentVariableIntValue("KRDP_LOCAL_TAKEOVER_COOLDOWN_S", &ok);
    if (ok && secs >= 0 && secs <= 600) {
        return qint64(secs) * 1000;
    }
    return 30000;
}

bool singleClientVirtualEnabled()
{
    const QByteArray raw = qgetenv("KRDP_SINGLE_CLIENT_VIRTUAL").trimmed().toLower();
    return raw == "1" || raw == "true" || raw == "yes" || raw == "on";
}

QString resolveDisplayModeHelper()
{
    const QByteArray env = qgetenv("KRDP_DISPLAY_HELPER");
    if (!env.isEmpty()) {
        return QString::fromUtf8(env);
    }
    const QString inPath = QStandardPaths::findExecutable(QStringLiteral("krdp-display-mode"));
    if (!inPath.isEmpty()) {
        return inPath;
    }
    const QString localBin = QStandardPaths::writableLocation(QStandardPaths::HomeLocation)
                           + QStringLiteral("/.local/bin/krdp-display-mode");
    std::error_code ec;
    if (std::filesystem::exists(localBin.toStdString(), ec) && !ec) {
        return localBin;
    }
    return QString();
}

QStringList parseEnvList(const char *varName)
{
    const QString raw = QString::fromUtf8(qgetenv(varName));
    QStringList out;
    for (const QString &part : raw.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        const QString trimmed = part.trimmed();
        if (!trimmed.isEmpty()) {
            out.append(trimmed);
        }
    }
    return out;
}
}
#include <QWaylandClientExtensionTemplate>
#include <qpa/qplatformnativeinterface.h>

#include <KSystemClipboard>

#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <xkbcommon/xkbcommon.h>

#include "qwayland-fake-input.h"
#include "qwayland-wayland.h"
#include "screencasting_p.h"

#include "RdpConnection.h"
#include "VideoStream.h"
#include "krdp_logging.h"

namespace KRdp
{
static QImage wrapPipeWireFrameZeroCopy(const std::shared_ptr<PipeWireFrameData> &df)
{
    if (!df || !df->data || df->size.isEmpty() || df->stride <= 0) {
        return {};
    }
    if (qEnvironmentVariableIsSet("KRDP_COPY_PIPEWIRE")) {
        return df->toImage().copy();
    }
    QImage::Format fmt = QImage::Format_Invalid;
    switch (df->format) {
    case SPA_VIDEO_FORMAT_BGRA:
        fmt = QImage::Format_ARGB32_Premultiplied;
        break;
    case SPA_VIDEO_FORMAT_BGRx:
        fmt = QImage::Format_RGB32;
        break;
    case SPA_VIDEO_FORMAT_RGBA:
        fmt = QImage::Format_RGBA8888_Premultiplied;
        break;
    case SPA_VIDEO_FORMAT_RGBx:
        fmt = QImage::Format_RGBX8888;
        break;
    default:
        return df->toImage();
    }
    // Wrap PipeWire SHM buffer directly without libKPipeWire's 29 MB rgbSwapped_inplace() CPU pass.
    // Lifetime is pinned by VideoFrame::rawOwner until sendFrame() completes.
    return QImage(static_cast<const uchar *>(df->data), df->size.width(), df->size.height(), df->stride, fmt);
}

// Shared capture path for every PipeWire frame callback: zero-copy wrap, owner
// pinning, damage forwarding and capture timing. The returned frame keeps
// rawOwner alive until it has been delivered (sendFrame() completes).
static int screenRefreshRateHz(const QScreen *scr)
{
    if (!scr) {
        return 60;
    }
    const double hz = scr->refreshRate();
    if (hz < 30.0) {
        return 60;
    }
    return std::clamp(int(std::lround(hz)), 30, 240);
}

static int maxRefreshRateForOutputs(const QRect &workspace, bool krdpOnly)
{
    int best = 0;
    if (!qGuiApp) {
        return 60;
    }
    for (const auto *scr : qGuiApp->screens()) {
        if (!scr) {
            continue;
        }
        if (krdpOnly) {
            if (!scr->name().startsWith(QStringLiteral("Virtual-KRDP")) && !scr->name().contains(QStringLiteral("KRDP-"))) {
                continue;
            }
        } else if (!workspace.isEmpty() && !workspace.intersects(scr->geometry())) {
            continue;
        }
        best = std::max(best, screenRefreshRateHz(scr));
    }
    return best > 0 ? best : 60;
}

static std::optional<VideoFrame> buildVideoFrameFromPipeWire(const PipeWireFrame &frame)
{
    if (!frame.dataFrame) {
        return std::nullopt;
    }

    VideoFrame out{};
    const auto copyStarted = std::chrono::steady_clock::now();
    out.raw = wrapPipeWireFrameZeroCopy(frame.dataFrame);
    if (!qEnvironmentVariableIsSet("KRDP_COPY_PIPEWIRE")) {
        out.rawOwner = frame.dataFrame;
    }
    out.captureCopyMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - copyStarted).count();
    if (frame.damage.has_value()) {
        out.hasDamage = true;
        out.damage = *frame.damage;
    }
    if (out.raw.isNull()) {
        return std::nullopt;
    }
    return out;
}

class FakeInput : public QWaylandClientExtensionTemplate<FakeInput>, public QtWayland::org_kde_kwin_fake_input
{
public:
    FakeInput()
        : QWaylandClientExtensionTemplate<FakeInput>(4)
    {
        connect(this, &FakeInput::activeChanged, this, [this]() {
            if (isActive() && !m_authenticated) {
                m_authenticated = true;
                authenticate(QStringLiteral("org.kde.krdpserver"), QStringLiteral("Remote Desktop Input"));
                qCInfo(KRDP) << "FakeInput authenticated via activeChanged";
            }
        });
        initialize();
        if (isActive() && !m_authenticated) {
            m_authenticated = true;
            authenticate(QStringLiteral("org.kde.krdpserver"), QStringLiteral("Remote Desktop Input"));
            qCInfo(KRDP) << "FakeInput authenticated on init";
        } else if (!isActive()) {
            qCWarning(KRDP) << "FakeInput not yet active on init";
        }
    }
    bool m_authenticated = false;
};

namespace
{
struct XKBStateDeleter {
    void operator()(struct xkb_state *state) const
    {
        xkb_state_unref(state);
    }
};
struct XKBKeymapDeleter {
    void operator()(struct xkb_keymap *keymap) const
    {
        xkb_keymap_unref(keymap);
    }
};
struct XKBContextDeleter {
    void operator()(struct xkb_context *context) const
    {
        xkb_context_unref(context);
    }
};
using ScopedXKBState = std::unique_ptr<struct xkb_state, XKBStateDeleter>;
using ScopedXKBKeymap = std::unique_ptr<struct xkb_keymap, XKBKeymapDeleter>;
using ScopedXKBContext = std::unique_ptr<struct xkb_context, XKBContextDeleter>;
}
class Xkb : public QtWayland::wl_keyboard
{
public:
    struct Code {
        const uint32_t level;
        const uint32_t code;
        const uint32_t layout;
        const bool switchLayout;
    };
    std::optional<Code> keycodeFromKeysym(xkb_keysym_t keysym)
    {
        /* The offset between KEY_* numbering, and keycodes in the XKB evdev
         * dataset. */
        static const uint EVDEV_OFFSET = 8;
        if (!m_keymap || !m_state) {
            return {};
        }

        const auto activeLayout = xkb_state_serialize_layout(m_state.get(), XKB_STATE_LAYOUT_EFFECTIVE);
        const xkb_keycode_t minCode = xkb_keymap_min_keycode(m_keymap.get());
        const xkb_keycode_t maxCode = xkb_keymap_max_keycode(m_keymap.get());
        auto searchLayout = [&](xkb_layout_index_t layout, bool needsSwitch) -> std::optional<Code> {
            for (xkb_keycode_t keycode = minCode; keycode <= maxCode; keycode++) {
                uint levelCount = xkb_keymap_num_levels_for_key(m_keymap.get(), keycode, layout);
                for (uint currentLevel = 0; currentLevel < levelCount; currentLevel++) {
                    const xkb_keysym_t *syms;
                    uint num_syms = xkb_keymap_key_get_syms_by_level(m_keymap.get(), keycode, layout, currentLevel, &syms);
                    for (uint sym = 0; sym < num_syms; sym++) {
                        if (syms[sym] == keysym) {
                            return Code{currentLevel, keycode - EVDEV_OFFSET, layout, needsSwitch};
                        }
                    }
                }
                if (keycode == maxCode) {
                    break;
                }
            }
            return {};
        };

        if (auto found = searchLayout(activeLayout, false)) {
            return found;
        }
        const xkb_layout_index_t numLayouts = xkb_keymap_num_layouts(m_keymap.get());
        for (xkb_layout_index_t l = 0; l < numLayouts; ++l) {
            if (l == activeLayout) continue;
            if (auto found = searchLayout(l, true)) {
                return found;
            }
        }
        return {};
    }

    void setEffectiveLayout(uint32_t layout)
    {
        if (m_state) {
            xkb_state_update_mask(m_state.get(), 0, 0, 0, 0, 0, layout);
        }
    }

    static Xkb *self()
    {
        static Xkb self;
        return &self;
    }

private:
    Xkb()
    {
        m_ctx.reset(xkb_context_new(XKB_CONTEXT_NO_FLAGS));
        if (!m_ctx) {
            qCWarning(KRDP) << "Failed to create xkb context";
            return;
        }
        m_keymap.reset(xkb_keymap_new_from_names(m_ctx.get(), nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS));
        if (!m_keymap) {
            qCWarning(KRDP) << "Failed to create the keymap";
            return;
        }
        m_state.reset(xkb_state_new(m_keymap.get()));
        if (!m_state) {
            qCWarning(KRDP) << "Failed to create the xkb state";
            return;
        }

        if (!qGuiApp) {
            return;
        }
        QPlatformNativeInterface *nativeInterface = qGuiApp->platformNativeInterface();
        if (!nativeInterface) {
            return;
        }
        auto *seat = static_cast<wl_seat *>(nativeInterface->nativeResourceForIntegration("wl_seat"));
        if (!seat) {
            return;
        }
        struct ::wl_keyboard *kbd = wl_seat_get_keyboard(seat);
        if (!kbd) {
            return;
        }
        init(kbd);
    }

    void keyboard_keymap(uint32_t format, int32_t fd, uint32_t size) override
    {
        if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
            qCWarning(KRDP) << "unknown keymap format:" << format;
            close(fd);
            return;
        }

        char *map_str = static_cast<char *>(mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0));
        if (map_str == MAP_FAILED) {
            close(fd);
            return;
        }

        m_keymap.reset(xkb_keymap_new_from_string(m_ctx.get(), map_str, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS));
        munmap(map_str, size);
        close(fd);

        if (m_keymap)
            m_state.reset(xkb_state_new(m_keymap.get()));
        else
            m_state.reset(nullptr);
    }

    void keyboard_modifiers(uint32_t, uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked, uint32_t group) override
    {
        if (m_state) {
            xkb_state_update_mask(m_state.get(), mods_depressed, mods_latched, mods_locked, 0, 0, group);
        }
    }

    ScopedXKBContext m_ctx;
    ScopedXKBKeymap m_keymap;
    ScopedXKBState m_state;
};


class LocalTakeoverMonitor : public QObject
{
    Q_OBJECT
public:
    struct SessionEntry {
        const void *owner = nullptr;
        QPointer<RdpConnection> conn;
        bool *kickedFlag = nullptr;
    };

    static LocalTakeoverMonitor &instance()
    {
        static LocalTakeoverMonitor s;
        return s;
    }

    static bool enabled()
    {
        return qgetenv("KRDP_LOCAL_TAKEOVER") == "1";
    }

    void registerSession(const void *owner, RdpConnection *conn, bool *kickedFlag)
    {
        if (!enabled() || !conn) {
            return;
        }
        ensureInitialized();
        unregisterSession(owner);
        m_sessions.push_back(SessionEntry{owner, conn, kickedFlag});
        queryScreenLocked();
        scanInputDevices();
        if (!m_rescanTimer->isActive()) {
            m_rescanTimer->start();
        }
        if (m_keyPollTimer && !m_keyPollTimer->isActive()) {
            m_keyPollTimer->start();
        }
        qCInfo(KRDP) << "LocalTakeoverMonitor registered session; active=" << m_sessions.size()
                     << "devices=" << m_devices.size() << "locked=" << m_screenLocked;
    }

    void unregisterSession(const void *owner)
    {
        for (auto it = m_sessions.begin(); it != m_sessions.end();) {
            if (it->owner == owner || it->conn.isNull()) {
                it = m_sessions.erase(it);
            } else {
                ++it;
            }
        }
        if (m_sessions.empty()) {
            if (m_rescanTimer) {
                m_rescanTimer->stop();
            }
            if (m_keyPollTimer) {
                m_keyPollTimer->stop();
            }
            closeInputDevices();
        }
    }

    void noteRemoteInput(bool isKeyPress)
    {
        // Only key presses feed the unlock heuristic; pointer/touch activity is ignored.
        if (!enabled() || !isKeyPress) {
            return;
        }
        m_lastRemoteKeyMs = QDateTime::currentMSecsSinceEpoch();
    }

    // Activity ages are compared against fixed windows; a missing timestamp
    // maps to an age older than any window so the unlock heuristics behave
    // exactly as before.
    static constexpr qint64 kNoActivityAgeMs = 999999999LL;
    static constexpr qint64 kLocalUnlockWindowMs = 15000;
    static constexpr qint64 kRemoteKeyGraceMs = 2000;
    static constexpr qint64 kWakeLockGapLockedMs = 15000;
    static constexpr qint64 kWakeLockGapUnlockedMs = 2500;
    static constexpr qint64 kMouseTickResetMs = 400;
    static constexpr int kMouseWakeDistance = 12;
    static constexpr int kRescanIntervalMs = 10000;

    static qint64 activityAgeMs(qint64 now, qint64 stamp)
    {
        return stamp > 0 ? now - stamp : kNoActivityAgeMs;
    }

private Q_SLOTS:
    void onScreenSaverActiveChanged(bool active)
    {
        if (!enabled()) {
            return;
        }
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        m_screenLocked = active;
        if (active) {
            m_lastWakeLockMs = now;
            qCInfo(KRDP) << "LocalTakeoverMonitor: screen locked";
            return;
        }

        // Drop sessions whose RDP connection vanished while the screen was locked.
        for (auto it = m_sessions.begin(); it != m_sessions.end();) {
            if (it->conn.isNull()) {
                it = m_sessions.erase(it);
            } else {
                ++it;
            }
        }
        if (m_sessions.empty()) {
            return;
        }

        const qint64 physKeyAge = activityAgeMs(now, m_lastPhysicalKeyMs);
        const qint64 physAnyAge = activityAgeMs(now, m_lastPhysicalInputMs);
        const qint64 remoteKeyAge = activityAgeMs(now, m_lastRemoteKeyMs);

        const bool localUnlock = (physKeyAge <= kLocalUnlockWindowMs)
            || (physAnyAge <= kLocalUnlockWindowMs && remoteKeyAge > kRemoteKeyGraceMs);
        if (!localUnlock) {
            qCInfo(KRDP) << "LocalTakeoverMonitor: remote unlock detected (physKeyAgeMs=" << physKeyAge
                         << "physAnyAgeMs=" << physAnyAge << "remoteKeyAgeMs=" << remoteKeyAge << ") — keeping RDP session(s)";
            return;
        }

        qCInfo(KRDP) << "LocalTakeoverMonitor: local unlock detected (physKeyAgeMs=" << physKeyAge
                     << "physAnyAgeMs=" << physAnyAge << "remoteKeyAgeMs=" << remoteKeyAge
                     << ") — disconnecting" << m_sessions.size() << "RDP session(s)";
        s_lastLocalUnlockMs.store(now);
        m_lastPhysicalKeyMs = 0;
        m_lastPhysicalInputMs = 0;
        m_mouseAccum = 0;

        std::vector<QPointer<RdpConnection>> targets;
        targets.reserve(m_sessions.size());
        for (auto &entry : m_sessions) {
            if (entry.kickedFlag) {
                *entry.kickedFlag = true;
            }
            if (!entry.conn.isNull()) {
                targets.push_back(entry.conn);
            }
        }
        for (auto &conn : targets) {
            if (!conn.isNull()) {
                conn->close(RdpConnection::CloseReason::LocalTakeover);
            }
        }
    }

private:
    static constexpr int kKeyStateBytes = (KEY_MAX / 8) + 1;
    static constexpr int kKeyPollIntervalMs = 80;

    struct InputDev {
        dev_t rdev = 0;
        int fd = -1;
        QSocketNotifier *notifier = nullptr;
        bool isPhysicalKeyboard = false;
        std::array<unsigned char, kKeyStateBytes> prevKeys{};
    };

    LocalTakeoverMonitor() = default;
    ~LocalTakeoverMonitor() override
    {
        closeInputDevices();
    }

    void ensureInitialized()
    {
        if (m_initialized) {
            return;
        }
        m_initialized = true;
        QDBusConnection::sessionBus().connect(
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("/ScreenSaver"),
            QStringLiteral("org.freedesktop.ScreenSaver"),
            QStringLiteral("ActiveChanged"),
            this,
            SLOT(onScreenSaverActiveChanged(bool)));
        m_rescanTimer = new QTimer(this);
        m_rescanTimer->setInterval(kRescanIntervalMs);
        connect(m_rescanTimer, &QTimer::timeout, this, [this]() {
            if (!m_sessions.empty()) {
                scanInputDevices();
            }
        });
        m_keyPollTimer = new QTimer(this);
        m_keyPollTimer->setInterval(kKeyPollIntervalMs);
        connect(m_keyPollTimer, &QTimer::timeout, this, [this]() {
            if (!m_sessions.empty()) {
                pollPhysicalKeyboards();
            }
        });
    }

    void queryScreenLocked()
    {
        QDBusInterface iface(QStringLiteral("org.freedesktop.ScreenSaver"),
                             QStringLiteral("/ScreenSaver"),
                             QStringLiteral("org.freedesktop.ScreenSaver"),
                             QDBusConnection::sessionBus());
        if (iface.isValid()) {
            QDBusReply<bool> reply = iface.call(QStringLiteral("GetActive"));
            if (reply.isValid()) {
                m_screenLocked = reply.value();
            }
        }
    }

    static bool isRelevantDevice(const QString &evName, int fd)
    {
        char nameBuf[256]{};
        if (ioctl(fd, EVIOCGNAME(sizeof(nameBuf) - 1), nameBuf) < 0) {
            return false;
        }
        const QString devName = QString::fromUtf8(nameBuf);

        // Always ignore VoyagerRDP's own virtual uinput devices to prevent feedback loops.
        if (devName.startsWith(QStringLiteral("VoyagerRDP "))) {
            return false;
        }

        // Optional comma-separated lists via env for keyboard remappers (e.g. keyd/kanata) or virtual helpers.
        const QStringList allowVirtual = parseEnvList("KRDP_INPUT_ALLOW_VIRTUAL");
        const QStringList ignoreDevices = parseEnvList("KRDP_INPUT_IGNORE_DEVICES");

        for (const QString &pat : ignoreDevices) {
            if (devName.contains(pat, Qt::CaseInsensitive)) {
                return false;
            }
        }

        bool explicitlyAllowed = false;
        for (const QString &pat : allowVirtual) {
            if (devName.contains(pat, Qt::CaseInsensitive)) {
                explicitlyAllowed = true;
                break;
            }
        }

        if (!explicitlyAllowed) {
            if (devName.contains(QStringLiteral("Power Button"), Qt::CaseInsensitive) ||
                devName.contains(QStringLiteral("Sleep Button"), Qt::CaseInsensitive) ||
                devName.contains(QStringLiteral("Lid Switch"), Qt::CaseInsensitive) ||
                devName.contains(QStringLiteral("Video Bus"), Qt::CaseInsensitive)) {
                return false;
            }
            char physBuf[256]{};
            if (ioctl(fd, EVIOCGPHYS(sizeof(physBuf) - 1), physBuf) >= 0) {
                const QString phys = QString::fromUtf8(physBuf);
                if (phys == QStringLiteral("ALSA")) {
                    return false;
                }
            }
            std::error_code ec;
            const auto sysPath = std::filesystem::path("/sys/class/input") / evName.toStdString() / "device";
            const auto real = std::filesystem::canonical(sysPath, ec);
            if (ec || real.string().find("/devices/virtual/") != std::string::npos) {
                return false;
            }
        }

        unsigned long evBits = 0;
        if (ioctl(fd, EVIOCGBIT(0, sizeof(evBits)), &evBits) < 0) {
            return false;
        }
        const bool hasKey = (evBits & (1UL << EV_KEY)) != 0;
        const bool hasRel = (evBits & (1UL << EV_REL)) != 0;
        return hasKey || hasRel;
    }

    void scanInputDevices()
    {
        QDir dir(QStringLiteral("/dev/input"));
        const QStringList entries = dir.entryList(QStringList{QStringLiteral("event*")}, QDir::System);
        for (const QString &evName : entries) {
            const QString fullPath = dir.absoluteFilePath(evName);
            struct stat st{};
            if (stat(fullPath.toLocal8Bit().constData(), &st) != 0) {
                continue;
            }
            bool alreadyOpen = false;
            for (const auto &d : m_devices) {
                if (d.rdev == st.st_rdev) {
                    alreadyOpen = true;
                    break;
                }
            }
            if (alreadyOpen) {
                continue;
            }
            const int fd = open(fullPath.toLocal8Bit().constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) {
                if (errno == EACCES && !m_warnedPerm) {
                    m_warnedPerm = true;
                    qCWarning(KRDP) << "LocalTakeoverMonitor: no read permission on" << fullPath
                                    << "(add user to 'input' group or install a udev rule to enable local wake/unlock detection)";
                }
                continue;
            }
            if (!isRelevantDevice(evName, fd)) {
                close(fd);
                continue;
            }
            InputDev dev{};
            dev.rdev = st.st_rdev;
            dev.fd = fd;
            std::error_code ec;
            const auto sysPath = std::filesystem::path("/sys/class/input") / evName.toStdString() / "device";
            const auto real = std::filesystem::canonical(sysPath, ec);
            const bool isVirtual = ec || (real.string().find("/devices/virtual/") != std::string::npos);
            unsigned long evBits = 0;
            const bool hasEvKey = (ioctl(fd, EVIOCGBIT(0, sizeof(evBits)), &evBits) >= 0) && ((evBits & (1UL << EV_KEY)) != 0);
            if (!isVirtual && hasEvKey) {
                dev.isPhysicalKeyboard = true;
                if (ioctl(fd, EVIOCGKEY(dev.prevKeys.size()), dev.prevKeys.data()) < 0) {
                    dev.isPhysicalKeyboard = false;
                }
            }
            auto *notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
            connect(notifier, &QSocketNotifier::activated, this, [this, fd]() {
                const bool stillTracked = std::any_of(m_devices.cbegin(), m_devices.cend(), [fd](const InputDev &d) {
                    return d.fd == fd;
                });
                if (stillTracked) {
                    onInputReadable(fd);
                }
            });
            dev.notifier = notifier;
            m_devices.push_back(std::move(dev));
        }
    }

    void closeInputDevices()
    {
        for (auto &d : m_devices) {
            if (d.notifier) {
                d.notifier->setEnabled(false);
                delete d.notifier;
                d.notifier = nullptr;
            }
            if (d.fd >= 0) {
                close(d.fd);
                d.fd = -1;
            }
        }
        m_devices.clear();
        m_mouseAccum = 0;
    }

    void removeDeviceByFd(int fd)
    {
        for (auto it = m_devices.begin(); it != m_devices.end(); ++it) {
            if (it->fd == fd) {
                if (it->notifier) {
                    it->notifier->setEnabled(false);
                    it->notifier->deleteLater();
                    it->notifier = nullptr;
                }
                close(it->fd);
                it->fd = -1;
                m_devices.erase(it);
                break;
            }
        }
    }

    void onInputReadable(int fd)
    {
        struct input_event evs[32];
        bool triggerWakeLock = false;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();

        for (;;) {
            const ssize_t n = read(fd, evs, sizeof(evs));
            if (n < 0) {
                if (errno == EAGAIN || errno == EINTR) {
                    break;
                }
                removeDeviceByFd(fd);
                break;
            }
            if (n == 0) {
                removeDeviceByFd(fd);
                break;
            }
            const size_t count = static_cast<size_t>(n) / sizeof(struct input_event);
            for (size_t i = 0; i < count; ++i) {
                const auto &ev = evs[i];
                if (ev.type == EV_KEY && ev.value == 1) {
                    m_lastPhysicalInputMs = now;
                    const bool isNonKeyboardBtn = (ev.code >= BTN_MISC);
                    if (!isNonKeyboardBtn) {
                        m_lastPhysicalKeyMs = now;
                    }
                    triggerWakeLock = true;
                } else if (ev.type == EV_REL && ev.value != 0) {
                    if (ev.code == REL_WHEEL || ev.code == REL_HWHEEL) {
                        m_lastPhysicalInputMs = now;
                        triggerWakeLock = true;
                    } else if (ev.code == REL_X || ev.code == REL_Y) {
                        if (now - m_lastMouseTickMs > kMouseTickResetMs) {
                            m_mouseAccum = 0;
                        }
                        m_lastMouseTickMs = now;
                        m_mouseAccum += std::abs(int(ev.value));
                        if (m_mouseAccum >= kMouseWakeDistance) {
                            m_mouseAccum = 0;
                            m_lastPhysicalInputMs = now;
                            triggerWakeLock = true;
                        }
                    }
                }
            }
        }

        if (triggerWakeLock) {
            maybeTriggerWakeLock(now);
        }
    }

    void pollPhysicalKeyboards()
    {
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        bool pressed = false;
        for (size_t idx = 0; idx < m_devices.size();) {
            auto &d = m_devices[idx];
            if (!d.isPhysicalKeyboard || d.fd < 0) {
                ++idx;
                continue;
            }
            std::array<unsigned char, kKeyStateBytes> cur{};
            if (ioctl(d.fd, EVIOCGKEY(cur.size()), cur.data()) < 0) {
                if (errno == EAGAIN || errno == EINTR) {
                    ++idx;
                    continue;
                }
                removeDeviceByFd(d.fd);
                continue;
            }
            for (int b = 0; b < kKeyStateBytes; ++b) {
                const unsigned char rising = static_cast<unsigned char>(cur[b] & ~d.prevKeys[b]);
                if (!rising) {
                    continue;
                }
                for (int bit = 0; bit < 8; ++bit) {
                    if (!(rising & (1U << bit))) {
                        continue;
                    }
                    const int code = b * 8 + bit;
                    if (code >= BTN_MISC) {
                        continue;
                    }
                    m_lastPhysicalInputMs = now;
                    m_lastPhysicalKeyMs = now;
                    pressed = true;
                }
            }
            d.prevKeys = cur;
            ++idx;
        }
        if (pressed) {
            maybeTriggerWakeLock(now);
        }
    }

    void maybeTriggerWakeLock(qint64 now)
    {
        if (m_sessions.empty()) {
            return;
        }
        const qint64 minGap = m_screenLocked ? kWakeLockGapLockedMs : kWakeLockGapUnlockedMs;
        if (now - m_lastWakeLockMs < minGap) {
            return;
        }
        m_lastWakeLockMs = now;
        const bool isSolo = s_liveSoloSessions.load() > 0;
        if (!isSolo && m_screenLocked) {
            return;
        }
        const QStringList args = isSolo ? QStringList{QStringLiteral("wake-lock")} : QStringList{QStringLiteral("lock")};
        const QString helper = resolveDisplayModeHelper();
        if (helper.isEmpty()) {
            if (!m_warnedMissingHelper) {
                m_warnedMissingHelper = true;
                qCWarning(KRDP) << "LocalTakeoverMonitor: krdp-display-mode not found in PATH or ~/.local/bin (set KRDP_DISPLAY_HELPER)";
            }
            return;
        }
        if (qgetenv("KRDP_LOCAL_TAKEOVER_DRYRUN") == "1") {
            qCInfo(KRDP) << "LocalTakeoverMonitor DRYRUN trigger helper=" << helper << "args=" << args;
            return;
        }
        qCInfo(KRDP) << "LocalTakeoverMonitor: local console activity detected — invoking" << args;
        QProcess::startDetached(helper, args);
    }

    bool m_initialized = false;
    bool m_screenLocked = false;
    bool m_warnedPerm = false;
    bool m_warnedMissingHelper = false;
    QTimer *m_rescanTimer = nullptr;
    QTimer *m_keyPollTimer = nullptr;
    std::vector<InputDev> m_devices;
    std::vector<SessionEntry> m_sessions;
    qint64 m_lastWakeLockMs = 0;
    qint64 m_lastPhysicalInputMs = 0;
    qint64 m_lastPhysicalKeyMs = 0;
    qint64 m_lastRemoteKeyMs = 0;
    qint64 m_lastMouseTickMs = 0;
    int m_mouseAccum = 0;
};

class KRDP_NO_EXPORT PlasmaScreencastV1Session::Private
{
public:
    Screencasting m_screencasting;
    QPointer<ScreencastingStream> request;
    QPointer<ScreencastingStream> pendingRequest;
    QList<QRect> screens;
    QRect workspace;
    QPoint origin;
    bool loggedFirstRawFrame = false;
    bool loggedFirstInput = false;
    bool sessionDeliveredFrames = false;
    QSize lastClientReqSize;
    bool ignoreNextClipboardChange = false;
    QString lastSentClipboardText;
    std::unique_ptr<FakeInput> remoteInterface;
    UInputInjector uinput;

    bool dynamicVirtualMode = false;
    bool virtualExclusive = false;
    bool soloApplied = false;
    bool kickedByLocalUnlock = false;
    bool kickedByNewSession = false;
    QString activeVirtualName;
    QList<QPointer<ScreencastingStream>> multiVirtualStreams;
    QStringList multiVirtualNames;
    int multiPendingCreate = 0;
    QSize activeVirtualLogical;
    qreal activeVirtualDpr = 1.0;
    uint32_t clientOsMajor = 0;
    QPointer<VideoStream> videoStream;
    QPointer<RdpConnection> rdpConn;
    QTimer *resizeDebounce = nullptr;
    QSize pendingResizePhys;
    uint32_t pendingDesktopScale = 0;
    uint32_t pendingDeviceScale = 0;
    qint64 sessionStartMs = 0;
    qint64 lastEnabledAtMs = 0;
    qint64 lastRemoteAnyInputMs = 0;
    qint64 lastMultiRawFrameMs = 0;
    qint64 lastRecoveryMs = 0;
    int recoveryStage = 0;
    bool closing = false;
    bool recreatingStream = false;
    std::function<void()> recreateMultiWorkspaceStream;

    static std::pair<QSize, qreal> computeVirtualParams(uint32_t rawW, uint32_t rawH,
                                                        uint32_t desktopScale, uint32_t deviceScale,
                                                        uint32_t osMajor)
    {
        int physW = std::clamp<int>(rawW ? int(rawW) : 1280, 360, 4096);
        int physH = std::clamp<int>(rawH ? int(rawH) : 720, 360, 4096);
        physW &= ~1;
        physH &= ~1;

        const bool isPhoneLike = (osMajor == OSMAJORTYPE_ANDROID) || (physH > physW && physW <= 1440);
        if (isPhoneLike) {
            // Optional HiDPI phone rendering: KRDP_PHONE_TARGET_WIDTH sets logical short side (default 704 px, >=600)
            // and KRDP_PHONE_SCALE sets KWin DPR (default 1.0; e.g. 1.5 renders 900x1904 @ 1.5 = sharp 600x1269 logical!).
            int targetLogicalShort = 704;
            const QByteArray envW = qgetenv("KRDP_PHONE_TARGET_WIDTH");
            if (!envW.isEmpty()) {
                bool ok = false;
                const int v = envW.toInt(&ok);
                if (ok && v >= 560 && v <= 1280) targetLogicalShort = v;
            }
            qreal phoneDpr = 1.0;
            const QByteArray envS = qgetenv("KRDP_PHONE_SCALE");
            if (!envS.isEmpty()) {
                bool ok = false;
                const qreal s = envS.toDouble(&ok);
                if (ok && s >= 1.0 && s <= 3.0) phoneDpr = s;
            }
            const int targetPhysShort = int(std::lround(targetLogicalShort * phoneDpr));
            const int shortSide = std::min(physW, physH);
            if (shortSide > targetPhysShort) {
                const double ratio = double(targetPhysShort) / double(shortSide);
                int outW = std::max(560, int(std::lround(physW * ratio))) & ~1;
                int outH = std::max(560, int(std::lround(physH * ratio))) & ~1;
                return {QSize(outW, outH), phoneDpr};
            }
            return {QSize(physW, physH), phoneDpr};
        }

        qreal dpr = 1.0;
        if (desktopScale > 100 && desktopScale <= 500) {
            dpr = desktopScale / 100.0;
        } else if (deviceScale > 100 && deviceScale <= 500) {
            dpr = deviceScale / 100.0;
        }
        while (dpr > 1.0 && (physW / dpr < 800.0 || physH / dpr < 600.0)) {
            dpr = std::max(1.0, dpr - 0.25);
        }
        return {QSize(physW, physH), dpr};
    }

    static bool isKrdpScreen(const QScreen *screen)
    {
        return screen && screen->name().contains(QStringLiteral("KRDP"), Qt::CaseInsensitive);
    }

    static bool matchesVirtualName(const QString &screenName, const QString &targetName)
    {
        if (screenName.isEmpty() || targetName.isEmpty()) {
            return false;
        }
        if (screenName.compare(targetName, Qt::CaseInsensitive) == 0) {
            return true;
        }
        int pos = 0;
        while ((pos = screenName.indexOf(targetName, pos, Qt::CaseInsensitive)) >= 0) {
            const bool startOk = (pos == 0) || !screenName[pos - 1].isLetterOrNumber();
            const int end = pos + targetName.size();
            const bool endOk = (end == screenName.size()) || !screenName[end].isLetterOrNumber();
            if (startOk && endOk) {
                return true;
            }
            pos += 1;
        }
        return false;
    }

    QScreen *findVirtualScreen(const QString &preferredName = QString()) const
    {
        const auto all = qGuiApp->screens();
        if (all.isEmpty()) return nullptr;
        const QString &target = preferredName.isEmpty() ? activeVirtualName : preferredName;
        if (!target.isEmpty()) {
            for (auto *s : all) {
                if (matchesVirtualName(s->name(), target)) {
                    return s;
                }
            }
        }
        // Match KRdp virtual outputs by name so VM displays like QEMU "Virtual-1" are never mistaken for ours.
        for (auto *s : all) {
            if (isKrdpScreen(s)) {
                return s;
            }
        }
        return nullptr;
    }

    static int runDisplayHelper(const QStringList &args, int timeoutMs = 6000)
    {
        const QString helper = resolveDisplayModeHelper();
        if (helper.isEmpty()) {
            static std::atomic<bool> s_warnedMissing{false};
            if (!s_warnedMissing.exchange(true)) {
                qCWarning(KRDP) << "krdp-display-mode helper not found in PATH or ~/.local/bin (set KRDP_DISPLAY_HELPER); skipping" << args;
            }
            return -1;
        }
        QProcess proc;
        proc.start(helper, args);
        if (!proc.waitForFinished(timeoutMs)) {
            qCWarning(KRDP) << "Display helper timeout:" << helper << args;
            proc.kill();
            proc.waitForFinished(1000);
            return -1;
        }
        const QString out = QString::fromUtf8(proc.readAllStandardOutput()).trimmed();
        const QString err = QString::fromUtf8(proc.readAllStandardError()).trimmed();
        if (proc.exitCode() != 0) {
            qCWarning(KRDP) << "Display helper failed:" << args << "rc=" << proc.exitCode() << err << out;
        } else {
            qCInfo(KRDP) << "Display helper OK:" << args << out;
        }
        return proc.exitCode();
    }
};


static std::mutex s_inhibitMutex;
static uint32_t s_inhibitCookie = 0;

static void acquirePowerInhibit()
{
    if (qgetenv("KRDP_INHIBIT_IDLE") == "0") {
        return;
    }
    std::lock_guard lock(s_inhibitMutex);
    if (s_inhibitCookie != 0) {
        return;
    }
    QDBusInterface iface(QStringLiteral("org.freedesktop.PowerManagement.Inhibit"),
                         QStringLiteral("/org/freedesktop/PowerManagement/Inhibit"),
                         QStringLiteral("org.freedesktop.PowerManagement.Inhibit"),
                         QDBusConnection::sessionBus());
    if (!iface.isValid()) {
        return;
    }
    QDBusReply<uint32_t> reply = iface.call(QStringLiteral("Inhibit"),
                                            QStringLiteral("VoyagerRDP"),
                                            QStringLiteral("Active remote desktop session"));
    if (reply.isValid() && reply.value() != 0) {
        s_inhibitCookie = reply.value();
        qCInfo(KRDP) << "PowerManagement idle/dimming inhibited cookie=" << s_inhibitCookie;
    }
}

static void releasePowerInhibit()
{
    std::lock_guard lock(s_inhibitMutex);
    if (s_inhibitCookie == 0) {
        return;
    }
    const uint32_t cookie = s_inhibitCookie;
    s_inhibitCookie = 0;
    QDBusInterface iface(QStringLiteral("org.freedesktop.PowerManagement.Inhibit"),
                         QStringLiteral("/org/freedesktop/PowerManagement/Inhibit"),
                         QStringLiteral("org.freedesktop.PowerManagement.Inhibit"),
                         QDBusConnection::sessionBus());
    if (iface.isValid()) {
        iface.call(QStringLiteral("UnInhibit"), cookie);
        qCInfo(KRDP) << "PowerManagement idle/dimming inhibit released cookie=" << cookie;
    }
}

static void lockScreenViaDBus()
{
    QDBusInterface ss(QStringLiteral("org.freedesktop.ScreenSaver"),
                      QStringLiteral("/ScreenSaver"),
                      QStringLiteral("org.freedesktop.ScreenSaver"),
                      QDBusConnection::sessionBus());
    if (ss.isValid()) {
        ss.call(QStringLiteral("Lock"));
    }
}

static QList<QPointer<ScreencastingStream>> s_handoffStreams;
static QPointer<QTimer> s_handoffRestoreTimer;
static bool s_handoffQuitConnected = false;

static void handoffVirtualStream(ScreencastingStream *stream)
{
    if (!stream) {
        return;
    }
    QObject::disconnect(stream, nullptr, nullptr, nullptr);
    stream->setParent(nullptr);
    s_handoffStreams.append(stream);
}

static void scheduleHandoffStreamCleanup(int delayMs = 400)
{
    if (s_handoffRestoreTimer) {
        s_handoffRestoreTimer->stop();
    }
    if (s_handoffStreams.isEmpty()) {
        return;
    }
    const auto toDelete = s_handoffStreams;
    s_handoffStreams.clear();
    for (const auto &s : toDelete) {
        if (s) {
            if (delayMs <= 0) {
                delete s.data();
            } else {
                QTimer::singleShot(delayMs, s.data(), &QObject::deleteLater);
            }
        }
    }
}

static void armHandoffRestoreFailsafe()
{
    if (!qGuiApp || QCoreApplication::closingDown()) {
        return;
    }
    if (!s_handoffQuitConnected) {
        s_handoffQuitConnected = true;
        QObject::connect(qGuiApp, &QCoreApplication::aboutToQuit, qGuiApp, []() {
            if (s_handoffRestoreTimer) {
                s_handoffRestoreTimer->stop();
            }
            const auto toDelete = s_handoffStreams;
            s_handoffStreams.clear();
            for (const auto &s : toDelete) {
                if (s) {
                    delete s.data();
                }
            }
        });
    }
    if (!s_handoffRestoreTimer) {
        s_handoffRestoreTimer = new QTimer(qGuiApp);
        s_handoffRestoreTimer->setSingleShot(true);
        QObject::connect(s_handoffRestoreTimer, &QTimer::timeout, qGuiApp, []() {
            if (QCoreApplication::closingDown()) {
                return;
            }
            if (s_liveSoloSessions.load() == 0) {
                const QString helper = resolveDisplayModeHelper();
                const bool lockOnDisconnect = (qgetenv("KRDP_LOCK_ON_DISCONNECT") == "1");
                if (!helper.isEmpty()) {
                    qCWarning(KRDP) << "Session handoff timed out without replacement virtual monitor; restoring physical displays";
                    QStringList args{QStringLiteral("restore")};
                    if (lockOnDisconnect) {
                        args.append(QStringLiteral("--lock"));
                    }
                    QProcess proc;
                    proc.start(helper, args);
                    proc.waitForFinished(20000);
                    if (lockOnDisconnect && (proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0)) {
                        lockScreenViaDBus();
                    }
                } else if (lockOnDisconnect) {
                    lockScreenViaDBus();
                }
            }
            scheduleHandoffStreamCleanup(0);
        });
    }
    s_handoffRestoreTimer->start(4000);
}

PlasmaScreencastV1Session::PlasmaScreencastV1Session()
    : AbstractSession()
    , d(std::make_unique<Private>())
{
    if (s_liveSessions.fetch_add(1) == 0) {
        acquirePowerInhibit();
    }
    d->remoteInterface = std::make_unique<FakeInput>();
    d->uinput.initialize();
    connect(KSystemClipboard::instance(), &KSystemClipboard::changed, this, [this](QClipboard::Mode mode) {
        if (mode != QClipboard::Clipboard) {
            return;
        }
        auto data = KSystemClipboard::instance()->mimeData(mode);
        if (d->ignoreNextClipboardChange) {
            d->ignoreNextClipboardChange = false;
            const QString lastText = std::move(d->lastSentClipboardText);
            d->lastSentClipboardText.clear();
            if (!data || data->text() == lastText) {
                return;
            }
        }
        if (!data || !data->hasText()) {
            return;
        }
        // RDP Clipboard only supports CF_UNICODETEXT; reading unrelated MIME types
        // (such as image/* from Wayland screenshot tools) synchronously blocks the
        // Qt main thread on DataControlOffer pipe timeouts.
        QMimeData newData;
        newData.setText(data->text());
        Q_EMIT clipboardDataChanged(&newData);
    });
}

PlasmaScreencastV1Session::~PlasmaScreencastV1Session()
{
    d->closing = true;
    LocalTakeoverMonitor::instance().unregisterSession(this);
    if (d->resizeDebounce) {
        d->resizeDebounce->stop();
    }
    if (d->uinput.isActive()) {
        d->uinput.close();
    }
    if (d->remoteInterface && d->remoteInterface->isActive()) {
        for (auto keycode : {KEY_LEFTCTRL, KEY_RIGHTCTRL, KEY_LEFTSHIFT, KEY_RIGHTSHIFT, KEY_LEFTALT, KEY_RIGHTALT, KEY_LEFTMETA, KEY_RIGHTMETA}) {
            d->remoteInterface->keyboard_key(keycode, 0);
        }
    }
    d->remoteInterface.reset();
    const int remainingSessions = std::max(0, s_liveSessions.fetch_sub(1) - 1);
    const bool recentLocalUnlock = (QDateTime::currentMSecsSinceEpoch() - s_lastLocalUnlockMs.load()) < 5000;
    const bool lockOnDisconnect = (qgetenv("KRDP_LOCK_ON_DISCONNECT") == "1") && d->sessionDeliveredFrames && (remainingSessions == 0) && !d->kickedByLocalUnlock && !d->kickedByNewSession && !recentLocalUnlock;
    if (d->soloApplied) {
        d->soloApplied = false;
        const int remainingSolo = std::max(0, s_liveSoloSessions.fetch_sub(1) - 1);
        if (d->kickedByNewSession) {
            qCInfo(KRDP) << "Skipping display restore on disconnect: replaced by a new client login";
            armHandoffRestoreFailsafe();
        } else if (remainingSolo == 0) {
            // Lock (if requested) and restore physical monitors (waiting until KWin brings them online)
            // BEFORE destroying the virtual output so Wayland/Electron apps never hit 0 outputs!
            QStringList args{QStringLiteral("restore")};
            if (lockOnDisconnect) args.append(QStringLiteral("--lock"));
            const int rc = d->runDisplayHelper(args, 20000);
            if (lockOnDisconnect && rc != 0) {
                lockScreenViaDBus();
            }
        } else {
            qCInfo(KRDP) << "Skipping display restore on disconnect: another solo session is already active";
        }
    } else if (lockOnDisconnect) {
        if (d->runDisplayHelper({QStringLiteral("lock")}, 5000) != 0) {
            lockScreenViaDBus();
        }
    }
    if (remainingSessions == 0) {
        releasePowerInhibit();
    }
    resetRawStream();
    if (d->pendingRequest) {
        delete d->pendingRequest.data();
        d->pendingRequest = nullptr;
    }
    if (d->kickedByNewSession && (d->request || !d->multiVirtualStreams.isEmpty())) {
        if (d->request) {
            handoffVirtualStream(d->request.data());
            d->request = nullptr;
        }
        for (const auto &vs : d->multiVirtualStreams) {
            if (vs) {
                handoffVirtualStream(vs.data());
            }
        }
        d->multiVirtualStreams.clear();
        armHandoffRestoreFailsafe();
    } else {
        if (d->request) {
            delete d->request.data();
            d->request = nullptr;
        }
        for (const auto &vs : d->multiVirtualStreams) {
            if (vs) {
                delete vs.data();
            }
        }
        d->multiVirtualStreams.clear();
    }
    qCDebug(KRDP) << "Closing Plasma Remote Session";
}

void PlasmaScreencastV1Session::start()
{
    auto *vs = qobject_cast<VideoStream *>(primaryRequester());
    d->videoStream = vs;
    d->rdpConn = vs ? vs->connection() : nullptr;
    d->sessionStartMs = QDateTime::currentMSecsSinceEpoch();
    if (LocalTakeoverMonitor::enabled()) {
        const qint64 lastUnlock = s_lastLocalUnlockMs.load();
        const qint64 cooldownMs = localTakeoverCooldownMs();
        const qint64 ageMs = lastUnlock > 0 ? (d->sessionStartMs - lastUnlock) : -1;
        if (lastUnlock > 0 && cooldownMs > 0 && ageMs >= 0 && ageMs < cooldownMs) {
            qCInfo(KRDP) << "LocalTakeoverMonitor: rejecting reconnect during post-unlock cooldown (ageMs="
                         << ageMs << "cooldownMs=" << cooldownMs << ")";
            if (d->rdpConn) {
                d->rdpConn->close(RdpConnection::CloseReason::LocalTakeover);
            } else {
                Q_EMIT error();
            }
            return;
        }
    }
    if (d->videoStream) {
        connect(d->videoStream, &VideoStream::enabledChanged, this, [this]() {
            if (d->videoStream && d->videoStream->enabled()) {
                d->lastEnabledAtMs = QDateTime::currentMSecsSinceEpoch();
            }
        });
        connect(d->videoStream, &VideoStream::frameStarvation, this, [this]() {
            if (!streamingEnabled() || !d->request || d->multiVirtualNames.isEmpty() || !d->recreateMultiWorkspaceStream) {
                return;
            }
            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            const bool recentStart = (nowMs - d->sessionStartMs) < 25000;
            const bool recentWake = (d->lastEnabledAtMs > 0) && ((nowMs - d->lastEnabledAtMs) < 20000);
            const bool inputAfterFrame = (d->lastRemoteAnyInputMs > d->lastMultiRawFrameMs) && ((nowMs - d->lastRemoteAnyInputMs) < 15000);
            if (!recentStart && !recentWake && !inputAfterFrame) {
                return;
            }
            auto *raw = rawStream();
            if (d->recoveryStage == 0 && raw) {
                if (d->lastRecoveryMs > 0 && (nowMs - d->lastRecoveryMs) < 5000) {
                    return;
                }
                d->lastRecoveryMs = nowMs;
                if (raw->state() == PW_STREAM_STATE_PAUSED) {
                    d->recoveryStage = 2;
                    qCWarning(KRDP) << "KRDP_PIPEWIRE_RECOVER reason=starvation_paused state=" << int(raw->state())
                                    << "sinceLastFrameMs=" << (d->lastMultiRawFrameMs > 0 ? (nowMs - d->lastMultiRawFrameMs) : -1);
                    d->recreateMultiWorkspaceStream();
                } else {
                    d->recoveryStage = 1;
                    qCWarning(KRDP) << "KRDP_PIPEWIRE_RECOVER stage=toggle_active state=" << int(raw->state())
                                    << "sinceLastFrameMs=" << (d->lastMultiRawFrameMs > 0 ? (nowMs - d->lastMultiRawFrameMs) : -1)
                                    << "recentStart=" << recentStart << "recentWake=" << recentWake << "inputAfterFrame=" << inputAfterFrame;
                    raw->setActive(false);
                    raw->setActive(true);
                }
            } else if (d->recoveryStage == 1) {
                if ((nowMs - d->lastRecoveryMs) < 2000) {
                    return;
                }
                d->recoveryStage = 2;
                d->lastRecoveryMs = nowMs;
                qCWarning(KRDP) << "KRDP_PIPEWIRE_RECOVER stage=recreate_workspace_stream"
                                << "state=" << (raw ? int(raw->state()) : -1)
                                << "sinceLastFrameMs=" << (d->lastMultiRawFrameMs > 0 ? (nowMs - d->lastMultiRawFrameMs) : -1);
                d->recreateMultiWorkspaceStream();
            } else if ((nowMs - d->lastRecoveryMs) >= 10000) {
                d->recoveryStage = 0;
            }
        });
    }
    if (d->rdpConn) {
        LocalTakeoverMonitor::instance().registerSession(this, d->rdpConn, &d->kickedByLocalUnlock);
        connect(d->rdpConn, &RdpConnection::replacedByNewConnection, this, [this]() {
            d->kickedByNewSession = true;
        });
        connect(d->rdpConn, &RdpConnection::touchEvent, this, [this](uint32_t contactId, int action, const QPointF &pos) {
            if (!streamingEnabled() || !d->remoteInterface || !d->remoteInterface->isActive()) return;
            if (action == 0) {
                LocalTakeoverMonitor::instance().noteRemoteInput(false);
            }
            if (action == 4) {
                d->remoteInterface->touch_frame();
                return;
            }
            if (action == 3) {
                d->remoteInterface->touch_cancel();
                return;
            }
            if (action == 2) {
                d->remoteInterface->touch_up(contactId);
                return;
            }
            if (size().isEmpty() || logicalSize().isEmpty()) return;
            const double x = std::clamp(pos.x() * logicalSize().width() / size().width(), 0., double(logicalSize().width() - 1));
            const double y = std::clamp(pos.y() * logicalSize().height() / size().height(), 0., double(logicalSize().height() - 1));
            if (!d->loggedFirstInput) {
                d->loggedFirstInput = true;
                qCInfo(KRDP) << "First RDPEI touch action=" << action << "raw=" << pos << "mapped=" << QPointF(d->origin.x() + x, d->origin.y() + y)
                             << "size=" << size() << "logical=" << logicalSize() << "origin=" << d->origin;
            }
            if (action == 0) {
                d->remoteInterface->touch_down(contactId, wl_fixed_from_double(d->origin.x() + x), wl_fixed_from_double(d->origin.y() + y));
            } else if (action == 1) {
                d->remoteInterface->touch_motion(contactId, wl_fixed_from_double(d->origin.x() + x), wl_fixed_from_double(d->origin.y() + y));
            }
        });
    }

    auto startVirtualStream = [this](const QSize &logicalSize, qreal dpr, bool isResize) {
        const QString vmName = QStringLiteral("KRDP-%1").arg(s_virtualSeq.fetch_add(1) + 1);
        qCInfo(KRDP) << (isResize ? "Resizing" : "Creating") << "virtual monitor" << vmName
                     << "logical=" << logicalSize << "dpr=" << dpr;
        QPointer<ScreencastingStream> newReq = d->m_screencasting.createVirtualMonitorStream(vmName, logicalSize, dpr, Screencasting::Metadata);
        if (!newReq) {
            qCWarning(KRDP) << "createVirtualMonitorStream returned null";
            if (!isResize) Q_EMIT error();
            return;
        }
        if (d->pendingRequest && d->pendingRequest != d->request) {
            QObject::disconnect(d->pendingRequest.data(), nullptr, this, nullptr);
            d->pendingRequest->deleteLater();
        }
        d->pendingRequest = newReq;

        connect(newReq.data(), &ScreencastingStream::failed, this, [this, isResize, newReq](const QString &msg) {
            qCWarning(KRDP) << "Virtual monitor stream failed:" << msg;
            if (d->pendingRequest == newReq) {
                d->pendingRequest = nullptr;
            }
            if (newReq && d->request != newReq) {
                newReq->deleteLater();
            }
            if (!isResize && !d->request) {
                Q_EMIT error();
            }
        });

        connect(newReq.data(), &ScreencastingStream::created, this, [this, vmName, logicalSize, dpr, isResize, newReq](uint nodeId) {
            if (!newReq || d->pendingRequest != newReq) {
                if (newReq) {
                    newReq->deleteLater();
                }
                return;
            }
            qCInfo(KRDP) << "Virtual monitor stream created:" << vmName << "nodeId=" << nodeId << "reqSize=" << newReq->size();
            d->loggedFirstRawFrame = false;
            setLogicalSize(logicalSize);
            if (auto *vscr = d->findVirtualScreen(vmName)) {
                d->origin = vscr->geometry().topLeft();
                setLogicalSize(vscr->geometry().size());
            } else {
                d->origin = QPoint(0, 0);
            }

            resetRawStream();
            auto *raw = rawStream();
            connect(raw, &PipeWireSourceStream::frameReceived, this, [this, vmName](const PipeWireFrame &frame) {
                if (frame.cursor) {
                    Q_EMIT cursorUpdate(*frame.cursor);
                }
                if (!streamingEnabled()) {
                    return;
                }
                auto captured = buildVideoFrameFromPipeWire(frame);
                if (!captured) {
                    return;
                }
                VideoFrame out = std::move(*captured);

                auto *vscr = d->findVirtualScreen();
                if (vscr) {
                    d->origin = vscr->geometry().topLeft();
                    setLogicalSize(vscr->geometry().size());
                }
                if (!d->loggedFirstRawFrame) {
                    d->loggedFirstRawFrame = true;
                    d->sessionDeliveredFrames = true;
                    const qreal scrDpr = vscr ? vscr->devicePixelRatio() : 0.0;
                    qCInfo(KRDP) << "Live Virtual PipeWire frame" << vmName << out.raw.size() << out.raw.format()
                                 << "origin=" << d->origin << "logical=" << this->logicalSize() << "scrDpr=" << scrDpr;
                    const QString scaleStr = QString::number(d->activeVirtualDpr, 'f', 2);
                    if (d->virtualExclusive && !d->soloApplied) {
                        d->soloApplied = true;
                        s_liveSoloSessions.fetch_add(1);
                        QTimer::singleShot(0, this, [this, vmName, scaleStr]() {
                            if (!d->soloApplied) {
                                return;
                            }
                            const int rc = d->runDisplayHelper({QStringLiteral("solo"), vmName, scaleStr}, 6000);
                            if (rc != 0) {
                                d->soloApplied = false;
                                s_liveSoloSessions.fetch_sub(1);
                                qCWarning(KRDP) << "solo failed while virtualExclusive=1; restoring physical displays";
                                if (d->runDisplayHelper({QStringLiteral("restore")}, 20000) != 0) {
                                    armHandoffRestoreFailsafe();
                                }
                                return;
                            }
                            scheduleHandoffStreamCleanup(400);
                        });
                    } else {
                        QTimer::singleShot(0, this, [this, vmName, scaleStr]() {
                            d->runDisplayHelper({QStringLiteral("scale"), vmName, scaleStr}, 4000);
                        });
                    }
                }
                out.size = out.raw.size();
                out.screens = {QRect(0, 0, out.raw.width(), out.raw.height())};
                out.refreshRate = screenRefreshRateHz(vscr);
                setSize(out.raw.size());
                Q_EMIT frameReceived(out);
            });

            if (!raw->createStream(nodeId, 0)) {
                qCWarning(KRDP) << "PipeWire virtual source failed" << raw->error();
                if (d->pendingRequest == newReq) {
                    d->pendingRequest = nullptr;
                }
                if (newReq && d->request != newReq) {
                    newReq->deleteLater();
                }
                if (!isResize) Q_EMIT error();
                return;
            }
            QPointer<ScreencastingStream> oldReq = d->request;
            d->request = newReq;
            d->pendingRequest = nullptr;
            d->activeVirtualName = vmName;
            d->activeVirtualLogical = logicalSize;
            d->activeVirtualDpr = dpr;

            if (isResize && d->videoStream) {
                d->videoStream->reset();
            }
            setStarted(true);
            if (!d->virtualExclusive || d->soloApplied) {
                scheduleHandoffStreamCleanup(400);
            }
            if (oldReq && oldReq != newReq) {
                // Delete old virtual monitor AFTER new one is live so KWin never hits 0 outputs
                QObject::disconnect(oldReq.data(), nullptr, this, nullptr);
                QTimer::singleShot(600, oldReq.data(), &QObject::deleteLater);
            }
        });
    };

    if (!virtualMonitor() && activeStream() < 0 && d->rdpConn && singleClientVirtualEnabled()) {
        auto *settings = d->rdpConn->rdpPeerContext() ? d->rdpConn->rdpPeerContext()->settings : nullptr;
        const uint32_t monCount = settings ? freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount) : 0;
        const bool multiVirtualEnabled = (qgetenv("KRDP_MULTI_VIRTUAL") != "0");
        if (monCount == 2 && multiVirtualEnabled) {
            auto *defs = static_cast<const rdpMonitor *>(freerdp_settings_get_pointer(settings, FreeRDP_MonitorDefArray));
            if (defs) {
                struct MonSpec {
                    int x, y, w, h;
                    bool primary;
                    qreal dpr;
                    QString name;
                };
                QList<MonSpec> specs;
                const uint32_t globalScale = freerdp_settings_get_uint32(settings, FreeRDP_DesktopScaleFactor);
                for (uint32_t i = 0; i < monCount; ++i) {
                    const auto &m = defs[i];
                    if (m.width < 200 || m.height < 200 || m.width > 8192 || m.height > 8192) {
                        specs.clear();
                        break;
                    }
                    uint32_t sf = m.attributes.desktopScaleFactor;
                    if (sf < 100 || sf > 500) {
                        sf = (globalScale >= 100 && globalScale <= 500) ? globalScale : 100;
                    }
                    qreal dpr = sf / 100.0;
                    while (dpr > 1.0 && (m.width / dpr < 800.0 || m.height / dpr < 600.0)) {
                        dpr = std::max(1.0, dpr - 0.25);
                    }
                    specs.append(MonSpec{m.x, m.y, m.width & ~1, m.height & ~1, m.is_primary != 0, dpr, QString()});
                }
                if (specs.size() == 2) {
                    // Match spatial left-to-right order so cursor/windows cross the seam naturally
                    std::sort(specs.begin(), specs.end(), [](const MonSpec &a, const MonSpec &b) {
                        return a.x != b.x ? a.x < b.x : a.y < b.y;
                    });
                    d->virtualExclusive = (qgetenv("KRDP_VIRTUAL_EXCLUSIVE") == "1");
                    d->multiPendingCreate = specs.size();

                    if (d->virtualExclusive) {
                        d->runDisplayHelper({QStringLiteral("save-state")}, 6000);
                    }

                    QJsonArray specArr;
                    int estX = 0;
                    for (int i = 0; i < specs.size(); ++i) {
                        const QString vmName = QStringLiteral("KRDP-%1").arg(s_virtualSeq.fetch_add(1) + 1);
                        specs[i].name = vmName;
                        d->multiVirtualNames.append(vmName);
                        const int estW = std::max(1, int(std::lround(specs[i].w / specs[i].dpr)));
                        QJsonObject obj;
                        obj[QStringLiteral("hint")] = vmName;
                        obj[QStringLiteral("scale")] = QString::number(specs[i].dpr, 'f', 2);
                        obj[QStringLiteral("pos")] = QStringLiteral("%1,0").arg(estX);
                        obj[QStringLiteral("priority")] = specs[i].primary ? 1 : (i + 2);
                        obj[QStringLiteral("row_y")] = 0;
                        obj[QStringLiteral("est_w")] = estW;
                        specArr.append(obj);
                        estX += estW;
                        qCInfo(KRDP) << "Creating client-driven virtual monitor" << vmName
                                     << "phys=" << QSize(specs[i].w, specs[i].h)
                                     << "dpr=" << specs[i].dpr << "primary=" << specs[i].primary;
                    }
                    const QString specJson = QString::fromUtf8(QJsonDocument(specArr).toJson(QJsonDocument::Compact));

                    // Refresh virtual screen geometries after KScreen applies scale/positions and disables physical outputs
                    auto refreshVirtualScreens = [this]() -> bool {
                        QList<QRect> vscreens;
                        QRect workspace;
                        for (auto *screen : qGuiApp->screens()) {
                            if (!d->isKrdpScreen(screen)) {
                                continue;
                            }
                            const bool matchesMine = std::any_of(d->multiVirtualNames.cbegin(), d->multiVirtualNames.cend(),
                                                                 [screen](const QString &n) { return Private::matchesVirtualName(screen->name(), n); });
                            if (!d->multiVirtualNames.isEmpty() && !matchesMine) {
                                continue;
                            }
                            const QRect geometry = screen->geometry();
                            if (geometry.isEmpty()) {
                                continue;
                            }
                            vscreens.append(geometry);
                            workspace |= geometry;
                        }
                        if (vscreens.size() != d->multiVirtualNames.size() || workspace.isEmpty()) {
                            return false;
                        }
                        d->screens = vscreens;
                        d->workspace = workspace;
                        d->origin = workspace.topLeft();
                        setLogicalSize(workspace.size());
                        setSize(workspace.size());
                        return true;
                    };

                    // Wait until KWin finishes disabling physical outputs so createWorkspaceStream()
                    // allocates its PipeWire buffer strictly for the client's virtual monitors.
                    auto beginWorkspaceStream = [this, refreshVirtualScreens]() {
                        refreshVirtualScreens();
                        d->request = d->m_screencasting.createWorkspaceStream(Screencasting::Metadata);
                        if (!d->request) {
                            Q_EMIT error();
                            return;
                        }
                        connect(d->request, &ScreencastingStream::failed, this, &PlasmaScreencastV1Session::error);
                        connect(d->request, &ScreencastingStream::created, this, [this, refreshVirtualScreens](uint nodeId) {
                            refreshVirtualScreens();
                            auto *raw = rawStream();
                            connect(raw, &PipeWireSourceStream::stateChanged, this, [this](pw_stream_state st, pw_stream_state oldSt) {
                                qCInfo(KRDP) << "Multi-virtual PipeWire stream state:" << int(oldSt) << "->" << int(st);
                                // KWin/PipeWire occasionally drops a live workspace stream from STREAMING(3) -> PAUSED(2)
                                // on startup or un-minimize while locked; setActive(true) does not revive it.
                                if (oldSt == PW_STREAM_STATE_STREAMING && st == PW_STREAM_STATE_PAUSED
                                    && !d->closing && !d->recreatingStream && streamingEnabled()
                                    && d->request && d->recreateMultiWorkspaceStream) {
                                    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
                                    if (d->lastRecoveryMs > 0 && (nowMs - d->lastRecoveryMs) < 5000) {
                                        return;
                                    }
                                    QTimer::singleShot(250, this, [this]() {
                                        if (d->closing || d->recreatingStream || !streamingEnabled() || !d->request || !d->recreateMultiWorkspaceStream) {
                                            return;
                                        }
                                        auto *cur = rawStream();
                                        if (!cur || cur->state() == PW_STREAM_STATE_STREAMING) {
                                            return;
                                        }
                                        const qint64 t = QDateTime::currentMSecsSinceEpoch();
                                        if (d->lastRecoveryMs > 0 && (t - d->lastRecoveryMs) < 5000) {
                                            return;
                                        }
                                        d->lastRecoveryMs = t;
                                        d->recoveryStage = 2;
                                        qCWarning(KRDP) << "KRDP_PIPEWIRE_RECOVER reason=paused_transition state=" << int(cur->state());
                                        d->recreateMultiWorkspaceStream();
                                    });
                                }
                            });
                            connect(raw, &PipeWireSourceStream::stopStreaming, this, []() {
                                qCWarning(KRDP) << "Multi-virtual PipeWire stream stopStreaming";
                            });
                            connect(raw, &PipeWireSourceStream::frameReceived, this, [this, refreshVirtualScreens](const PipeWireFrame &frame) {
                                if (frame.cursor) {
                                    Q_EMIT cursorUpdate(*frame.cursor);
                                }
                                if (!streamingEnabled()) {
                                    return;
                                }
                                auto captured = buildVideoFrameFromPipeWire(frame);
                                if (!captured) {
                                    if (!frame.cursor && d->loggedFirstRawFrame) {
                                        static qint64 s_lastNullLogMs = 0;
                                        const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
                                        if (nowMs - s_lastNullLogMs >= 5000) {
                                            s_lastNullLogMs = nowMs;
                                            qCInfo(KRDP) << "Multi-virtual PipeWire frame skipped: hasData=" << bool(frame.dataFrame);
                                        }
                                    }
                                    return;
                                }
                                VideoFrame out = std::move(*captured);

                                if (!d->loggedFirstRawFrame || d->screens.size() != d->multiVirtualNames.size()) {
                                    refreshVirtualScreens();
                                }
                                if (d->screens.size() != d->multiVirtualNames.size()) {
                                    static qint64 s_lastMismatchLogMs = 0;
                                    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
                                    if (nowMs - s_lastMismatchLogMs >= 5000) {
                                        s_lastMismatchLogMs = nowMs;
                                        qCWarning(KRDP) << "Multi-virtual screen mismatch:" << d->screens.size() << "vs" << d->multiVirtualNames.size();
                                    }
                                    return;
                                }
                                if (!d->loggedFirstRawFrame) {
                                    d->loggedFirstRawFrame = true;
                                    d->sessionDeliveredFrames = true;
                                    qCInfo(KRDP) << "Live Multi-Virtual PipeWire frame" << out.raw.size() << out.raw.format()
                                                 << "workspace" << d->workspace << "screens" << d->screens;
                                }
                                d->lastMultiRawFrameMs = QDateTime::currentMSecsSinceEpoch();
                                if (d->recoveryStage != 0) {
                                    qCInfo(KRDP) << "KRDP_PIPEWIRE_RECOVERED from stage=" << d->recoveryStage;
                                    d->recoveryStage = 0;
                                }
                                out.size = out.raw.size();
                                out.screens = d->screens;
                                out.refreshRate = maxRefreshRateForOutputs(d->workspace, true);
                                setSize(logicalSize());
                                Q_EMIT frameReceived(out);
                            });
                            if (!raw->createStream(nodeId, 0)) {
                                qCWarning(KRDP) << "PipeWire multi-virtual source failed" << raw->error();
                                Q_EMIT error();
                                return;
                            }
                            setStarted(true);
                        });
                    };

                    d->recreateMultiWorkspaceStream = [this, beginWorkspaceStream]() {
                        if (d->closing || d->recreatingStream) {
                            return;
                        }
                        d->recreatingStream = true;
                        if (d->request) {
                            QPointer<ScreencastingStream> oldReq = d->request;
                            d->request = nullptr;
                            delete oldReq.data();
                        }
                        resetRawStream();
                        beginWorkspaceStream();
                        d->recreatingStream = false;
                    };

                    auto startMultiCapture = [this, specJson, beginWorkspaceStream]() {
                        QStringList helperArgs{QStringLiteral("solo-multi"), specJson};
                        if (!d->virtualExclusive) {
                            helperArgs.append(QStringLiteral("--no-exclusive"));
                        } else {
                            helperArgs.append(QStringLiteral("--skip-save"));
                        }
                        if (d->virtualExclusive) {
                            d->soloApplied = true;
                            s_liveSoloSessions.fetch_add(1);
                        }
                        const int rc = d->runDisplayHelper(helperArgs, 10000);
                        if (rc != 0) {
                            if (d->virtualExclusive && d->soloApplied) {
                                d->soloApplied = false;
                                s_liveSoloSessions.fetch_sub(1);
                                qCWarning(KRDP) << "solo-multi failed while virtualExclusive=1; restoring physical displays";
                                if (d->runDisplayHelper({QStringLiteral("restore")}, 20000) != 0) {
                                    armHandoffRestoreFailsafe();
                                }
                            }
                            Q_EMIT error();
                            return;
                        }
                        scheduleHandoffStreamCleanup(150);

                        auto *waitTimer = new QTimer(this);
                        auto attempts = std::make_shared<int>(0);
                        waitTimer->setInterval(120);
                        connect(waitTimer, &QTimer::timeout, this, [this, waitTimer, attempts, beginWorkspaceStream]() {
                            ++(*attempts);
                            bool hasPhysical = false;
                            int virtualCount = 0;
                            for (auto *screen : qGuiApp->screens()) {
                                if (d->isKrdpScreen(screen)) {
                                    const bool matchesMine = std::any_of(d->multiVirtualNames.cbegin(), d->multiVirtualNames.cend(),
                                                                         [screen](const QString &n) { return Private::matchesVirtualName(screen->name(), n); });
                                    if (d->multiVirtualNames.isEmpty() || matchesMine) {
                                        ++virtualCount;
                                    }
                                } else {
                                    hasPhysical = true;
                                }
                            }
                            const bool settled = (virtualCount == d->multiVirtualNames.size()) && (!d->virtualExclusive || !hasPhysical);
                            if (!settled && *attempts < 25) {
                                return;
                            }
                            waitTimer->stop();
                            waitTimer->deleteLater();
                            qCInfo(KRDP) << "Multi-virtual layout settled=" << settled << "attempts=" << *attempts
                                         << "virtualCount=" << virtualCount << "hasPhysical=" << hasPhysical;
                            // Give KWin 1 extra compositor tick after output removal before creating workspace stream.
                            QTimer::singleShot(250, this, beginWorkspaceStream);
                        });
                        waitTimer->start();
                    };

                    for (const auto &sp : specs) {
                        auto *vs = d->m_screencasting.createVirtualMonitorStream(sp.name, QSize(sp.w, sp.h), sp.dpr, Screencasting::Metadata);
                        if (!vs) {
                            qCWarning(KRDP) << "createVirtualMonitorStream failed for" << sp.name;
                            Q_EMIT error();
                            return;
                        }
                        d->multiVirtualStreams.append(vs);
                        connect(vs, &ScreencastingStream::failed, this, [this](const QString &msg) {
                            qCWarning(KRDP) << "Multi-virtual monitor failed:" << msg;
                            Q_EMIT error();
                        });
                        connect(vs, &ScreencastingStream::created, this, [this, startMultiCapture, name = sp.name](uint nodeId) {
                            qCInfo(KRDP) << "Multi-virtual monitor ready:" << name << "nodeId=" << nodeId;
                            if (d->multiPendingCreate > 0 && --d->multiPendingCreate == 0) {
                                QTimer::singleShot(150, this, startMultiCapture);
                            }
                        });
                    }
                    return;
                }
            }
        }
        if (monCount <= 1) {
            d->dynamicVirtualMode = true;
            d->virtualExclusive = (qgetenv("KRDP_VIRTUAL_EXCLUSIVE") == "1");
            const uint32_t deskW = settings ? freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) : 1280;
            const uint32_t deskH = settings ? freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight) : 720;
            const uint32_t dScale = settings ? freerdp_settings_get_uint32(settings, FreeRDP_DesktopScaleFactor) : 0;
            const uint32_t devScale = settings ? freerdp_settings_get_uint32(settings, FreeRDP_DeviceScaleFactor) : 0;
            d->clientOsMajor = settings ? freerdp_settings_get_uint32(settings, FreeRDP_OsMajorType) : 0;
            d->lastClientReqSize = QSize(int(deskW), int(deskH));
            const auto [logicalSize, dpr] = d->computeVirtualParams(deskW, deskH, dScale, devScale, d->clientOsMajor);

            if (d->virtualExclusive) {
                d->runDisplayHelper({QStringLiteral("save-state")}, 6000);
            }

            d->resizeDebounce = new QTimer(this);
            d->resizeDebounce->setSingleShot(true);
            d->resizeDebounce->setInterval(300);
            connect(d->resizeDebounce, &QTimer::timeout, this, [this, startVirtualStream]() {
                if (!d->dynamicVirtualMode || d->pendingResizePhys.isEmpty()) return;
                const auto [newLog, newDpr] = d->computeVirtualParams(
                    uint32_t(d->pendingResizePhys.width()), uint32_t(d->pendingResizePhys.height()),
                    d->pendingDesktopScale, d->pendingDeviceScale, d->clientOsMajor);
                if (std::abs(d->pendingResizePhys.width() - d->lastClientReqSize.width()) <= 4 &&
                    std::abs(d->pendingResizePhys.height() - d->lastClientReqSize.height()) <= 4) {
                    return;
                }
                d->lastClientReqSize = d->pendingResizePhys;
                if (std::abs(newLog.width() - d->activeVirtualLogical.width()) <= 4 &&
                    std::abs(newLog.height() - d->activeVirtualLogical.height()) <= 4 &&
                    std::abs(newDpr - d->activeVirtualDpr) < 0.05) {
                    return;
                }
                startVirtualStream(newLog, newDpr, true);
            });

            connect(d->rdpConn, &RdpConnection::displayLayoutChanged, this, [this](const QSize &physSize, uint32_t dScale, uint32_t devScale) {
                d->pendingResizePhys = physSize;
                d->pendingDesktopScale = dScale;
                d->pendingDeviceScale = devScale;
                if (d->resizeDebounce) {
                    d->resizeDebounce->start();
                }
            });

            startVirtualStream(logicalSize, dpr, false);
            return;
        }
    }

    if (auto vm = virtualMonitor()) {
        if (qEnvironmentVariableIsSet("KRDP_DESKTOP_VIDEO")) {
            startVirtualStream(vm->size, vm->dpr, false);
            return;
        }
        d->request = d->m_screencasting.createVirtualMonitorStream(vm->name, vm->size, vm->dpr, Screencasting::Metadata);
    } else if (activeStream() < 0) {
        const auto screens = qGuiApp->screens();
        QRect workspace;
        d->screens.clear();
        for (auto *screen : screens) {
            workspace |= screen->geometry();
            if (screen == qGuiApp->primaryScreen())
                d->screens.prepend(screen->geometry());
            else
                d->screens.append(screen->geometry());
        }
        d->workspace = workspace;
        d->origin = workspace.topLeft();
        d->request = d->m_screencasting.createWorkspaceStream(Screencasting::Metadata);
    } else if (activeStream() < qGuiApp->screens().size()) {
        auto *screen = qGuiApp->screens().at(activeStream());
        d->origin = screen->geometry().topLeft();
        d->request = d->m_screencasting.createRegionStream(screen->geometry(), 1, Screencasting::Metadata);
    }
    if (!d->request) {
        Q_EMIT error();
        return;
    }
    connect(d->request, &ScreencastingStream::failed, this, &PlasmaScreencastV1Session::error);
    connect(d->request, &ScreencastingStream::created, this, [this](uint nodeId) {
        qCDebug(KRDP) << "Started Plasma session";

        setLogicalSize(d->request->size());
        if (qEnvironmentVariableIsSet("KRDP_DESKTOP_VIDEO") && !d->screens.isEmpty()) {
            if (!d->workspace.isEmpty()) {
                setLogicalSize(d->workspace.size());
                setSize(d->workspace.size());
            }
            auto *raw = rawStream();
            connect(raw, &PipeWireSourceStream::frameReceived, this, [this](const PipeWireFrame &frame) {
                if (frame.cursor) {
                    Q_EMIT cursorUpdate(*frame.cursor);
                }
                if (!streamingEnabled()) {
                    return;
                }
                if (!frame.dataFrame) {
                    if (!d->loggedFirstRawFrame) {
                        qCWarning(KRDP) << "PipeWire frame arrived without dataFrame (dmabuf=" << frame.dmabuf.has_value() << ")";
                    }
                    return;
                }
                auto captured = buildVideoFrameFromPipeWire(frame);
                if (!captured) {
                    return;
                }
                VideoFrame out = std::move(*captured);

                if (!d->loggedFirstRawFrame) {
                    d->loggedFirstRawFrame = true;
                    d->sessionDeliveredFrames = true;
                    qCInfo(KRDP) << "Live PipeWire frame" << out.raw.size() << out.raw.format() << "workspace" << d->workspace << "screens" << d->screens;
                }
                out.size = out.raw.size();
                out.screens = d->screens;
                out.refreshRate = maxRefreshRateForOutputs(d->workspace, false);
                setSize(logicalSize());
                Q_EMIT frameReceived(out);
            });
            if (!raw->createStream(nodeId,0)) {
                qCWarning(KRDP) << "PipeWire source failed" << raw->error();
                Q_EMIT error();
                return;
            }
            setStarted(true);
            return;
        }
        auto encodedStream = stream();
        encodedStream->setNodeId(nodeId);
        encodedStream->setEncodingPreference(PipeWireBaseEncodedStream::EncodingPreference::Speed);
        encodedStream->setColorRange(PipeWireBaseEncodedStream::ColorRange::Full);
        encodedStream->setEncoder(PipeWireEncodedStream::H264Baseline);
        connect(encodedStream, &PipeWireEncodedStream::newPacket, this, &PlasmaScreencastV1Session::onPacketReceived);
        connect(encodedStream, &PipeWireEncodedStream::sizeChanged, this, &PlasmaScreencastV1Session::setSize);
        connect(encodedStream, &PipeWireEncodedStream::cursorChanged, this, &PlasmaScreencastV1Session::cursorUpdate);
        setStarted(true);
    });
}

void PlasmaScreencastV1Session::sendEvent(const std::shared_ptr<QEvent> &event)
{
    if (!streamingEnabled()) {
        return;
    }
    d->lastRemoteAnyInputMs = QDateTime::currentMSecsSinceEpoch();

    const auto movePointer = [this](QPointF pos) {
        if (size().isEmpty() || logicalSize().isEmpty()) return;
        const double x = std::clamp(pos.x()*logicalSize().width()/size().width(),0.,double(logicalSize().width()-1));
        const double y = std::clamp(pos.y()*logicalSize().height()/size().height(),0.,double(logicalSize().height()-1));
        if (!d->loggedFirstInput) {
            d->loggedFirstInput = true;
            qCInfo(KRDP) << "First pointer input raw=" << pos << "mapped=" << QPointF(d->origin.x() + x, d->origin.y() + y)
                         << "size=" << size() << "logical=" << logicalSize() << "origin=" << d->origin << "fiActive=" << (d->remoteInterface && d->remoteInterface->isActive());
        }
        const QPointF absPos(d->origin.x() + x, d->origin.y() + y);
        if (d->uinput.isActive()) {
            QRect workspace;
            for (const QRect &r : d->screens) {
                workspace = workspace.isEmpty() ? r : workspace.united(r);
            }
            if (workspace.isEmpty()) {
                workspace = QRect(d->origin, logicalSize());
            }
            d->uinput.movePointerAbsolute(absPos, workspace);
        } else if (d->remoteInterface && d->remoteInterface->isActive()) {
            d->remoteInterface->pointer_motion_absolute(wl_fixed_from_double(absPos.x()), wl_fixed_from_double(absPos.y()));
        }
    };
    switch (event->type()) {
    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonRelease: {
        auto me = std::static_pointer_cast<QMouseEvent>(event);
        movePointer(me->position());
        int button = 0;
        if (me->button() == Qt::LeftButton) {
            button = BTN_LEFT;
        } else if (me->button() == Qt::MiddleButton) {
            button = BTN_MIDDLE;
        } else if (me->button() == Qt::RightButton) {
            button = BTN_RIGHT;
        } else if (me->button() == Qt::BackButton) {
            button = BTN_SIDE;
        } else if (me->button() == Qt::ForwardButton) {
            button = BTN_EXTRA;
        } else {
            qCWarning(KRDP) << "Unsupported mouse button" << me->button();
            return;
        }
        uint state = me->type() == QEvent::MouseButtonPress ? 1 : 0;
        if (state) {
            LocalTakeoverMonitor::instance().noteRemoteInput(false);
        }
        if (d->uinput.isActive()) {
            d->uinput.sendMouseButton(button, state != 0);
        } else if (d->remoteInterface && d->remoteInterface->isActive()) {
            d->remoteInterface->button(button, state);
        }
        break;
    }
    case QEvent::MouseMove: {
        auto me = std::static_pointer_cast<QMouseEvent>(event);
        movePointer(me->position());
        break;
    }
    case QEvent::Wheel: {
        auto we = std::static_pointer_cast<QWheelEvent>(event);
        movePointer(we->position());
        auto delta = we->pixelDelta();
        // pixelDelta contains the scroll value already converted to
        // degrees by InputHandler, preserving sub-notch precision
        // from clients that send high-resolution wheel values
        // (e.g. Microsoft Remote Desktop).
        if (d->uinput.isActive()) {
            // InputHandler follows wl_pointer::axis polarity (positive Y = down),
            // whereas Linux evdev REL_WHEEL/REL_WHEEL_HI_RES uses positive Y = up.
            const QPoint angle = we->angleDelta();
            d->uinput.sendWheel(angle.x(), -angle.y());
        } else if (d->remoteInterface && d->remoteInterface->isActive()) {
            if (delta.y() != 0) {
                d->remoteInterface->axis(WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(delta.y()));
            }
            if (delta.x() != 0) {
                d->remoteInterface->axis(WL_POINTER_AXIS_HORIZONTAL_SCROLL, wl_fixed_from_double(delta.x()));
            }
        }
        break;
    }
    case QEvent::KeyPress:
    case QEvent::KeyRelease: {
        auto ke = std::static_pointer_cast<QKeyEvent>(event);
        auto state = ke->type() == QEvent::KeyPress ? 1 : 0;
        if (state) {
            LocalTakeoverMonitor::instance().noteRemoteInput(true);
        }

        if (ke->nativeScanCode()) {
            if (d->uinput.isActive()) {
                d->uinput.sendKey(int(ke->nativeScanCode()), state != 0);
            } else if (d->remoteInterface && d->remoteInterface->isActive()) {
                d->remoteInterface->keyboard_key(ke->nativeScanCode(), state);
            }
        } else {
            auto keycode = Xkb::self()->keycodeFromKeysym(ke->nativeVirtualKey());
            if (!keycode) {
                qCWarning(KRDP) << "Failed to convert keysym into keycode" << ke->nativeVirtualKey();
                return;
            }
            if (keycode->switchLayout && state) {
                QDBusInterface kb(QStringLiteral("org.kde.keyboard"),
                                  QStringLiteral("/Layouts"),
                                  QStringLiteral("org.kde.KeyboardLayouts"),
                                  QDBusConnection::sessionBus());
                if (kb.isValid()) {
                    kb.call(QStringLiteral("setLayout"), keycode->layout);
                    Xkb::self()->setEffectiveLayout(keycode->layout);
                }
            }

            auto sendKey = [this, state](int keycode) {
                if (d->uinput.isActive()) {
                    d->uinput.sendKey(keycode, state != 0);
                } else if (d->remoteInterface && d->remoteInterface->isActive()) {
                    d->remoteInterface->keyboard_key(keycode, state);
                }
            };
            auto sendMod = [&]() {
                switch (keycode->level) {
                case 0: break;
                case 1: sendKey(KEY_LEFTSHIFT); break;
                case 2: sendKey(KEY_RIGHTALT); break;
                default: qCWarning(KRDP) << "Unsupported key level" << keycode->level; break;
                }
            };
            if (state) {
                sendMod();
                sendKey(keycode->code);
            } else {
                sendKey(keycode->code);
                sendMod();
            }
        }
        break;
    }
    default:
        break;
    }
}

void PlasmaScreencastV1Session::setClipboardData(std::unique_ptr<QMimeData> data)
{
    d->ignoreNextClipboardChange = true;
    d->lastSentClipboardText = (data && data->hasText()) ? data->text() : QString();
    if (data) {
        KSystemClipboard::instance()->setMimeData(data.release(), QClipboard::Clipboard);
    } else {
        KSystemClipboard::instance()->clear(QClipboard::Clipboard);
    }
}

void PlasmaScreencastV1Session::onPacketReceived(const PipeWireEncodedStream::Packet &data)
{
    d->sessionDeliveredFrames = true;
    VideoFrame frameData;

    frameData.size = size();
    frameData.screens = d->screens;
    frameData.data = data.data();
    frameData.isKeyFrame = data.isKeyFrame();

    Q_EMIT frameReceived(frameData);
}

}

#include "PlasmaScreencastV1Session.moc"
