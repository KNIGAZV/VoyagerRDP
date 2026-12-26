// SPDX-FileCopyrightText: 2023 Arjen Hiemstra <ahiemstra@heimr.nl>
//
// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "Cursor.h"

#include <algorithm>
#include <QHash>

#include <freerdp/freerdp.h>
#include <freerdp/peer.h>

#include "RdpConnection.h"

using namespace KRdp;

static QByteArray createXorMask(const QImage &image)
{
    auto converted = image.convertToFormat(QImage::Format_ARGB32);
    if (converted.isNull()) {
        return {};
    }
    converted.mirror(false, true);
    converted.rgbSwap();
    return QByteArray(reinterpret_cast<char *>(converted.bits()), converted.sizeInBytes());
}

bool Cursor::CursorUpdate::operator==(const Cursor::CursorUpdate &other) const
{
    return hotspot == other.hotspot && image == other.image;
}

class KRDP_NO_EXPORT Cursor::Private
{
public:
    RdpConnection *session;

    CursorType cursorType = CursorType::Hidden;
    bool sentAndroidDefault = false;

    std::optional<uint32_t> lastUsedCursorId;

    QHash<uint32_t, CursorUpdate> cursorCache;
};

Cursor::Cursor(RdpConnection *session)
    : QObject(nullptr)
    , d(std::make_unique<Private>())
{
    d->session = session;
}

Cursor::~Cursor()
{
}

void Cursor::update(const Cursor::CursorUpdate &update)
{
    if (d->session->state() != RdpConnection::State::Streaming) {
        return;
    }

    auto *context = d->session->rdpPeerContext();
    if (!context || !context->settings) {
        return;
    }

    // Android Windows App renders a crisp zero-latency local cursor arrow in Mouse Pointer mode
    // when using SYSPTR_DEFAULT, whereas 32-bit PointerNew with empty AND-mask can render invisible.
    if (freerdp_settings_get_uint32(context->settings, FreeRDP_OsMajorType) == OSMAJORTYPE_ANDROID) {
        if (!d->sentAndroidDefault) {
            d->sentAndroidDefault = true;
            setCursorType(CursorType::SystemDefault);
        }
        return;
    }

    // Ignore updates with no image
    if (update.image.isNull()) {
        return;
    }

    auto image = update.image;
    if (image.width() <= 0 || image.height() <= 0) {
        return;
    }

    // RDP cannot handle cursor images larger than 384x384 px. If we get such an
    // image, discard it and use the system default cursor instead.
    if (image.width() > 384 || image.height() > 384) {
        setCursorType(CursorType::SystemDefault);
        return;
    }

    auto *updatePointer = context->update ? context->update->pointer : nullptr;
    if (!updatePointer) {
        return;
    }

    const bool isLarge = !(image.width() < 96 && image.height() < 96);
    if (isLarge && freerdp_settings_get_uint32(context->settings, FreeRDP_LargePointerFlag) == 0) {
        setCursorType(CursorType::SystemDefault);
        return;
    }

    // Show a bitmap image for the cursor.
    setCursorType(CursorType::Image);

    const auto now = std::chrono::steady_clock::now();
    const auto cacheLimit = freerdp_settings_get_uint32(context->settings, FreeRDP_PointerCacheSize);

    if (cacheLimit > 0) {
        // If we're already showing it, simply update the last used timestamp and
        // do nothing else.
        if (d->lastUsedCursorId) {
            auto lastUsed = d->cursorCache.find(*d->lastUsedCursorId);
            if (lastUsed != d->cursorCache.end() && *lastUsed == update) {
                lastUsed->lastUsed = now;
                return;
            }
        }

        // Cursor images are cached. Check to see if the newly requested cursor is
        // already in the cache, and if so, mark that as the current cursor.
        auto itr = std::find_if(d->cursorCache.begin(), d->cursorCache.end(), [&update](const CursorUpdate &cached) {
            return update == cached;
        });
        if (itr != d->cursorCache.end()) {
            if (!updatePointer->PointerCached) {
                return;
            }
            POINTER_CACHED_UPDATE pointerCachedUpdate{};
            pointerCachedUpdate.cacheIndex = itr->cacheId;
            if (updatePointer->PointerCached(context, &pointerCachedUpdate)) {
                d->lastUsedCursorId = itr->cacheId;
                itr->lastUsed = now;
            }
            return;
        }
    }

    auto xorMask = createXorMask(image);
    if (xorMask.isEmpty()) {
        return;
    }

    // We have a completely new cursor, let's add the required metadata for the
    // cache.
    CursorUpdate newCursor;
    newCursor.hotspot = QPoint(std::clamp(update.hotspot.x(), 0, image.width() - 1),
                               std::clamp(update.hotspot.y(), 0, image.height() - 1));
    newCursor.image = image;
    newCursor.cacheId = (cacheLimit > 0) ? static_cast<uint32_t>(d->cursorCache.size()) : 0u;
    newCursor.lastUsed = now;

    // Evict least recently used cursor from the cache if it has grown too large.
    if (cacheLimit > 0 && static_cast<uint32_t>(d->cursorCache.size()) >= cacheLimit) {
        auto lru = std::min_element(d->cursorCache.cbegin(), d->cursorCache.cend(), [](const CursorUpdate &first, const CursorUpdate &second) {
            return first.lastUsed < second.lastUsed;
        });
        newCursor.cacheId = lru->cacheId;
        d->cursorCache.erase(lru);
    }

    BOOL sent = FALSE;
    if (!isLarge) {
        if (!updatePointer->PointerNew) {
            return;
        }
        POINTER_NEW_UPDATE pointerNewUpdate{};
        pointerNewUpdate.xorBpp = 32;
        auto &colorUpdate = pointerNewUpdate.colorPtrAttr;
        colorUpdate.cacheIndex = newCursor.cacheId;
        colorUpdate.hotSpotX = static_cast<uint16_t>(newCursor.hotspot.x());
        colorUpdate.hotSpotY = static_cast<uint16_t>(newCursor.hotspot.y());
        colorUpdate.width = static_cast<uint16_t>(newCursor.image.width());
        colorUpdate.height = static_cast<uint16_t>(newCursor.image.height());
        colorUpdate.lengthAndMask = 0;
        colorUpdate.andMaskData = nullptr;
        colorUpdate.lengthXorMask = static_cast<uint32_t>(xorMask.size());
        colorUpdate.xorMaskData = reinterpret_cast<BYTE *>(xorMask.data());
        sent = updatePointer->PointerNew(context, &pointerNewUpdate);
    } else {
        if (!updatePointer->PointerLarge) {
            setCursorType(CursorType::SystemDefault);
            return;
        }
        POINTER_LARGE_UPDATE pointerLargeUpdate{};
        pointerLargeUpdate.xorBpp = 32;
        pointerLargeUpdate.cacheIndex = newCursor.cacheId;
        pointerLargeUpdate.hotSpotX = static_cast<uint16_t>(newCursor.hotspot.x());
        pointerLargeUpdate.hotSpotY = static_cast<uint16_t>(newCursor.hotspot.y());
        pointerLargeUpdate.width = static_cast<uint16_t>(newCursor.image.width());
        pointerLargeUpdate.height = static_cast<uint16_t>(newCursor.image.height());
        pointerLargeUpdate.lengthAndMask = 0;
        pointerLargeUpdate.andMaskData = nullptr;
        pointerLargeUpdate.lengthXorMask = static_cast<uint32_t>(xorMask.size());
        pointerLargeUpdate.xorMaskData = reinterpret_cast<BYTE *>(xorMask.data());
        sent = updatePointer->PointerLarge(context, &pointerLargeUpdate);
    }

    if (!sent) {
        return;
    }

    if (cacheLimit > 0 && updatePointer->PointerCached) {
        POINTER_CACHED_UPDATE pointerCachedUpdate{};
        pointerCachedUpdate.cacheIndex = newCursor.cacheId;
        if (updatePointer->PointerCached(context, &pointerCachedUpdate)) {
            d->cursorCache.insert(newCursor.cacheId, newCursor);
            d->lastUsedCursorId = newCursor.cacheId;
        }
    }
}

void Cursor::setCursorType(Cursor::CursorType type)
{
    if (d->cursorType == type) {
        return;
    }

    d->cursorType = type;

    if (type != CursorType::Image) {
        d->lastUsedCursorId.reset();
        auto *context = d->session->rdpPeerContext();
        auto *updatePointer = context && context->update ? context->update->pointer : nullptr;
        if (!updatePointer || !updatePointer->PointerSystem) {
            return;
        }
        POINTER_SYSTEM_UPDATE pointerSystemUpdate{};
        pointerSystemUpdate.type = type == CursorType::Hidden ? SYSPTR_NULL : SYSPTR_DEFAULT;
        updatePointer->PointerSystem(context, &pointerSystemUpdate);
    }
}

#include "moc_Cursor.cpp"
