// SPDX-FileCopyrightText: 2024 Akseli Lahtinen <akselmo@akselmo.dev>
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Clipboard.h"

#include <atomic>
#include <cstring>
#include <limits>
#include <mutex>
#include <vector>

#include <freerdp/freerdp.h>
#include <freerdp/peer.h>
#include <freerdp/server/cliprdr.h>

#include "PeerContext_p.h"
#include "RdpConnection.h"

#include "krdp_logging.h"

using namespace Qt::StringLiterals;

namespace KRdp
{

namespace
{
constexpr uint32_t kMaxClipboardBytes = 16u * 1024u * 1024u;
}

class KRDP_NO_EXPORT Clipboard::Private
{
public:
    using CliprdrServerContextPtr = std::unique_ptr<CliprdrServerContext, decltype(&cliprdr_server_context_free)>;

    Private(Clipboard *qq)
        : q(qq)
    {
    }

    Clipboard *q;

    uint32_t onClientFormatList(const CLIPRDR_FORMAT_LIST *formatList);
    uint32_t onClientFormatListResponse(const CLIPRDR_FORMAT_LIST_RESPONSE *formatListResponse);
    uint32_t onClientFormatDataRequest(const CLIPRDR_FORMAT_DATA_REQUEST *formatDataRequest);
    uint32_t onClientFormatDataResponse(const CLIPRDR_FORMAT_DATA_RESPONSE *formatDataResponse);

    RdpConnection *session = nullptr;

    CliprdrServerContextPtr clipContext = CliprdrServerContextPtr(nullptr, cliprdr_server_context_free);

    std::atomic<bool> enabled{false};
    std::atomic<bool> closing{false};
    std::mutex dataMutex;
    std::unique_ptr<const QMimeData> serverData;
    std::unique_ptr<QMimeData> clientData;

    static UINT clientFormatList(CliprdrServerContext *context, const CLIPRDR_FORMAT_LIST *formatList)
    {
        auto *clipboard = context ? reinterpret_cast<Clipboard *>(context->custom) : nullptr;
        if (!clipboard || clipboard->d->closing.load(std::memory_order_acquire) || !clipboard->d->enabled.load(std::memory_order_acquire)) {
            return CHANNEL_RC_OK;
        }
        return clipboard->d->onClientFormatList(formatList);
    }

    static UINT clientFormatListResponse(CliprdrServerContext *context, const CLIPRDR_FORMAT_LIST_RESPONSE *formatListResponse)
    {
        auto *clipboard = context ? reinterpret_cast<Clipboard *>(context->custom) : nullptr;
        if (!clipboard || clipboard->d->closing.load(std::memory_order_acquire) || !clipboard->d->enabled.load(std::memory_order_acquire)) {
            return CHANNEL_RC_OK;
        }
        return clipboard->d->onClientFormatListResponse(formatListResponse);
    }

    static UINT clientFormatDataRequest(CliprdrServerContext *context, const CLIPRDR_FORMAT_DATA_REQUEST *formatDataRequest)
    {
        auto *clipboard = context ? reinterpret_cast<Clipboard *>(context->custom) : nullptr;
        if (!clipboard || clipboard->d->closing.load(std::memory_order_acquire) || !clipboard->d->enabled.load(std::memory_order_acquire)) {
            return CHANNEL_RC_OK;
        }
        return clipboard->d->onClientFormatDataRequest(formatDataRequest);
    }

    static UINT clientFormatDataResponse(CliprdrServerContext *context, const CLIPRDR_FORMAT_DATA_RESPONSE *formatDataResponse)
    {
        auto *clipboard = context ? reinterpret_cast<Clipboard *>(context->custom) : nullptr;
        if (!clipboard || clipboard->d->closing.load(std::memory_order_acquire) || !clipboard->d->enabled.load(std::memory_order_acquire)) {
            return CHANNEL_RC_OK;
        }
        return clipboard->d->onClientFormatDataResponse(formatDataResponse);
    }
};

Clipboard::Clipboard(RdpConnection *session)
    : QObject(nullptr)
    , d(std::make_unique<Private>(this))
{
    d->session = session;
}

Clipboard::~Clipboard()
{
    close();
}

bool Clipboard::initialize()
{
    if (d->clipContext && d->enabled.load(std::memory_order_acquire)) {
        return true;
    }

    auto *peer = d->session ? d->session->rdpPeer() : nullptr;
    if (!peer || !peer->context) {
        qCWarning(KRDP) << "Failed creating Clipboard context";
        return false;
    }

    auto peerContext = reinterpret_cast<PeerContext *>(peer->context);

    d->closing.store(false, std::memory_order_release);
    d->clipContext = Private::CliprdrServerContextPtr{cliprdr_server_context_new(peerContext->virtualChannelManager), cliprdr_server_context_free};
    if (!d->clipContext) {
        qCWarning(KRDP) << "Failed creating Clipboard context";
        return false;
    }

    d->clipContext->useLongFormatNames = TRUE;
    d->clipContext->streamFileClipEnabled = FALSE;
    d->clipContext->fileClipNoFilePaths = FALSE;
    d->clipContext->canLockClipData = FALSE;
    d->clipContext->hasHugeFileSupport = FALSE;

    d->clipContext->custom = this;
    d->clipContext->rdpcontext = d->session->rdpPeer()->context;

    d->clipContext->ClientFormatList = Private::clientFormatList;
    d->clipContext->ClientFormatListResponse = Private::clientFormatListResponse;
    d->clipContext->ClientFormatDataRequest = Private::clientFormatDataRequest;
    d->clipContext->ClientFormatDataResponse = Private::clientFormatDataResponse;

    // returns 0 on success
    // https://pub.freerdp.com/api/server_2cliprdr__main_8c.html#ab4e8a28c6b4371c2a5f34e8716ab1e9e
    if (d->clipContext->Start(d->clipContext.get())) {
        qCWarning(KRDP) << "Could not start Clipboard context";
        d->clipContext.reset();
        return false;
    };

    d->enabled.store(true, std::memory_order_release);

    return true;
}

bool Clipboard::enabled()
{
    return d->enabled.load(std::memory_order_acquire);
}

void Clipboard::close()
{
    d->enabled.store(false, std::memory_order_release);
    d->closing.store(true, std::memory_order_release);

    if (!d->clipContext) {
        return;
    }

    if (d->clipContext->Stop(d->clipContext.get())) {
        qCWarning(KRDP) << "Could not stop Clipboard context";
    }
    d->clipContext.reset();
}

void Clipboard::setServerData(const QMimeData *data)
{
    std::unique_ptr<QMimeData> copy;
    const bool hasText = (data && data->hasText());
    if (hasText) {
        copy = std::make_unique<QMimeData>();
        copy->setText(data->text());
    }

    {
        std::lock_guard lock(d->dataMutex);
        d->serverData = std::move(copy);
    }

    if (hasText) {
        QMetaObject::invokeMethod(this, &Clipboard::sendServerData, Qt::QueuedConnection);
    }
}

std::unique_ptr<QMimeData> Clipboard::getClipboard() const
{
    std::lock_guard lock(d->dataMutex);
    return std::move(d->clientData);
}

void Clipboard::sendServerData()
{
    if (!d->enabled.load(std::memory_order_acquire) || d->closing.load(std::memory_order_acquire) || !d->clipContext) {
        return;
    }

    bool hasText = false;
    {
        std::lock_guard lock(d->dataMutex);
        hasText = (d->serverData && d->serverData->hasText());
    }
    if (!hasText) {
        return;
    }

    CLIPRDR_FORMAT format = {};
    format.formatId = CF_UNICODETEXT;
    format.formatName = nullptr;

    CLIPRDR_FORMAT_LIST formatList = {};
    formatList.common.msgType = CB_FORMAT_LIST;
    formatList.common.msgFlags = 0;
    formatList.numFormats = 1;
    formatList.formats = &format;
    d->clipContext->ServerFormatList(d->clipContext.get(), &formatList);
}

uint32_t Clipboard::Private::onClientFormatList(const CLIPRDR_FORMAT_LIST *formatList)
{
    if (!formatList || !clipContext || closing.load(std::memory_order_acquire) || !enabled.load(std::memory_order_acquire)) {
        return CHANNEL_RC_OK;
    }

    // Acknowledge the client's format list before requesting format data (required by CLIPRDR protocol).
    CLIPRDR_FORMAT_LIST_RESPONSE response = {};
    response.common.msgType = CB_FORMAT_LIST_RESPONSE;
    response.common.msgFlags = CB_RESPONSE_OK;
    clipContext->ServerFormatListResponse(clipContext.get(), &response);

    if (!formatList->formats) {
        return CHANNEL_RC_OK;
    }

    for (uint32_t i = 0; i < formatList->numFormats; ++i) {
        const auto format = formatList->formats[i];

        switch (format.formatId) {
        case CF_TEXT:
        case CF_UNICODETEXT:
        case CF_OEMTEXT: {
            CLIPRDR_FORMAT_DATA_REQUEST formatDataRequest{.common = CLIPRDR_HEADER({.msgType = CB_FORMAT_DATA_REQUEST, .msgFlags = 0, .dataLen = 4}),
                                                          .requestedFormatId = CF_UNICODETEXT};
            clipContext->ServerFormatDataRequest(clipContext.get(), &formatDataRequest);
            return CHANNEL_RC_OK;
        }
        default:
            break;
        }
    }

    return CHANNEL_RC_OK;
}

uint32_t Clipboard::Private::onClientFormatListResponse(const CLIPRDR_FORMAT_LIST_RESPONSE *formatListResponse)
{
    Q_UNUSED(formatListResponse);
    return CHANNEL_RC_OK;
}

uint32_t Clipboard::Private::onClientFormatDataRequest(const CLIPRDR_FORMAT_DATA_REQUEST *formatDataRequest)
{
    if (!formatDataRequest || !clipContext || closing.load(std::memory_order_acquire) || !enabled.load(std::memory_order_acquire)) {
        return CHANNEL_RC_OK;
    }

    bool hasText = false;
    QString text;
    if (formatDataRequest->requestedFormatId == CF_UNICODETEXT) {
        std::lock_guard lock(dataMutex);
        if (serverData && serverData->hasText()) {
            text = serverData->text();
            hasText = true;
        }
    }

    const uint64_t requiredBytes = (static_cast<uint64_t>(text.length()) + 1u) * 2u;
    if (!hasText || requiredBytes > kMaxClipboardBytes || requiredBytes > std::numeric_limits<uint32_t>::max()) {
        if (hasText && requiredBytes > kMaxClipboardBytes) {
            qCWarning(KRDP) << "Clipboard text exceeds maximum allowed size:" << requiredBytes << "bytes";
        }
        CLIPRDR_FORMAT_DATA_RESPONSE response = {};
        response.common.msgType = CB_FORMAT_DATA_RESPONSE;
        response.common.msgFlags = CB_RESPONSE_FAIL;
        response.common.dataLen = 0;
        response.requestedFormatData = nullptr;
        clipContext->ServerFormatDataResponse(clipContext.get(), &response);
        return CHANNEL_RC_OK;
    }

    // CF_UNICODETEXT requires null-terminated UTF-16LE
    QByteArray utf16Data(reinterpret_cast<const char *>(text.utf16()), static_cast<qsizetype>(requiredBytes));

    CLIPRDR_FORMAT_DATA_RESPONSE response = {};
    response.common.msgType = CB_FORMAT_DATA_RESPONSE;
    response.common.msgFlags = CB_RESPONSE_OK;
    response.common.dataLen = static_cast<uint32_t>(utf16Data.size());
    response.requestedFormatData = reinterpret_cast<const BYTE *>(utf16Data.constData());

    clipContext->ServerFormatDataResponse(clipContext.get(), &response);

    return CHANNEL_RC_OK;
}

uint32_t Clipboard::Private::onClientFormatDataResponse(const CLIPRDR_FORMAT_DATA_RESPONSE *formatDataResponse)
{
    if (!formatDataResponse || closing.load(std::memory_order_acquire) || !enabled.load(std::memory_order_acquire)) {
        return CHANNEL_RC_OK;
    }

    if (!(formatDataResponse->common.msgFlags & CB_RESPONSE_OK)) {
        return CHANNEL_RC_OK;
    }

    const uint32_t dataLen = formatDataResponse->common.dataLen;
    if (dataLen > kMaxClipboardBytes) {
        qCWarning(KRDP) << "Client clipboard payload exceeds maximum allowed size:" << dataLen << "bytes";
        return CHANNEL_RC_OK;
    }

    if (dataLen < 2 || !formatDataResponse->requestedFormatData) {
        {
            std::lock_guard lock(dataMutex);
            clientData.reset();
        }
        if (!closing.load(std::memory_order_acquire)) {
            QMetaObject::invokeMethod(q, &Clipboard::clientDataChanged, Qt::QueuedConnection);
        }
        return CHANNEL_RC_OK; // empty string
    }

    const uint8_t *raw = formatDataResponse->requestedFormatData;
    qsizetype nCharacters = qsizetype(dataLen / 2);
    if (nCharacters > 0 && raw[(nCharacters - 1) * 2] == 0 && raw[(nCharacters - 1) * 2 + 1] == 0) {
        --nCharacters;
    }

    QString text;
    if (nCharacters > 0) {
        std::vector<char16_t> aligned(static_cast<size_t>(nCharacters));
        std::memcpy(aligned.data(), raw, static_cast<size_t>(nCharacters) * sizeof(char16_t));
        bool anyNonZero = false;
        for (char16_t ch : aligned) {
            if (ch != 0) {
                anyNonZero = true;
                break;
            }
        }
        if (anyNonZero) {
            text = QString::fromUtf16(aligned.data(), nCharacters);
        }
    }

    {
        std::lock_guard lock(dataMutex);
        if (text.isEmpty()) {
            clientData.reset();
        } else {
            auto mime = std::make_unique<QMimeData>();
            mime->setText(text);
            clientData = std::move(mime);
        }
    }
    if (!closing.load(std::memory_order_acquire)) {
        QMetaObject::invokeMethod(q, &Clipboard::clientDataChanged, Qt::QueuedConnection);
    }

    return CHANNEL_RC_OK;
}
}
