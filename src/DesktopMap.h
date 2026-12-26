// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <QImage>
#include <QPainter>
#include <QList>
#include <QRect>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace KRdp {
// Screens are matched in spatial order (left-to-right, top-to-bottom) so
// dragging windows and moving the cursor across monitor edges always matches
// the physical layout on both sides. wireMonitors preserves the client primary
// origin at (0,0) as required by MS-RDPEGFX / TS_MONITOR_DEF.
class DesktopMap {
public:
    QList<QRect> source, target, wireMonitors;
    QRect desktop, canvas;
    int primaryTarget = 0;

    static bool valid(const QList<QRect> &list)
    {
        if (list.isEmpty() || list.size() > 2) return false;
        QRect bounds;
        for (const QRect &r : list) {
            if (r.isEmpty() || r.width() > 8192 || r.height() > 8192 ||
                qAbs(qint64(r.x())) > 16384 || qAbs(qint64(r.y())) > 16384)
                return false;
            bounds |= r;
        }
        if (bounds.width() > 8192 || bounds.height() > 4320 || qint64(bounds.width()) * bounds.height() > 16777216) return false;
        return list.size() < 2 || !list[0].intersects(list[1]);
    }

    static DesktopMap make(const QList<QRect> &screens, const QList<QRect> &client, int clientPrimary = 0)
    {
        DesktopMap m;
        if (!valid(screens)) return m;
        for (const QRect &r : screens) m.desktop |= r;

        m.source = screens;
        std::sort(m.source.begin(), m.source.end(), spatialLess);

        if (client.size() == screens.size() && valid(client)) {
            QList<QPair<QRect, bool>> tagged;
            tagged.reserve(client.size());
            for (int i = 0; i < client.size(); ++i) {
                tagged.append({client[i], i == clientPrimary});
            }
            std::sort(tagged.begin(), tagged.end(), [](const auto &a, const auto &b) {
                return spatialLess(a.first, b.first);
            });
            for (int i = 0; i < tagged.size(); ++i) {
                m.target.append(tagged[i].first);
                if (tagged[i].second) m.primaryTarget = i;
            }
        } else {
            // Single-screen clients get m.desktop (or the virtual monitor frame), keeping even dimensions for YUV420/RFX.
            m.source = {m.desktop};
            QRect evenTarget = m.desktop;
            if (evenTarget.width() > 2 && (evenTarget.width() & 1)) evenTarget.setWidth(evenTarget.width() - 1);
            if (evenTarget.height() > 2 && (evenTarget.height() & 1)) evenTarget.setHeight(evenTarget.height() - 1);
            m.target = {evenTarget};
            m.primaryTarget = 0;
        }

        for (const QRect &r : m.target) m.canvas |= r;
        const QPoint primaryOrigin = m.target[m.primaryTarget].topLeft();
        for (const QRect &r : m.target) {
            m.wireMonitors.append(r.translated(-primaryOrigin));
        }
        for (QRect &r : m.target) r.translate(-m.canvas.topLeft());
        m.canvas.moveTo(0, 0);
        return m;
    }

    QPointF input(QPointF p) const
    {
        double best = std::numeric_limits<double>::max();
        QPointF result;
        for (int i = 0; i < target.size(); ++i) {
            const QRect &t = target[i];
            const QRect &s = source[i];
            double x = std::clamp(p.x() - t.x(), 0., double(t.width() - 1));
            double y = std::clamp(p.y() - t.y(), 0., double(t.height() - 1));
            double dx = p.x() - t.x() - x, dy = p.y() - t.y() - y;
            if (dx * dx + dy * dy >= best) continue;
            best = dx * dx + dy * dy;
            result = {s.x() + x * (s.width() - 1) / std::max(1, t.width() - 1),
                      s.y() + y * (s.height() - 1) / std::max(1, t.height() - 1)};
        }
        return result;
    }

    struct RenderCache {
        QImage buffer;
        QList<QRect> lastTarget;
        struct MapLut {
            int sw = 0, sh = 0, dw = 0, dh = 0;
            std::vector<int> xMap;
            std::vector<int> yMap;
        };
        MapLut luts[2];
    };

    const QImage &renderInto(const QImage &frame, RenderCache &cache) const
    {
        static const QImage empty;
        if (frame.isNull() || canvas.isEmpty()) return empty;

        QSize size = canvas.size();
        size += QSize(size.width() & 1, size.height() & 1);

        const bool bgrx = isBgrxFormat(frame.format());
        const bool rgba = isRgbaFormat(frame.format());
        if ((bgrx || rgba) && frame.size() == size && canUseFrameDirectly(frame)) {
            return frame;
        }

        const QImage::Format targetFmt = rgba ? QImage::Format_RGBA8888_Premultiplied : QImage::Format_RGB32;
        if (cache.buffer.size() != size || cache.buffer.format() != targetFmt || cache.lastTarget != target) {
            if (cache.buffer.size() != size || cache.buffer.format() != targetFmt) {
                cache.buffer = QImage(size, targetFmt);
            }
            cache.buffer.fill(Qt::black);
            cache.lastTarget = target;
        }

        const QImage converted = (bgrx || rgba) ? QImage() : frame.convertToFormat(QImage::Format_RGB32);
        const QImage &srcImg = (bgrx || rgba) ? frame : converted;

        const double sx = double(srcImg.width()) / desktop.width();
        const double sy = double(srcImg.height()) / desktop.height();
        const bool smooth = !qEnvironmentVariableIsSet("KRDP_FAST_SCALE");

        for (int i = 0; i < source.size(); ++i) {
            const QRect r = source[i].translated(-desktop.topLeft());
            const int srcX = std::clamp(int(std::lround(r.x() * sx)), 0, srcImg.width() - 1);
            const int srcY = std::clamp(int(std::lround(r.y() * sy)), 0, srcImg.height() - 1);
            const int srcW = std::clamp(int(std::lround(r.width() * sx)), 1, srcImg.width() - srcX);
            const int srcH = std::clamp(int(std::lround(r.height() * sy)), 1, srcImg.height() - srcY);
            const QRect dst = target[i];

            if (srcW == dst.width() && srcH == dst.height()) {
                copyRows(srcImg, srcX, srcY, dst, cache.buffer);
            } else if (smooth) {
                drawSmooth(cache.buffer, srcImg, QRect(srcX, srcY, srcW, srcH), dst);
            } else {
                drawNearest(cache.buffer, srcImg, srcX, srcY, srcW, srcH, dst, cache.luts[i]);
            }
        }
        return cache.buffer;
    }

    QImage render(const QImage &frame) const
    {
        RenderCache cache;
        return renderInto(frame, cache).copy();
    }

private:
    static bool spatialLess(const QRect &a, const QRect &b)
    {
        return a.x() != b.x() ? a.x() < b.x() : a.y() < b.y();
    }

    static bool isBgrxFormat(QImage::Format fmt)
    {
        return fmt == QImage::Format_RGB32 ||
               fmt == QImage::Format_ARGB32 ||
               fmt == QImage::Format_ARGB32_Premultiplied;
    }

    static bool isRgbaFormat(QImage::Format fmt)
    {
        return fmt == QImage::Format_RGBA8888 ||
               fmt == QImage::Format_RGBA8888_Premultiplied ||
               fmt == QImage::Format_RGBX8888;
    }

    bool canUseFrameDirectly(const QImage &frame) const
    {
        if (source.size() == 1) return true;
        if (frame.size() != desktop.size()) return false;
        for (int i = 0; i < source.size(); ++i) {
            if (source[i].translated(-desktop.topLeft()) != target[i]) return false;
        }
        return true;
    }

    static void copyRows(const QImage &src, int srcX, int srcY, const QRect &dst, QImage &out)
    {
        const size_t rowBytes = size_t(dst.width()) * 4;
        for (int row = 0; row < dst.height(); ++row) {
            const uint8_t *sptr = src.constScanLine(srcY + row) + srcX * 4;
            uint8_t *dptr = out.scanLine(dst.y() + row) + dst.x() * 4;
            std::memcpy(dptr, sptr, rowBytes);
        }
    }

    static void drawSmooth(QImage &out, const QImage &src, const QRect &srcRect, const QRect &dst)
    {
        QPainter paint(&out);
        paint.setCompositionMode(QPainter::CompositionMode_Source);
        paint.setRenderHint(QPainter::SmoothPixmapTransform, true);
        paint.drawImage(QRectF(dst), src, QRectF(srcRect));
    }

    static void drawNearest(QImage &out, const QImage &src, int srcX, int srcY, int srcW, int srcH,
                            const QRect &dst, RenderCache::MapLut &lut)
    {
        if (lut.sw != srcW || lut.sh != srcH || lut.dw != dst.width() || lut.dh != dst.height()) {
            lut.sw = srcW;
            lut.sh = srcH;
            lut.dw = dst.width();
            lut.dh = dst.height();
            lut.xMap.resize(dst.width());
            lut.yMap.resize(dst.height());
            for (int x = 0; x < dst.width(); ++x) {
                lut.xMap[x] = (x * srcW) / dst.width();
            }
            for (int y = 0; y < dst.height(); ++y) {
                lut.yMap[y] = (y * srcH) / dst.height();
            }
        }
        const int *xm = lut.xMap.data();
        const int dw = dst.width();
        for (int row = 0; row < dst.height(); ++row) {
            const auto *srow = reinterpret_cast<const uint32_t *>(src.constScanLine(srcY + lut.yMap[row])) + srcX;
            auto *drow = reinterpret_cast<uint32_t *>(out.scanLine(dst.y() + row)) + dst.x();
            for (int x = 0; x < dw; ++x) {
                drow[x] = srow[xm[x]];
            }
        }
    }
};
}
