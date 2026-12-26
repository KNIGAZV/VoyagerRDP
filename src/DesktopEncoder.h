// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QByteArray>
#include <QDebug>
#include <QImage>
#include <QRect>
#include <QSize>
#include <QString>

#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

class DesktopEncoder
{
public:
    struct Config {
        QSize size;
        int fps = 60;
        int bitrate = 20000000;
        int gopSize = 120;
        bool rgbaOrder = false; // true = RGBA8888 (KWin PipeWire), false = BGRX (QImage::Format_RGB32)
    };

    struct Encoded {
        QByteArray annexB;
        bool keyFrame = false;
    };

    DesktopEncoder() = default;
    ~DesktopEncoder() = default;
    DesktopEncoder(const DesktopEncoder &) = delete;
    DesktopEncoder &operator=(const DesktopEncoder &) = delete;

    static bool isRgbaFormat(QImage::Format fmt)
    {
        return fmt == QImage::Format_RGBA8888 ||
               fmt == QImage::Format_RGBA8888_Premultiplied ||
               fmt == QImage::Format_RGBX8888;
    }

    static bool isBgrxFormat(QImage::Format fmt)
    {
        return fmt == QImage::Format_RGB32 ||
               fmt == QImage::Format_ARGB32 ||
               fmt == QImage::Format_ARGB32_Premultiplied;
    }

    bool open(const Config &config, bool hardware)
    {
        close();
        m_error.clear();

        if (!validateConfig(config)) {
            return false;
        }

        const AVCodec *codec = avcodec_find_encoder_by_name(hardware ? "h264_nvenc" : "libx264");
        if (!codec) {
            return fail(QStringLiteral("H.264 encoder not available"));
        }

        m_codec.reset(avcodec_alloc_context3(codec));
        if (!m_codec) {
            return fail(QStringLiteral("could not allocate AVCodecContext"));
        }

        m_rgbaOrder = config.rgbaOrder;
        configureCodec(config, hardware);
        configureRateControl(config.bitrate, hardware);

        const int ret = avcodec_open2(m_codec.get(), codec, nullptr);
        if (ret < 0) {
            setError(QStringLiteral("avcodec_open2(H.264): ") + ffError(ret));
            close();
            return false;
        }

        if (!hardware && !setupScaler(config.size)) {
            close();
            return false;
        }

        m_pts = 0;
        return true;
    }

    void close()
    {
        m_hwFrame.reset();
        m_swFrame.reset();
        m_packet.reset();
        m_sws.reset();
        m_codec.reset();
        m_pts = 0;
    }

    double lastSwsMs() const { return m_lastSwsMs; }
    double lastEncodeMs() const { return m_lastEncodeMs; }

    bool rgbaOrder() const { return m_rgbaOrder; }

    std::optional<Encoded> encode(const QImage &image, bool forceKeyFrame = false, const QRect &srcRect = {})
    {
        if (!m_codec) {
            return failOptional(QStringLiteral("encoder is not open"));
        }

        const QRect roi = srcRect.isValid() ? srcRect : QRect(0, 0, image.width(), image.height());
        if (image.isNull() || roi.size() != QSize(m_codec->width, m_codec->height) ||
            roi.x() < 0 || roi.y() < 0 || roi.right() >= image.width() || roi.bottom() >= image.height()) {
            return failOptional(QStringLiteral("QImage/ROI size does not match encoder size"));
        }

        const bool formatMatches = m_rgbaOrder ? isRgbaFormat(image.format()) : isBgrxFormat(image.format());
        if (!formatMatches) {
            return failOptional(QStringLiteral("QImage pixel order does not match encoder"));
        }

        const uint8_t *roiPtr = image.constScanLine(roi.y()) + size_t(roi.x()) * 4;
        const int roiStride = int(image.bytesPerLine());

        m_lastSwsMs = 0.0;
        AVFrame *framePtr = prepareFrame(roiPtr, roiStride, roi);
        if (!framePtr) {
            return std::nullopt;
        }

        const auto tEncode0 = Clock::now();
        framePtr->pts = m_pts++;
        if (forceKeyFrame) {
            framePtr->pict_type = AV_PICTURE_TYPE_I;
            framePtr->flags |= AV_FRAME_FLAG_KEY;
        } else {
            framePtr->pict_type = AV_PICTURE_TYPE_NONE;
            framePtr->flags &= ~AV_FRAME_FLAG_KEY;
        }

        if (!m_packet) {
            m_packet.reset(av_packet_alloc());
            if (!m_packet) {
                return failOptional(QStringLiteral("could not allocate AVPacket"));
            }
        }

        Encoded result;
        AVPacket *packet = m_packet.get();
        auto drainPackets = [&](Encoded &out) -> bool {
            int r = 0;
            while ((r = avcodec_receive_packet(m_codec.get(), packet)) >= 0) {
                if (!isAnnexB(packet)) {
                    av_packet_unref(packet);
                    setError(QStringLiteral("encoder returned a non-Annex-B packet"));
                    return false;
                }
                out.annexB.append(reinterpret_cast<const char *>(packet->data), packet->size);
                out.keyFrame = out.keyFrame || (packet->flags & AV_PKT_FLAG_KEY);
                av_packet_unref(packet);
            }
            if (r != AVERROR(EAGAIN) && r != AVERROR_EOF) {
                setError(QStringLiteral("avcodec_receive_packet: ") + ffError(r));
                return false;
            }
            return true;
        };

        int ret = avcodec_send_frame(m_codec.get(), framePtr);
        if (ret == AVERROR(EAGAIN)) {
            if (!drainPackets(result)) {
                return std::nullopt;
            }
            ret = avcodec_send_frame(m_codec.get(), framePtr);
        }
        if (ret < 0) {
            return failOptional(QStringLiteral("avcodec_send_frame: ") + ffError(ret));
        }
        if (!drainPackets(result)) {
            return std::nullopt;
        }
        m_lastEncodeMs = std::chrono::duration<double, std::milli>(Clock::now() - tEncode0).count();
        return result;
    }

    QString error() const { return m_error; }

private:
    using Clock = std::chrono::steady_clock;

    struct CodecDeleter { void operator()(AVCodecContext *p) const { avcodec_free_context(&p); } };
    struct FrameDeleter { void operator()(AVFrame *p) const { av_frame_free(&p); } };
    struct PacketDeleter { void operator()(AVPacket *p) const { av_packet_free(&p); } };
    struct SwsDeleter { void operator()(SwsContext *p) const { sws_freeContext(p); } };

    static QString ffError(int error)
    {
        char text[AV_ERROR_MAX_STRING_SIZE] = {};
        av_strerror(error, text, sizeof(text));
        return QString::fromLatin1(text);
    }

    static bool isAnnexB(const AVPacket *packet)
    {
        const uint8_t *p = packet->data;
        const int n = packet->size;
        return n >= 4 && p[0] == 0 && p[1] == 0 &&
               (p[2] == 1 || (p[2] == 0 && p[3] == 1));
    }

    void setError(const QString &message) { m_error = message; }
    bool fail(const QString &message)
    {
        setError(message);
        return false;
    }
    std::nullopt_t failOptional(const QString &message)
    {
        setError(message);
        return std::nullopt;
    }
    AVFrame *failFrame(const QString &message)
    {
        setError(message);
        return nullptr;
    }

    bool validateConfig(const Config &config)
    {
        const int w = config.size.width();
        const int h = config.size.height();
        if (w <= 0 || h <= 0 || (w & 1) || (h & 1)) {
            return fail(QStringLiteral("H.264 needs positive even dimensions"));
        }
        if (config.fps <= 0 || config.bitrate <= 0) {
            return fail(QStringLiteral("invalid fps or bitrate"));
        }
        return true;
    }

    void configureCodec(const Config &config, bool hardware)
    {
        m_codec->width = config.size.width();
        m_codec->height = config.size.height();
        m_codec->pix_fmt = hardware ? (m_rgbaOrder ? AV_PIX_FMT_RGB0 : AV_PIX_FMT_BGR0) : AV_PIX_FMT_NV12;
        m_codec->time_base = AVRational{1, config.fps};
        m_codec->framerate = AVRational{config.fps, 1};
        m_codec->gop_size = config.gopSize;
        m_codec->max_b_frames = 0;
        m_codec->flags |= AV_CODEC_FLAG_LOW_DELAY;
        m_codec->profile = AV_PROFILE_H264_BASELINE;
        if (hardware) {
            m_codec->thread_count = 2;
        } else {
            const unsigned hwThreads = std::thread::hardware_concurrency();
            m_codec->thread_count = int(std::clamp(hwThreads ? hwThreads : 2u, 2u, 4u));
        }
    }

    void setCodecOpt(const char *name, const char *value)
    {
        const int ret = av_opt_set(m_codec->priv_data, name, value, 0);
        if (ret < 0) {
            qWarning() << "DesktopEncoder: av_opt_set(" << name << "=" << value << ") failed:" << ffError(ret);
        }
    }

    void configureRateControl(int bitrate, bool hardware)
    {
        m_codec->bit_rate = 0;
        m_codec->rc_max_rate = bitrate;
        if (hardware) {
            m_codec->rc_buffer_size = std::max(bitrate / 5, 2000000);
            setCodecOpt("preset", "p1");
            setCodecOpt("tune", "ull");
            setCodecOpt("rc", "vbr");
            const QByteArray cq = qEnvironmentVariable("KRDP_NVENC_CQ", QStringLiteral("24")).toLatin1();
            setCodecOpt("cq", cq.constData());
            setCodecOpt("zerolatency", "1");
            setCodecOpt("delay", "0");
            setCodecOpt("forced-idr", "1");
            setCodecOpt("spatial-aq", "0");
            setCodecOpt("temporal-aq", "0");
        } else {
            m_codec->rc_buffer_size = std::max(bitrate / 2, 2000000);
            const QByteArray crf = qEnvironmentVariable("KRDP_X264_CRF", QStringLiteral("24")).toLatin1();
            setCodecOpt("preset", "ultrafast");
            setCodecOpt("tune", "zerolatency");
            setCodecOpt("crf", crf.constData());
            setCodecOpt("x264-params", "repeat-headers=1:annexb=1");
        }
    }

    bool setupScaler(QSize size)
    {
        const AVPixelFormat srcFmt = m_rgbaOrder ? AV_PIX_FMT_RGBA : AV_PIX_FMT_BGRA;
        m_sws.reset(sws_getContext(size.width(), size.height(), srcFmt, size.width(), size.height(), AV_PIX_FMT_NV12,
                                  SWS_POINT, nullptr, nullptr, nullptr));
        if (!m_sws) {
            return fail(QStringLiteral("could not create RGB -> NV12 swscale context"));
        }
        return true;
    }

    AVFrame *prepareFrame(const uint8_t *roiPtr, int roiStride, const QRect &roi)
    {
        if (m_codec->pix_fmt == AV_PIX_FMT_BGR0 || m_codec->pix_fmt == AV_PIX_FMT_RGB0) {
            if (!m_hwFrame) {
                m_hwFrame.reset(av_frame_alloc());
                if (!m_hwFrame) {
                    return failFrame(QStringLiteral("could not allocate AVFrame"));
                }
            }
            av_frame_unref(m_hwFrame.get());
            m_hwFrame->format = m_codec->pix_fmt;
            m_hwFrame->width = m_codec->width;
            m_hwFrame->height = m_codec->height;
            m_hwFrame->data[0] = const_cast<uint8_t *>(roiPtr);
            m_hwFrame->linesize[0] = roiStride;
            return m_hwFrame.get();
        }

        if (!m_swFrame) {
            m_swFrame.reset(av_frame_alloc());
            if (!m_swFrame) {
                return failFrame(QStringLiteral("could not allocate AVFrame"));
            }
            m_swFrame->format = m_codec->pix_fmt;
            m_swFrame->width = m_codec->width;
            m_swFrame->height = m_codec->height;
            const int ret = av_frame_get_buffer(m_swFrame.get(), 32);
            if (ret < 0) {
                m_swFrame.reset();
                setError(ffError(ret));
                return nullptr;
            }
        }

        const int ret = av_frame_make_writable(m_swFrame.get());
        if (ret < 0) {
            setError(ffError(ret));
            return nullptr;
        }

        const auto tSws0 = Clock::now();
        const uint8_t *srcData[4] = {roiPtr, nullptr, nullptr, nullptr};
        int srcStride[4] = {roiStride, 0, 0, 0};
        if (sws_scale(m_sws.get(), srcData, srcStride, 0, roi.height(), m_swFrame->data, m_swFrame->linesize) != roi.height()) {
            return failFrame(QStringLiteral("conversion failed"));
        }
        m_lastSwsMs = std::chrono::duration<double, std::milli>(Clock::now() - tSws0).count();
        return m_swFrame.get();
    }

    std::unique_ptr<AVCodecContext, CodecDeleter> m_codec;
    std::unique_ptr<SwsContext, SwsDeleter> m_sws;
    std::unique_ptr<AVFrame, FrameDeleter> m_hwFrame;
    std::unique_ptr<AVFrame, FrameDeleter> m_swFrame;
    std::unique_ptr<AVPacket, PacketDeleter> m_packet;
    double m_lastSwsMs = 0.0;
    double m_lastEncodeMs = 0.0;
    qint64 m_pts = 0;
    bool m_rgbaOrder = false;
    QString m_error;
};
