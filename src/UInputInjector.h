// SPDX-FileCopyrightText: 2026 VoyagerRDP Contributors
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#pragma once

#include <QPointF>
#include <QRect>
#include <set>

namespace KRdp
{

/**
 * Injects RDP keyboard, absolute pointer, button, and wheel events through
 * Linux /dev/uinput so system evdev consumers (keyd, autoscrolld, libinput
 * remappers, etc.) handle remote input identically to physical hardware.
 *
 * Uses three minimal virtual devices matching standard Linux libinput roles:
 *   1. "VoyagerRDP Keyboard"          (EV_KEY only)
 *   2. "VoyagerRDP Mouse (Absolute)"  (INPUT_PROP_DIRECT, ABS_X/ABS_Y, 5 buttons)
 *   3. "VoyagerRDP Mouse"             (EV_REL wheel/hwheel incl. hi-res)
 *
 * Falls back cleanly to false when /dev/uinput is unavailable or lacks access.
 */
class UInputInjector
{
public:
    UInputInjector() = default;
    ~UInputInjector();

    UInputInjector(const UInputInjector &) = delete;
    UInputInjector &operator=(const UInputInjector &) = delete;

    bool initialize();
    void close();
    bool isActive() const { return m_active; }

    void movePointerAbsolute(const QPointF &pos, const QRect &workspace);
    void sendMouseButton(int button, bool pressed);
    void sendWheel(int angleDeltaX, int angleDeltaY);
    void sendKey(int keycode, bool pressed);
    void releaseAll();

private:
    bool createKeyboard();
    bool createAbsMouse();
    bool createRelMouse();
    static bool emitEvent(int fd, unsigned short type, unsigned short code, int value);
    static bool sync(int fd);

    int m_kbdFd = -1;
    int m_absMouseFd = -1;
    int m_relMouseFd = -1;
    bool m_active = false;
    int m_wheelAccumV = 0;
    int m_wheelAccumH = 0;
    std::set<int> m_pressedKeys;
    std::set<int> m_pressedButtons;
};

}
