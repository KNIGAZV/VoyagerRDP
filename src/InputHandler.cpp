// SPDX-FileCopyrightText: 2023 Arjen Hiemstra <ahiemstra@heimr.nl>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "InputHandler.h"
#include "VideoStream.h"
#include "RdpConnection.h"

#include <QKeyEvent>

#include <xkbcommon/xkbcommon.h>

#include "PeerContext_p.h"

#include "krdp_logging.h"

namespace KRdp
{

static InputHandler *inputHandlerFor(rdpInput *input)
{
    if (!input || !input->context) {
        return nullptr;
    }
    return reinterpret_cast<PeerContext *>(input->context)->inputHandler;
}

BOOL inputSynchronizeEvent(rdpInput *input, uint32_t flags)
{
    auto *handler = inputHandlerFor(input);
    return handler && handler->synchronizeEvent(flags) ? TRUE : FALSE;
}

BOOL inputMouseEvent(rdpInput *input, uint16_t flags, uint16_t x, uint16_t y)
{
    auto *handler = inputHandlerFor(input);
    return handler && handler->mouseEvent(x, y, flags) ? TRUE : FALSE;
}

BOOL inputExtendedMouseEvent(rdpInput *input, uint16_t flags, uint16_t x, uint16_t y)
{
    auto *handler = inputHandlerFor(input);
    return handler && handler->extendedMouseEvent(x, y, flags) ? TRUE : FALSE;
}

BOOL inputKeyboardEvent(rdpInput *input, uint16_t flags, uint8_t code)
{
    auto *handler = inputHandlerFor(input);
    return handler && handler->keyboardEvent(code, flags) ? TRUE : FALSE;
}

BOOL inputUnicodeKeyboardEvent(rdpInput *input, uint16_t flags, uint16_t code)
{
    auto *handler = inputHandlerFor(input);
    return handler && handler->unicodeKeyboardEvent(code, flags) ? TRUE : FALSE;
}

class KRDP_NO_EXPORT InputHandler::Private
{
public:
    RdpConnection *session;
    rdpInput *input = nullptr;
    QPointF lastMousePosition;
    uint16_t pendingHighSurrogate = 0;
};

InputHandler::InputHandler(KRdp::RdpConnection *session)
    : QObject(nullptr)
    , d(std::make_unique<Private>())
{
    d->session = session;
}

InputHandler::~InputHandler() noexcept
{
}

void InputHandler::initialize(rdpInput *input)
{
    if (!input) {
        return;
    }

    d->input = input;
    input->SynchronizeEvent = inputSynchronizeEvent;
    input->MouseEvent = inputMouseEvent;
    input->ExtendedMouseEvent = inputExtendedMouseEvent;
    input->KeyboardEvent = inputKeyboardEvent;
    input->UnicodeKeyboardEvent = inputUnicodeKeyboardEvent;
}

bool InputHandler::synchronizeEvent(uint32_t /*flags*/)
{
    // TODO: This syncs caps/num/scroll lock keys, do we actually want to?
    return true;
}

bool InputHandler::mouseEvent(uint16_t x, uint16_t y, uint16_t flags)
{
    if (!d->session || !d->session->videoStream()) {
        return true;
    }
    QPointF position = d->session->videoStream()->mapInput(QPointF(x, y));

    // Track last known mouse position for wheel events from clients
    // that send (0,0) as the position (e.g. Microsoft Remote Desktop)
    if (flags & (PTR_FLAGS_MOVE | PTR_FLAGS_DOWN)) {
        d->lastMousePosition = position;
    }

    Qt::MouseButton button = Qt::NoButton;
    if (flags & PTR_FLAGS_BUTTON1) {
        button = Qt::LeftButton;
    } else if (flags & PTR_FLAGS_BUTTON2) {
        button = Qt::RightButton;
    } else if (flags & PTR_FLAGS_BUTTON3) {
        button = Qt::MiddleButton;
    }

    if (flags & PTR_FLAGS_WHEEL || flags & PTR_FLAGS_HWHEEL) {
        // Use last known mouse position if the client sends (0,0)
        if (x == 0 && y == 0 && !d->lastMousePosition.isNull()) {
            position = d->lastMousePosition;
        }
        auto axis = flags & WheelRotationMask;
        if (axis & PTR_FLAGS_WHEEL_NEGATIVE) {
            axis = (~axis & WheelRotationMask) + 1;
        }
        axis *= flags & PTR_FLAGS_WHEEL_NEGATIVE ? 1 : -1;
        // The RDP protocol uses 120 units per standard wheel notch
        // (15 degrees of rotation). Dividing by 8 converts to degrees,
        // which we store in pixelDelta as a continuous scroll value.
        auto degrees = axis / 8.0;
        if (flags & PTR_FLAGS_WHEEL) {
            auto event = std::make_shared<QWheelEvent>(position,
                                                       QPointF{},
                                                       QPoint{0, qRound(degrees)},
                                                       QPoint{0, axis},
                                                       Qt::NoButton,
                                                       Qt::KeyboardModifiers{},
                                                       Qt::NoScrollPhase,
                                                       false);
            Q_EMIT inputEvent(event);
        }
        if (flags & PTR_FLAGS_HWHEEL) {
            auto event = std::make_shared<QWheelEvent>(position,
                                                       QPointF{},
                                                       QPoint{qRound(-degrees), 0},
                                                       QPoint{-axis, 0},
                                                       Qt::NoButton,
                                                       Qt::KeyboardModifiers{},
                                                       Qt::NoScrollPhase,
                                                       false);
            Q_EMIT inputEvent(event);
        }
        return true;
    }

    std::shared_ptr<QMouseEvent> event;
    if (flags & PTR_FLAGS_DOWN) {
        event = std::make_shared<QMouseEvent>(QEvent::MouseButtonPress, position, QPointF{}, button, button, Qt::NoModifier);
    } else if (button != Qt::NoButton) {
        event = std::make_shared<QMouseEvent>(QEvent::MouseButtonRelease, position, QPointF{}, button, button, Qt::NoModifier);
    } else if (flags & PTR_FLAGS_MOVE) {
        event = std::make_shared<QMouseEvent>(QEvent::MouseMove, position, QPointF{}, button, button, Qt::NoModifier);
    } else {
        return true;
    }
    Q_EMIT inputEvent(event);

    return true;
}

bool InputHandler::extendedMouseEvent(uint16_t x, uint16_t y, uint16_t flags)
{
    if (!d->session || !d->session->videoStream()) {
        return true;
    }
    if (flags & PTR_FLAGS_MOVE) {
        mouseEvent(x, y, PTR_FLAGS_MOVE);
    }

    Qt::MouseButton button = Qt::NoButton;
    if (flags & PTR_XFLAGS_BUTTON1) {
        button = Qt::BackButton;
    } else if (flags & PTR_XFLAGS_BUTTON2) {
        button = Qt::ForwardButton;
    } else {
        return true;
    }

    const QPointF position = d->session->videoStream()->mapInput(QPointF(x, y));
    d->lastMousePosition = position;
    std::shared_ptr<QMouseEvent> event;
    if (flags & PTR_XFLAGS_DOWN) {
        event = std::make_shared<QMouseEvent>(QEvent::MouseButtonPress, position, QPointF{}, button, button, Qt::KeyboardModifiers{});
    } else {
        event = std::make_shared<QMouseEvent>(QEvent::MouseButtonRelease, position, QPointF{}, button, button, Qt::KeyboardModifiers{});
    }
    Q_EMIT inputEvent(event);

    return true;
}

bool InputHandler::keyboardEvent(uint16_t code, uint16_t flags)
{
    if (flags & KBD_FLAGS_EXTENDED1) {
        // Pause/Break uses E1 prefix (scancode 0x1D -> VK_PAUSE).
        if (code == 0x1D) {
            const quint32 pauseCode = GetKeycodeFromVirtualKeyCode(VK_PAUSE, WINPR_KEYCODE_TYPE_EVDEV);
            if (pauseCode != 0) {
                auto type = (flags & KBD_FLAGS_RELEASE) ? QEvent::KeyRelease : QEvent::KeyPress;
                Q_EMIT inputEvent(std::make_shared<QKeyEvent>(type, 0, Qt::KeyboardModifiers{}, pauseCode, 0, 0));
            }
        }
        return true;
    }

    auto virtualCode = GetVirtualKeyCodeFromVirtualScanCode((flags & KBD_FLAGS_EXTENDED) ? (code | KBDEXT) : code, 4);
    virtualCode = (flags & KBD_FLAGS_EXTENDED) ? (virtualCode | KBDEXT) : virtualCode;

    quint32 keycode = GetKeycodeFromVirtualKeyCode(virtualCode, WINPR_KEYCODE_TYPE_EVDEV);
    if (keycode == 0) {
        return true;
    }

    auto type = (flags & KBD_FLAGS_RELEASE) ? QEvent::KeyRelease : QEvent::KeyPress;

    auto event = std::make_shared<QKeyEvent>(type, 0, Qt::KeyboardModifiers{}, keycode, 0, 0);
    Q_EMIT inputEvent(event);

    return true;
}

bool InputHandler::unicodeKeyboardEvent(uint16_t code, uint16_t flags)
{
    const bool isRelease = (flags & KBD_FLAGS_RELEASE) != 0;
    const QChar ch(code);
    uint32_t codepoint = 0;

    if (ch.isHighSurrogate()) {
        if (!isRelease) {
            d->pendingHighSurrogate = code;
        }
        return true;
    }
    if (ch.isLowSurrogate()) {
        if (d->pendingHighSurrogate != 0) {
            codepoint = QChar::surrogateToUcs4(d->pendingHighSurrogate, code);
            if (isRelease) {
                d->pendingHighSurrogate = 0;
            }
        } else {
            return true;
        }
    } else {
        d->pendingHighSurrogate = 0;
        codepoint = code;
    }

    auto keysym = xkb_utf32_to_keysym(codepoint);
    if (!keysym) {
        return true;
    }

    auto type = isRelease ? QEvent::KeyRelease : QEvent::KeyPress;

    auto event = std::make_shared<QKeyEvent>(type, 0, Qt::KeyboardModifiers{}, 0, keysym, 0);
    Q_EMIT inputEvent(event);

    return true;
}

}

#include "moc_InputHandler.cpp"
