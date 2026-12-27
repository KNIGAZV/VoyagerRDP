// SPDX-FileCopyrightText: 2026 VoyagerRDP Contributors
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "UInputInjector.h"

#include "krdp_logging.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef REL_WHEEL_HI_RES
#define REL_WHEEL_HI_RES 0x0b
#endif
#ifndef REL_HWHEEL_HI_RES
#define REL_HWHEEL_HI_RES 0x0c
#endif

namespace KRdp
{

namespace
{
constexpr int kAbsMax = 65535;
constexpr uint16_t kVendorId = 0x1209;
constexpr uint16_t kProdKeyboard = 0x5641;
constexpr uint16_t kProdAbsMouse = 0x5642;
constexpr uint16_t kProdRelMouse = 0x5643;
constexpr int kNotchUnits = 120;

int openUInput()
{
    return ::open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
}

void destroyFd(int &fd)
{
    if (fd >= 0) {
        ::ioctl(fd, UI_DEV_DESTROY);
        ::close(fd);
        fd = -1;
    }
}

void setUInputId(uinput_setup &us, const char *name, uint16_t product)
{
    std::memset(&us, 0, sizeof(us));
    us.id.bustype = BUS_USB;
    us.id.vendor = kVendorId;
    us.id.product = product;
    us.id.version = 1;
    std::strncpy(us.name, name, UINPUT_MAX_NAME_SIZE - 1);
}
}

UInputInjector::~UInputInjector()
{
    close();
}

bool UInputInjector::initialize()
{
    if (m_active) {
        return true;
    }
    if (!createKeyboard() || !createAbsMouse() || !createRelMouse()) {
        close();
        return false;
    }
    m_active = true;
    qCInfo(KRDP) << "UInputInjector enabled (/dev/uinput: Keyboard + Mouse (Absolute) + Mouse wheel)";
    return true;
}

void UInputInjector::close()
{
    if (m_kbdFd >= 0 || m_absMouseFd >= 0 || m_relMouseFd >= 0) {
        releaseAll();
    }
    destroyFd(m_relMouseFd);
    destroyFd(m_absMouseFd);
    destroyFd(m_kbdFd);
    m_active = false;
    m_wheelAccumV = 0;
    m_wheelAccumH = 0;
}

bool UInputInjector::createKeyboard()
{
    const int fd = openUInput();
    if (fd < 0) {
        qCInfo(KRDP) << "UInputInjector unavailable (/dev/uinput):" << std::strerror(errno) << "— falling back to FakeInput";
        return false;
    }

    bool ok = (::ioctl(fd, UI_SET_EVBIT, EV_KEY) >= 0)
        && (::ioctl(fd, UI_SET_EVBIT, EV_SYN) >= 0);

    // Pure keyboard codes (no BTN_* codes so libinput/keyd classify cleanly as keyboard).
    for (int code = KEY_ESC; ok && code <= 248; ++code) {
        ok = (::ioctl(fd, UI_SET_KEYBIT, code) >= 0);
    }

    uinput_setup us{};
    setUInputId(us, "VoyagerRDP Keyboard", kProdKeyboard);
    if (!ok || ::ioctl(fd, UI_DEV_SETUP, &us) < 0 || ::ioctl(fd, UI_DEV_CREATE) < 0) {
        qCWarning(KRDP) << "UInputInjector failed creating keyboard:" << std::strerror(errno);
        ::close(fd);
        return false;
    }
    m_kbdFd = fd;
    return true;
}

bool UInputInjector::createAbsMouse()
{
    const int fd = openUInput();
    if (fd < 0) {
        return false;
    }

    bool ok = (::ioctl(fd, UI_SET_EVBIT, EV_KEY) >= 0)
        && (::ioctl(fd, UI_SET_EVBIT, EV_ABS) >= 0)
        && (::ioctl(fd, UI_SET_EVBIT, EV_SYN) >= 0)
        && (::ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT) >= 0);

    for (int btn : {BTN_LEFT, BTN_RIGHT, BTN_MIDDLE, BTN_SIDE, BTN_EXTRA}) {
        ok = ok && (::ioctl(fd, UI_SET_KEYBIT, btn) >= 0);
    }
    ok = ok && (::ioctl(fd, UI_SET_ABSBIT, ABS_X) >= 0)
        && (::ioctl(fd, UI_SET_ABSBIT, ABS_Y) >= 0);

    uinput_abs_setup absX{};
    absX.code = ABS_X;
    absX.absinfo.minimum = 0;
    absX.absinfo.maximum = kAbsMax;
    uinput_abs_setup absY{};
    absY.code = ABS_Y;
    absY.absinfo.minimum = 0;
    absY.absinfo.maximum = kAbsMax;

    uinput_setup us{};
    setUInputId(us, "VoyagerRDP Mouse (Absolute)", kProdAbsMouse);
    if (!ok || ::ioctl(fd, UI_ABS_SETUP, &absX) < 0 || ::ioctl(fd, UI_ABS_SETUP, &absY) < 0
        || ::ioctl(fd, UI_DEV_SETUP, &us) < 0 || ::ioctl(fd, UI_DEV_CREATE) < 0) {
        qCWarning(KRDP) << "UInputInjector failed creating abs mouse:" << std::strerror(errno);
        ::close(fd);
        return false;
    }
    m_absMouseFd = fd;
    return true;
}

bool UInputInjector::createRelMouse()
{
    const int fd = openUInput();
    if (fd < 0) {
        return false;
    }

    // Advertise EV_KEY/BTN_LEFT and REL_X/REL_Y alongside wheel axes so udev/libinput
    // classify this device as ID_INPUT_MOUSE instead of falling back to ID_INPUT_KEY.
    bool ok = (::ioctl(fd, UI_SET_EVBIT, EV_REL) >= 0)
        && (::ioctl(fd, UI_SET_EVBIT, EV_KEY) >= 0)
        && (::ioctl(fd, UI_SET_EVBIT, EV_SYN) >= 0)
        && (::ioctl(fd, UI_SET_KEYBIT, BTN_LEFT) >= 0);

    for (int rel : {REL_X, REL_Y, REL_WHEEL, REL_HWHEEL, REL_WHEEL_HI_RES, REL_HWHEEL_HI_RES}) {
        ok = ok && (::ioctl(fd, UI_SET_RELBIT, rel) >= 0);
    }

    uinput_setup us{};
    setUInputId(us, "VoyagerRDP Mouse", kProdRelMouse);
    if (!ok || ::ioctl(fd, UI_DEV_SETUP, &us) < 0 || ::ioctl(fd, UI_DEV_CREATE) < 0) {
        qCWarning(KRDP) << "UInputInjector failed creating rel mouse:" << std::strerror(errno);
        ::close(fd);
        return false;
    }
    m_relMouseFd = fd;
    return true;
}

bool UInputInjector::emitEvent(int fd, unsigned short type, unsigned short code, int value)
{
    if (fd < 0) {
        return false;
    }
    struct input_event ev{};
    ev.type = type;
    ev.code = code;
    ev.value = value;
    for (int attempt = 0; attempt < 2; ++attempt) {
        const ssize_t n = ::write(fd, &ev, sizeof(ev));
        if (n == static_cast<ssize_t>(sizeof(ev))) {
            return true;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
    return false;
}

bool UInputInjector::sync(int fd)
{
    return emitEvent(fd, EV_SYN, SYN_REPORT, 0);
}

void UInputInjector::movePointerAbsolute(const QPointF &pos, const QRect &workspace)
{
    if (!m_active || workspace.isEmpty() || !std::isfinite(pos.x()) || !std::isfinite(pos.y())) {
        return;
    }
    const double spanX = std::max(1, workspace.width() - 1);
    const double spanY = std::max(1, workspace.height() - 1);
    const double relX = std::clamp(pos.x() - workspace.x(), 0.0, spanX);
    const double relY = std::clamp(pos.y() - workspace.y(), 0.0, spanY);
    const int absX = static_cast<int>(std::clamp<long long>(std::llround((relX * kAbsMax) / spanX), 0, kAbsMax));
    const int absY = static_cast<int>(std::clamp<long long>(std::llround((relY * kAbsMax) / spanY), 0, kAbsMax));

    emitEvent(m_absMouseFd, EV_ABS, ABS_X, absX);
    emitEvent(m_absMouseFd, EV_ABS, ABS_Y, absY);
    sync(m_absMouseFd);
}

void UInputInjector::sendMouseButton(int button, bool pressed)
{
    if (!m_active) {
        return;
    }
    switch (button) {
    case BTN_LEFT:
    case BTN_RIGHT:
    case BTN_MIDDLE:
    case BTN_SIDE:
    case BTN_EXTRA:
        break;
    default:
        return;
    }
    if (emitEvent(m_absMouseFd, EV_KEY, static_cast<unsigned short>(button), pressed ? 1 : 0) && sync(m_absMouseFd)) {
        if (pressed) {
            m_pressedButtons.insert(button);
        } else {
            m_pressedButtons.erase(button);
        }
    } else {
        if (pressed) {
            m_pressedButtons.insert(button);
        }
        qCWarning(KRDP) << "UInputInjector failed writing mouse button" << button << "pressed=" << pressed << std::strerror(errno);
    }
}

void UInputInjector::sendWheel(int angleDeltaX, int angleDeltaY)
{
    if (!m_active) {
        return;
    }
    bool dirty = false;
    if (angleDeltaY != 0) {
        if ((angleDeltaY > 0 && m_wheelAccumV < 0) || (angleDeltaY < 0 && m_wheelAccumV > 0)) {
            m_wheelAccumV = 0;
        }
        if (emitEvent(m_relMouseFd, EV_REL, REL_WHEEL_HI_RES, angleDeltaY)) {
            m_wheelAccumV += angleDeltaY;
            const int ticks = m_wheelAccumV / kNotchUnits;
            if (ticks != 0 && emitEvent(m_relMouseFd, EV_REL, REL_WHEEL, ticks)) {
                m_wheelAccumV -= ticks * kNotchUnits;
            }
            dirty = true;
        }
    }
    if (angleDeltaX != 0) {
        if ((angleDeltaX > 0 && m_wheelAccumH < 0) || (angleDeltaX < 0 && m_wheelAccumH > 0)) {
            m_wheelAccumH = 0;
        }
        if (emitEvent(m_relMouseFd, EV_REL, REL_HWHEEL_HI_RES, angleDeltaX)) {
            m_wheelAccumH += angleDeltaX;
            const int ticks = m_wheelAccumH / kNotchUnits;
            if (ticks != 0 && emitEvent(m_relMouseFd, EV_REL, REL_HWHEEL, ticks)) {
                m_wheelAccumH -= ticks * kNotchUnits;
            }
            dirty = true;
        }
    }
    if (dirty) {
        sync(m_relMouseFd);
    }
}

void UInputInjector::sendKey(int keycode, bool pressed)
{
    if (!m_active || keycode <= 0 || keycode > 248) {
        return;
    }
    if (emitEvent(m_kbdFd, EV_KEY, static_cast<unsigned short>(keycode), pressed ? 1 : 0) && sync(m_kbdFd)) {
        if (pressed) {
            m_pressedKeys.insert(keycode);
        } else {
            m_pressedKeys.erase(keycode);
        }
    } else {
        if (pressed) {
            m_pressedKeys.insert(keycode);
        }
        qCWarning(KRDP) << "UInputInjector failed writing key" << keycode << "pressed=" << pressed << std::strerror(errno);
    }
}

void UInputInjector::releaseAll()
{
    if (m_kbdFd >= 0 && !m_pressedKeys.empty()) {
        for (int code : m_pressedKeys) {
            emitEvent(m_kbdFd, EV_KEY, static_cast<unsigned short>(code), 0);
        }
        sync(m_kbdFd);
        m_pressedKeys.clear();
    }
    if (m_absMouseFd >= 0 && !m_pressedButtons.empty()) {
        for (int btn : m_pressedButtons) {
            emitEvent(m_absMouseFd, EV_KEY, static_cast<unsigned short>(btn), 0);
        }
        sync(m_absMouseFd);
        m_pressedButtons.clear();
    }
}

}
