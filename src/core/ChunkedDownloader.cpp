#include "core/ChunkedDownloader.h"
#include "utils/Logger.h"
#include "utils/FileNameSanitizer.h"
#include "utils/RetryPolicy.h"
#include "db/DatabaseManager.h"
#include <QUrl>
#include <QFileInfo>
#include <QDir>
#include <QTimer>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QDateTime>
#include <QDirIterator>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QJsonArray>
#include <QSaveFile>
#include <QStorageInfo>
#include <algorithm>

ChunkedDownloader::ChunkedDownloader(QObject* parent)
    : QObject(parent)
    , totalChunks(16)
    , downloadId(0)
    , downloading(false)
    , paused(false)
    , cancelled(false)
    , supportsRange(false)
    , totalBytes(0)
    , downloadedBytes(0)
    , lastSpeedBytes(0)
    , speed(0)
    , lastActivityMs(0)
    , nam(new QNetworkAccessManager(this))
    , headReply(nullptr)
    , maxConcurrency(1)
    , concurrencyLimit(1)
    , successStreak(0)
    , chunkAttemptLimit(4)
    , pumpTimer(new QTimer(this))
    , limitBytesPerSec(0)
    , throttleBudget(0)
    , throttleRemaining(0)
    , drainTimer(new QTimer(this))
    , throttleActive(false)
{
    speedTimer = new QTimer(this);
    connect(speedTimer, &QTimer::timeout, this, &ChunkedDownloader::onSpeedTimer);

    hangTimer = new QTimer(this);
    hangTimer->setInterval(15000);
    connect(hangTimer, &QTimer::timeout, this, &ChunkedDownloader::onHangTimer);

    drainTimer->setInterval(200);
    connect(drainTimer, &QTimer::timeout, this, &ChunkedDownloader::onDrainTimer);
    throttleTimer.start();

    pumpTimer->setSingleShot(true);
    connect(pumpTimer, &QTimer::timeout, this, &ChunkedDownloader::pumpChunks);
}

ChunkedDownloader::~ChunkedDownloader() {
    cancel();
}

namespace {

// Map common HTTP failures to actionable messages. Raw network strings like
// "HostNotFoundError" or "server replied: Not Found" are opaque; a user needs
// to know whether the link is dead, the server is broken, or they are being
// rate-limited.
QString classifyHttpFailure(QNetworkReply* reply) {
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    switch (status) {
        case 401: return ChunkedDownloader::tr("The server requires authentication (401 Unauthorized).");
        case 403: return ChunkedDownloader::tr("Access denied by the server (403 Forbidden); the link may be expired, region-blocked, or need a login.");
        case 404: return ChunkedDownloader::tr("File not found on the server (404); the link may have expired.");
        case 410: return ChunkedDownloader::tr("The file is no longer available (410 Gone).");
        case 416: return ChunkedDownloader::tr("The server rejected the byte range (416); this link cannot be resumed.");
        case 429: return ChunkedDownloader::tr("Too many requests (429); the server is rate-limiting. Retry later.");
        case 500:
        case 502:
        case 503:
        case 504:
            return ChunkedDownloader::tr("Server error (%1); the remote server is having trouble. Retry later.").arg(status);
        default: break;
    }
    switch (reply->error()) {
        case QNetworkReply::TimeoutError: return ChunkedDownloader::tr("The server timed out.");
        case QNetworkReply::ConnectionRefusedError: return ChunkedDownloader::tr("The server refused the connection.");
        case QNetworkReply::HostNotFoundError: return ChunkedDownloader::tr("The server could not be found (DNS lookup failed).");
        case QNetworkReply::SslHandshakeFailedError: return ChunkedDownloader::tr("The secure connection (TLS) could not be established.");
        case QNetworkReply::ContentNotFoundError: return ChunkedDownloader::tr("File not found on the server (404).");
        default: break;
    }
    return reply->errorString();
}

// User-configured extra request headers (Settings: one "Name: Value" per
// line), applied to every request this downloader makes - e.g. a Referer or
// an Authorization header for servers that require them. Read fresh on each
// request so a settings change applies to the next download without a
// restart.
void applyCustomHeaders(QNetworkRequest& request) {
    const QString raw = DatabaseManager::instance().getSetting("customHeaders", "");
    if (raw.trimmed().isEmpty()) return;
    for (const QString& line : raw.split('\n', Qt::SkipEmptyParts)) {
        const int sep = line.indexOf(QLatin1Char(':'));
        if (sep <= 0) continue;
        const QString name = line.left(sep).trimmed();
        const QString value = line.mid(sep + 1).trimmed();
        if (!name.isEmpty()) request.setRawHeader(name.toUtf8(), value.toUtf8());
    }
}

} // namespace

void ChunkedDownloader::setRequestHeaders(const QMap<QByteArray, QByteArray>& headers) {
    requestHeaders = headers;
}

// Browser-supplied context is applied last so it overrides the configured
// default User-Agent and any global custom headers for THIS download only.
void ChunkedDownloader::prepareRequest(QNetworkRequest& request) const {
    request.setRawHeader("User-Agent", DatabaseManager::instance().getUserAgent().toUtf8());
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    applyCustomHeaders(request);
    for (auto it = requestHeaders.constBegin(); it != requestHeaders.constEnd(); ++it) {
        request.setRawHeader(it.key(), it.value());
    }
}

QString ChunkedDownloader::extractFilenameFromContentDisposition(const QByteArray& cdHeader) {
    if (cdHeader.isEmpty()) return {};
    QString cdStr = QString::fromUtf8(cdHeader);

    QRegularExpression re1("filename\\*=([^;]+)", QRegularExpression::CaseInsensitiveOption);
    QRegularExpressionMatch m1 = re1.match(cdStr);
    if (m1.hasMatch()) {
        QString val = m1.captured(1).trimmed();
        QRegularExpression re1val("UTF-8''(.+)", QRegularExpression::CaseInsensitiveOption);
        QRegularExpressionMatch m1v = re1val.match(val);
        if (m1v.hasMatch()) {
            QString decoded = QUrl::fromPercentEncoding(m1v.captured(1).toUtf8());
            if (!decoded.isEmpty() && !decoded.contains('/') && !decoded.contains('\\')) return sanitizeFileName(decoded);
        }
    }

    QRegularExpression re2("filename=\"([^\"]+)\"", QRegularExpression::CaseInsensitiveOption);
    QRegularExpressionMatch m2 = re2.match(cdStr);
    if (m2.hasMatch()) {
        QString name = m2.captured(1).trimmed();
        if (!name.isEmpty() && !name.contains('/') && !name.contains('\\')) return sanitizeFileName(name);
    }

    QRegularExpression re3("filename=([^;\\s]+)", QRegularExpression::CaseInsensitiveOption);
    QRegularExpressionMatch m3 = re3.match(cdStr);
    if (m3.hasMatch()) {
        QString name = m3.captured(1).trimmed();
        if (!name.isEmpty() && !name.contains('/') && !name.contains('\\')) return sanitizeFileName(name);
    }

    return {};
}

QString ChunkedDownloader::extractUrlFromHtml(const QByteArray& html) {
    QString content = QString::fromUtf8(html);

    QRegularExpression re("id=\"uc-download-link\"[^>]*>.*?<a\\s+href=\"([^\"]+)\"", QRegularExpression::DotMatchesEverythingOption | QRegularExpression::CaseInsensitiveOption);
    QRegularExpressionMatch m = re.match(content);
    if (m.hasMatch()) {
        QString href = m.captured(1).replace("&amp;", "&");
        Logger::instance().info("Found download link in HTML: " + href);
        return href;
    }

    QRegularExpression re2("<form[^>]*action=\"([^\"]*export=download[^\"]*)\"[^>]*>", QRegularExpression::CaseInsensitiveOption);
    QRegularExpressionMatch m2 = re2.match(content);
    if (m2.hasMatch()) {
        QString action = m2.captured(1).replace("&amp;", "&");
        Logger::instance().info("Found download form action in HTML: " + action);
        return action;
    }

    QRegularExpression re3("href=\"([^\"]*\\/uc\\?[^\"]*export=download[^\"]*)\"", QRegularExpression::CaseInsensitiveOption);
    QRegularExpressionMatch m3 = re3.match(content);
    if (m3.hasMatch()) {
        QString href = m3.captured(1).replace("&amp;", "&");
        Logger::instance().info("Found uc download link in HTML: " + href);
        return href;
    }

    QRegularExpression re4("href=\"([^\"]*confirm=[^\"]*id=[^\"]*|[^\"]*id=[^\"]*confirm=[^\"]*)\"", QRegularExpression::CaseInsensitiveOption);
    QRegularExpressionMatch m4 = re4.match(content);
    if (m4.hasMatch()) {
        QString href = m4.captured(1).replace("&amp;", "&");
        Logger::instance().info("Found confirm+id link in HTML: " + href);
        return href;
    }

    return {};
}

bool ChunkedDownloader::isHtmlResponse(QNetworkReply* reply) {
    if (!reply) return false;
    QByteArray contentType = reply->rawHeader("Content-Type");
    return contentType.toLower().contains("text/html");
}

void ChunkedDownloader::startDownload(const QString& url, const QString& filePath, int chunks, int id) {
    downloadUrl = url;
    saveFilePath = filePath;
    totalChunks = qBound(1, chunks, 128);
    downloadId = id;
    downloading = true;
    paused = false;
    cancelled = false;
    downloadedBytes = 0;
    totalBytes = 0;
    lastActivityMs = QDateTime::currentMSecsSinceEpoch();
    maxConcurrency = qMin(totalChunks, 8);
    concurrencyLimit = qMin(maxConcurrency, 4);
    successStreak = 0;
    const int retries = qBound(0, DatabaseManager::instance().getSetting("maxRetries", "3").toInt(), 10);
    chunkAttemptLimit = qBound(2, retries + 1, 8);
    if (pumpTimer) pumpTimer->stop();
    // Fresh attempt: validators and any in-flight violation state are re-learned
    // from the new HEAD response. rangeViolationRestarted/forceNoRange are kept
    // on purpose - they record what we already learned about this server so a
    // range-ignoring endpoint cannot put us into a restart loop.
    respEtag.clear();
    respLastModified.clear();
    attachingIfRange = false;
    pendingRangeViolation = false;
    failureRetryable = false;

    resetThrottleState();

    Logger::instance().info("Starting chunked download: " + url + " -> " + filePath + " (" + QString::number(chunks) + " chunks)");

    QDir().mkpath(QFileInfo(filePath).absolutePath());

    QNetworkRequest request{QUrl{url}};
    prepareRequest(request);

    headReply = nam->head(request);
    connect(headReply, &QNetworkReply::finished, this, &ChunkedDownloader::onHeadFinished);
}

void ChunkedDownloader::onHeadFinished() {
    if (!headReply) return;

    if (headReply->error() != QNetworkReply::NoError) {
        Logger::instance().info("HEAD request failed, falling back to direct GET: " + headReply->errorString());
        headReply->deleteLater();
        headReply = nullptr;

        QNetworkRequest request{QUrl{downloadUrl}};
        prepareRequest(request);

        QNetworkReply* fallbackReply = nam->get(request);
        connect(fallbackReply, &QNetworkReply::finished, this, [this, fallbackReply]() {
            checkFallbackReply(fallbackReply);
        });
        return;
    }

    if (isHtmlResponse(headReply)) {
        Logger::instance().info("HEAD returned HTML content, attempting to extract real download URL");
        QByteArray htmlData = headReply->readAll();
        headReply->deleteLater();
        headReply = nullptr;

        QString realUrl = extractUrlFromHtml(htmlData);
        if (!realUrl.isEmpty()) {
            QUrl baseUrl(downloadUrl);
            QUrl resolved = baseUrl.resolved(QUrl(realUrl));
            QString newUrl = resolved.toString();
            Logger::instance().info("Restarting download with extracted URL: " + newUrl);
            downloading = false;
            startDownload(newUrl, saveFilePath, totalChunks, downloadId);
            return;
        }

        Logger::instance().warning("Could not extract real download URL from HTML response");
        emit downloadFailed(downloadId, tr("Server returned an HTML page instead of the file. The URL may require browser authentication or a CAPTCHA."));
        downloading = false;
        return;
    }

    totalBytes = headReply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
    respEtag = QString::fromLatin1(headReply->rawHeader("ETag")).trimmed();
    respLastModified = QString::fromLatin1(headReply->rawHeader("Last-Modified")).trimmed();

    QString realName = extractFilenameFromContentDisposition(headReply->rawHeader("Content-Disposition"));
    if (!realName.isEmpty()) {
        QString dir = QFileInfo(saveFilePath).absolutePath();
        saveFilePath = dir + "/" + realName;
        Logger::instance().info("Content-Disposition filename: " + realName);
        emit filePathChanged(downloadId, saveFilePath);
    }

    int statusCode = headReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    supportsRange = (statusCode == 206) || headReply->rawHeader("Accept-Ranges").contains("bytes");
    if (forceNoRange) {
        // A previous attempt proved this server answers ranged requests with
        // 200 OK; never trust Accept-Ranges from it again.
        supportsRange = false;
    }

    headReply->deleteLater();
    headReply = nullptr;

    if (totalBytes <= 0 && supportsRange) {
        QNetworkRequest fullRequest{QUrl{downloadUrl}};
        prepareRequest(fullRequest);

        QNetworkReply* reply = nam->get(fullRequest);
        connect(reply, &QNetworkReply::finished, this, [this, reply]() {
            totalBytes = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
            supportsRange = false;
            reply->deleteLater();

            totalChunks = 1;
            setupChunks(totalBytes);
        });
        return;
    }

    if (!supportsRange || totalBytes <= 0) {
        totalChunks = 1;
    }

    setupChunks(totalBytes);
    speedTimer->start(1000);
}

void ChunkedDownloader::checkFallbackReply(QNetworkReply* reply) {
    if (!reply) return;

    if (reply->error() != QNetworkReply::NoError) {
        const QString failure = classifyHttpFailure(reply);
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        failureRetryable = isRetryableStatus(status) || isTransientNetworkError(reply->error());
        Logger::instance().error("Fallback GET failed: " + failure);
        emit downloadFailed(downloadId, failure);
        reply->deleteLater();
        downloading = false;
        return;
    }

    if (isHtmlResponse(reply)) {
        Logger::instance().info("Fallback GET returned HTML content, attempting to extract real download URL");
        QByteArray htmlData = reply->readAll();
        reply->deleteLater();

        QString realUrl = extractUrlFromHtml(htmlData);
        if (!realUrl.isEmpty()) {
            QUrl baseUrl(downloadUrl);
            QUrl resolved = baseUrl.resolved(QUrl(realUrl));
            QString newUrl = resolved.toString();
            Logger::instance().info("Restarting download with extracted URL: " + newUrl);
            downloading = false;
            startDownload(newUrl, saveFilePath, totalChunks, downloadId);
            return;
        }

        Logger::instance().warning("Could not extract real download URL from HTML fallback response");
        emit downloadFailed(downloadId, tr("Server returned an HTML page instead of the file. The URL may require browser authentication or a CAPTCHA."));
        downloading = false;
        return;
    }

    totalBytes = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
    respEtag = QString::fromLatin1(reply->rawHeader("ETag")).trimmed();
    respLastModified = QString::fromLatin1(reply->rawHeader("Last-Modified")).trimmed();

    QString realName = extractFilenameFromContentDisposition(reply->rawHeader("Content-Disposition"));
    if (!realName.isEmpty()) {
        QString dir = QFileInfo(saveFilePath).absolutePath();
        saveFilePath = dir + "/" + realName;
        Logger::instance().info("Content-Disposition filename (fallback): " + realName);
        emit filePathChanged(downloadId, saveFilePath);
    }

    int statusCode = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    supportsRange = false;

    if (!forceNoRange && (statusCode == 206 || reply->rawHeader("Accept-Ranges").contains("bytes"))) {
        qint64 contentLength = totalBytes;
        reply->deleteLater();

        if (contentLength > 0) {
            supportsRange = true;
            totalBytes = contentLength;
        }
        setupChunks(totalBytes);
        speedTimer->start(1000);
        return;
    }

    QByteArray data = reply->readAll();
    QVariant contentLengthHeader = reply->header(QNetworkRequest::ContentLengthHeader);
    reply->deleteLater();

    // The server promised a length: refuse to commit a body that does not match
    // it exactly (identity transfer, so no chunked-decoding ambiguity).
    if (contentLengthHeader.isValid()) {
        qint64 promised = contentLengthHeader.toLongLong();
        if (promised >= 0 && promised != data.size()) {
            emit downloadFailed(downloadId, tr("Incomplete response: received %1 of %2 bytes.")
                                                 .arg(data.size()).arg(promised));
            downloading = false;
            return;
        }
    }

    // Stage through QSaveFile so the destination only ever appears complete:
    // a failure/crash mid-write leaves the previous file (if any) untouched.
    QSaveFile outFile(saveFilePath);
    if (!outFile.open(QIODevice::WriteOnly)) {
        emit downloadFailed(downloadId, tr("Cannot open file for writing: %1").arg(saveFilePath));
        downloading = false;
        return;
    }
    if (outFile.write(data) != data.size()) {
        emit downloadFailed(downloadId, tr("Cannot write file: %1").arg(saveFilePath));
        downloading = false;
        return;   // QSaveFile discards the staged temp file on destruction
    }
    if (!outFile.commit()) {
        emit downloadFailed(downloadId, tr("Cannot finalize file: %1").arg(saveFilePath));
        downloading = false;
        return;
    }

    downloadedBytes = data.size();
    totalBytes = data.size();
    emit downloadProgress(downloadId, downloadedBytes, totalBytes);
    emit downloadFinished(downloadId);
    downloading = false;
    Logger::instance().info("Fallback direct download completed: " + saveFilePath + " (" + QString::number(downloadedBytes) + " bytes)");
}

void ChunkedDownloader::setupChunks(qint64 totalSize) {
    // Refuse to start a download the disk cannot hold (with a small margin):
    // the alternative is an out-of-space failure mid-transfer after all the
    // bandwidth was already spent.
    if (totalSize > 0) {
        QStorageInfo storage(saveFilePath);
        if (storage.isValid() && storage.isReady() &&
            storage.bytesAvailable() < totalSize + 16LL * 1024 * 1024) {
            Logger::instance().error("Insufficient disk space for " + saveFilePath);
            emit downloadFailed(downloadId, tr("Not enough free disk space: the file needs %1 MB but only %2 MB are available on %3.")
                .arg((totalSize / (1024 * 1024)) + 1)
                .arg(storage.bytesAvailable() / (1024 * 1024))
                .arg(QFileInfo(saveFilePath).absolutePath()));
            downloading = false;
            return;
        }
    }
    chunks.clear();

    if (totalSize <= 0 || !supportsRange) {
        totalChunks = 1;
        ChunkState chunk;
        chunk.index = 0;
        chunk.startByte = 0;
        chunk.endByte = -1;
        chunk.downloaded = 0;
        chunks.append(chunk);
        maxConcurrency = 1;
        concurrencyLimit = 1;
        successStreak = 0;
        hangTimer->start();
        pumpChunks();
        return;
    }

    qint64 chunkSize = totalSize / totalChunks;
    if (chunkSize < 1024) {
        totalChunks = 1;
        chunkSize = totalSize;
    }

    // Slow start: at most four ranges in flight initially, even when the
    // configured chunk count is higher. Strict CDNs answer a large burst with
    // 429; the pump widens the window again after sustained successes and
    // collapses it to one connection when the server pushes back.
    maxConcurrency = qMin(totalChunks, 8);
    concurrencyLimit = qMin(maxConcurrency, 4);
    successStreak = 0;

    for (int i = 0; i < totalChunks; i++) {
        ChunkState chunk;
        chunk.index = i;
        chunk.startByte = i * chunkSize;
        chunk.endByte = (i == totalChunks - 1) ? (totalSize - 1) : ((i + 1) * chunkSize - 1);
        chunk.downloaded = 0;
        chunks.append(chunk);
    }

    hangTimer->start();
    pumpChunks();
}

QNetworkRequest ChunkedDownloader::buildChunkRequest(qint64 fromByte, qint64 toByte) const {
    QNetworkRequest request{QUrl{downloadUrl}};
    prepareRequest(request);
    if (toByte >= 0) {
        request.setRawHeader("Range", "bytes=" + QByteArray::number(fromByte) + "-" + QByteArray::number(toByte));
        // On resume, If-Range makes the server answer 200 OK (full body) when
        // the remote file changed since the partial data was written; the
        // response validation then restarts the download instead of appending
        // bytes of a different file to the stale chunks.
        if (attachingIfRange) {
            if (!respEtag.isEmpty()) {
                request.setRawHeader("If-Range", respEtag.toUtf8());
            } else if (!respLastModified.isEmpty()) {
                request.setRawHeader("If-Range", respLastModified.toUtf8());
            }
        }
    }
    return request;
}

bool ChunkedDownloader::isRetryableStatus(int status) {
    return RetryPolicy::isRetryableHttpStatus(status);
}

bool ChunkedDownloader::isTransientNetworkError(QNetworkReply::NetworkError error) {
    switch (error) {
        case QNetworkReply::TemporaryNetworkFailureError:
        case QNetworkReply::NetworkSessionFailedError:
        case QNetworkReply::TimeoutError:
        case QNetworkReply::RemoteHostClosedError:
        case QNetworkReply::ProxyConnectionClosedError:
        case QNetworkReply::ProxyTimeoutError:
        case QNetworkReply::UnknownNetworkError:
            return true;
        default:
            return false;
    }
}

qint64 ChunkedDownloader::parseRetryAfterMs(const QByteArray& value) const {
    return RetryPolicy::parseRetryAfterMs(value, QDateTime::currentDateTimeUtc());
}

qint64 ChunkedDownloader::retryDelayMs(const ChunkState& chunk) const {
    if (chunk.retryAfterMs >= 0) return qMax<qint64>(250, chunk.retryAfterMs);
    return RetryPolicy::backoffDelayMs(chunk.attempts, chunk.index);
}

bool ChunkedDownloader::isChunkComplete(const ChunkState& chunk) const {
    if (chunk.completed) return true;
    if (chunk.endByte >= 0) {
        return chunk.downloaded >= (chunk.endByte - chunk.startByte + 1);
    }
    if (totalBytes > 0) return chunk.downloaded >= totalBytes;
    return false;
}

bool ChunkedDownloader::hasPermanentError() const {
    for (const ChunkState& chunk : chunks) {
        if (chunk.error && !chunk.retryable) return true;
    }
    return false;
}

void ChunkedDownloader::noteChunkSuccess() {
    successStreak++;
    // Ramp back towards the configured window only after a sustained run of
    // clean chunk completions; a single burst of 429s collapses it to one.
    if (concurrencyLimit < maxConcurrency && successStreak >= qMax(4, concurrencyLimit)) {
        concurrencyLimit++;
        successStreak = 0;
        Logger::instance().info("Download " + QString::number(downloadId) +
                                ": increasing parallel range requests to " +
                                QString::number(concurrencyLimit));
    }
}

void ChunkedDownloader::noteRateLimit() {
    successStreak = 0;
    if (concurrencyLimit > 1) {
        Logger::instance().warning("Download " + QString::number(downloadId) +
                                   ": server rate-limited ranged requests; switching to a single connection");
        concurrencyLimit = 1;
    }
}

void ChunkedDownloader::schedulePump(qint64 delayMs) {
    if (!downloading || paused || cancelled) return;
    delayMs = qMax<qint64>(0, delayMs);
    if (pumpTimer->isActive() && pumpTimer->remainingTime() <= delayMs) return;
    pumpTimer->start(int(qMin<qint64>(delayMs, 120000)));
}

void ChunkedDownloader::pumpChunks() {
    if (!downloading || paused || cancelled) return;
    if (chunks.isEmpty()) return;

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    int active = 0;
    for (const ChunkState& chunk : chunks) {
        if (chunk.reply || chunk.file) active++;
    }

    // A permanent failure (404, malformed range, 200-for-range) stops new work;
    // let the in-flight replies drain, then evaluateCompletion fails the item
    // or performs the one range-violation restart.
    if (hasPermanentError()) {
        if (active == 0) evaluateCompletion();
        return;
    }

    for (ChunkState& chunk : chunks) {
        if (chunk.reply || chunk.file) continue;
        if (isChunkComplete(chunk)) continue;
        // A retryable failure is pending, not finished: pumpChunks must be
        // able to start it again once its backoff has elapsed.
        if (chunk.error && !chunk.retryable) continue;
        if (chunk.retryAtMs > now) {
            schedulePump(chunk.retryAtMs - now);
            continue;
        }
        if (active >= concurrencyLimit) continue;
        if (!startChunkRequest(chunk)) return;
        active++;
    }

    bool stillActive = false;
    bool pendingNow = false;
    bool retryLater = false;
    for (const ChunkState& chunk : chunks) {
        if (chunk.reply || chunk.file) {
            stillActive = true;
            continue;
        }
        if (isChunkComplete(chunk)) continue;
        if (chunk.error && !chunk.retryable) continue;
        if (chunk.retryAtMs > now) {
            retryLater = true;
            schedulePump(chunk.retryAtMs - now);
        } else {
            pendingNow = true;
        }
    }

    if (!stillActive && !pendingNow && !retryLater) evaluateCompletion();
}

void ChunkedDownloader::evaluateCompletion() {
    if (!downloading) return;
    if (paused || cancelled) {
        downloading = false;
        return;
    }

    bool hasError = false;
    QString errorMsg;
    for (const ChunkState& chunk : chunks) {
        if (chunk.reply || chunk.file) return;   // still in flight
        if (!isChunkComplete(chunk)) {
            if (chunk.error) {
                hasError = true;
                if (errorMsg.isEmpty()) errorMsg = chunk.errorMessage;
            } else {
                return;   // waiting on a retry or a pending request
            }
        }
    }

    speedTimer->stop();
    hangTimer->stop();
    speed = 0;

    // Range-contract violation: restart the whole attempt ONCE instead of
    // failing outright - the first time it is almost always a server that
    // advertises Accept-Ranges but ignores Range, or an If-Range resume whose
    // validator reported the remote file changed.
    if (pendingRangeViolation && !rangeViolationRestarted) {
        rangeViolationRestarted = true;
        bool remoteChanged = attachingIfRange;
        if (!remoteChanged) {
            // Remember that this server ignores Range headers: the restart must
            // go out as a single stream (startDownload re-reads the HEAD
            // response, and forceNoRange keeps supportsRange false).
            forceNoRange = true;
        }
        Logger::instance().warning(
            "Ranged request was answered with 200 OK; restarting download as "
            + QString(remoteChanged ? "a fresh transfer (remote file changed)"
                                    : "a single-stream transfer"));
        pendingRangeViolation = false;
        cleanupChunks();          // replies/files are already null here
        cleanupTempFiles();       // drop stale partial data - never reuse it
        downloadedBytes = 0;
        startDownload(downloadUrl, saveFilePath, totalChunks, downloadId);
        return;
    }

    if (hasError) {
        // Keep the verified bytes of completed chunks and any valid prefix of a
        // failed one so an automatic or manual retry resumes instead of starting
        // the whole transfer over.
        failureRetryable = false;
        for (const ChunkState& chunk : chunks) {
            if (chunk.exhausted) {
                failureRetryable = true;
                break;
            }
        }
        persistResumeState();
        emit downloadFailed(downloadId, errorMsg);
        downloading = false;
        return;
    }

    for (const ChunkState& chunk : chunks) {
        if (!isChunkComplete(chunk)) {
            persistResumeState();
            emit downloadFailed(downloadId, tr("Download stopped before every byte range was received."));
            downloading = false;
            return;
        }
    }

    if (!mergeChunks()) {
        emit downloadFailed(downloadId,
            tr("Failed to assemble the final file: on-disk size verification failed (see log for details)."));
        downloading = false;
        return;
    }

    qint64 finalSize = QFileInfo(saveFilePath).size();
    if (totalBytes > 0 && finalSize != totalBytes) {
        Logger::instance().error("Download size mismatch: " + QString::number(finalSize) + " vs expected " + QString::number(totalBytes) + " bytes");
        emit downloadFailed(downloadId,
            tr("Download size mismatch: the final file is %1 bytes, expected %2 bytes.")
                .arg(finalSize)
                .arg(totalBytes));
        downloading = false;
        return;
    }

    qint64 finalTotal = totalBytes > 0 ? totalBytes : finalSize;
    emit downloadProgress(downloadId, finalTotal, finalTotal);
    emit downloadFinished(downloadId);
    downloading = false;
}

bool ChunkedDownloader::startChunkRequest(ChunkState& chunk) {
    // Already fully on disk: nothing to request (the file handle stays closed,
    // so the all-done check counts it as finished).
    qint64 expected = (chunk.endByte >= 0) ? (chunk.endByte - chunk.startByte + 1) : -1;
    if (expected >= 0 && chunk.downloaded >= expected) {
        chunk.completed = true;
        return true;
    }

    bool append = chunk.downloaded > 0 && chunk.endByte >= 0;
    // A single-stream transfer cannot resume by appending: a retry (or a new
    // GET after Unknown-length) must restart that stream from byte zero so the
    // two bodies cannot be concatenated into a corrupt file.
    if (chunk.endByte < 0 && chunk.downloaded > 0) {
        downloadedBytes = qMax<qint64>(qint64(0), downloadedBytes - chunk.downloaded);
        chunk.downloaded = 0;
    }
    QFile* file = new QFile(chunkFilePath(chunk.index));
    QIODevice::OpenMode mode = QIODevice::WriteOnly | (append ? QIODevice::Append : QIODevice::Truncate);
    if (!file->open(mode)) {
        Logger::instance().error("Cannot open chunk file: " + chunkFilePath(chunk.index));
        emit downloadFailed(downloadId, tr("Cannot open chunk file: %1").arg(chunkFilePath(chunk.index)));
        delete file;
        downloading = false;
        return false;
    }
    chunk.file = file;

    chunk.requestedRange = (chunk.endByte >= 0);
    chunk.requestStart = chunk.requestedRange ? (chunk.startByte + chunk.downloaded) : -1;
    // Unranged requests have no response contract to verify.
    chunk.responseValidated = !chunk.requestedRange;
    chunk.completed = false;
    chunk.error = false;
    chunk.errorMessage.clear();
    chunk.retryable = false;
    chunk.exhausted = false;
    chunk.retryAfterMs = -1;
    chunk.retryAtMs = 0;
    chunk.attempts++;

    QNetworkRequest request = chunk.requestedRange
        ? buildChunkRequest(chunk.requestStart, chunk.endByte)
        : buildChunkRequest(0, -1);

    QNetworkReply* reply = nam->get(request);
    chunk.reply = reply;

    connect(reply, &QNetworkReply::readyRead, this, &ChunkedDownloader::onChunkReadyRead);
    connect(reply, &QNetworkReply::finished, this, &ChunkedDownloader::onChunkFinished);
    connect(reply, &QNetworkReply::errorOccurred, this, &ChunkedDownloader::onChunkError);
    return true;
}


bool ChunkedDownloader::validateChunkResponse(ChunkState& chunk) {
    QNetworkReply* reply = chunk.reply;
    if (!reply) return true;
    if (chunk.requestStart < 0) return true;   // unranged request: nothing to check

    int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status == 200) {
        // The server either ignores Range headers entirely or, on an If-Range
        // resume, reports that the remote file changed. Appending this full-body
        // response to ranged chunks would silently corrupt the file, so flag it:
        // onChunkFinished restarts the download once and fails if it recurs.
        pendingRangeViolation = true;
        chunk.error = true;
        chunk.errorMessage = tr("Server answered 200 OK to a ranged request (Range ignored or remote file changed)");
        Logger::instance().warning("Chunk " + QString::number(chunk.index) + ": " + chunk.errorMessage);
        return false;
    }
    if (status != 206) {
        chunk.error = true;
        chunk.retryable = isRetryableStatus(status);
        chunk.retryAfterMs = chunk.retryable ? parseRetryAfterMs(reply->rawHeader("Retry-After")) : -1;
        chunk.errorMessage = isRetryableStatus(status)
            ? classifyHttpFailure(reply)
            : tr("Unexpected HTTP status %1 for a ranged request (expected 206)").arg(status);
        Logger::instance().error("Chunk " + QString::number(chunk.index) + ": " + chunk.errorMessage);
        if (chunk.retryable && (status == 429 || status == 503)) noteRateLimit();
        return false;
    }

    QByteArray contentRange = reply->rawHeader("Content-Range");   // bytes s-e/total|*
    static const QRegularExpression contentRangeRe(
        QStringLiteral("^bytes (\\d+)-(\\d+)/(\\d+|\\*)$"), QRegularExpression::CaseInsensitiveOption);
    QRegularExpressionMatch m = contentRangeRe.match(QString::fromLatin1(contentRange.trimmed()));
    if (!m.hasMatch()) {
        chunk.error = true;
        chunk.errorMessage = tr("Missing or malformed Content-Range header: %1").arg(QString::fromLatin1(contentRange));
        Logger::instance().error("Chunk " + QString::number(chunk.index) + ": " + chunk.errorMessage);
        return false;
    }

    qint64 start = m.captured(1).toLongLong();
    qint64 end = m.captured(2).toLongLong();
    qint64 total = (m.captured(3) == QLatin1String("*")) ? -1 : m.captured(3).toLongLong();

    if (start != chunk.requestStart || end != chunk.endByte) {
        chunk.error = true;
        chunk.errorMessage = tr("Content-Range mismatch: got bytes %1-%2, requested bytes %3-%4")
                                 .arg(start).arg(end).arg(chunk.requestStart).arg(chunk.endByte);
        Logger::instance().error("Chunk " + QString::number(chunk.index) + ": " + chunk.errorMessage);
        return false;
    }
    if (total >= 0 && totalBytes > 0 && total != totalBytes) {
        chunk.error = true;
        chunk.errorMessage = tr("Remote file size changed: Content-Range total %1 != expected %2")
                                 .arg(total).arg(totalBytes);
        Logger::instance().error("Chunk " + QString::number(chunk.index) + ": " + chunk.errorMessage);
        return false;
    }

    QVariant cl = reply->header(QNetworkRequest::ContentLengthHeader);
    if (cl.isValid()) {
        qint64 len = cl.toLongLong();
        qint64 promised = end - start + 1;
        if (len >= 0 && len != promised) {
            chunk.error = true;
            chunk.errorMessage = tr("Content-Length %1 does not match the promised range size %2")
                                     .arg(len).arg(promised);
            Logger::instance().error("Chunk " + QString::number(chunk.index) + ": " + chunk.errorMessage);
            return false;
        }
    }

    return true;
}

void ChunkedDownloader::onChunkReadyRead() {
    if (paused) return;

    QNetworkReply* reply = qobject_cast<QNetworkReply*>(sender());
    if (!reply) return;

    // Verify the response contract (206 + exact Content-Range) BEFORE a single
    // body byte is written: a violated contract must never touch the file.
    ChunkState* target = nullptr;
    for (ChunkState& chunk : chunks) {
        if (chunk.reply == reply) {
            target = &chunk;
            break;
        }
    }
    if (!target) return;

    if (!target->responseValidated) {
        if (!validateChunkResponse(*target)) {
            if (target->retryable) {
                // A transient per-chunk failure (429/5xx) must not cancel the
                // healthy siblings: keep their bytes, retry just this range.
                if (target->reply) target->reply->abort();
                return;
            }
            // This chunk cannot complete; abort every transfer first into a
            // local list so the all-done handling (which may restart the whole
            // download and clear `chunks`) runs outside this loop.
            QList<QNetworkReply*> pending;
            for (ChunkState& chunk : chunks) {
                if (chunk.reply) pending.append(chunk.reply);
            }
            for (QNetworkReply* pendingReply : pending) {
                pendingReply->abort();
            }
            return;
        }
        target->responseValidated = true;
    }

    lastActivityMs = QDateTime::currentMSecsSinceEpoch();

    if (throttleActive) {
        refreshThrottleBudget();
        if (throttleRemaining > 0) {
            drainAvailableData(throttleRemaining);
            throttleRemaining = 0;
        }
        // If data remains buffered (over the limit), keep the drain timer running.
        bool buffered = false;
        for (const ChunkState& chunk : chunks) {
            if (chunk.reply && chunk.file && chunk.reply->bytesAvailable() > 0) {
                buffered = true;
                break;
            }
        }
        if (buffered) {
            if (!drainTimer->isActive()) drainTimer->start();
        }
        return;
    }

    for (ChunkState& chunk : chunks) {
        if (chunk.reply == reply) {
            QByteArray data = reply->readAll();
            if (chunk.file) {
                chunk.file->write(data);
            }
            chunk.downloaded += data.size();
            downloadedBytes += data.size();
            emit downloadProgress(downloadId, downloadedBytes, totalBytes);
            break;
        }
    }
}

void ChunkedDownloader::onChunkFinished() {
    QNetworkReply* reply = qobject_cast<QNetworkReply*>(sender());
    if (!reply) return;

    int finishedIndex = -1;
    for (int i = 0; i < chunks.size(); i++) {
        ChunkState& chunk = chunks[i];
        if (chunk.reply != reply) continue;
        finishedIndex = i;

        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (!chunk.responseValidated && !chunk.error && httpStatus > 0) {
            if (validateChunkResponse(chunk)) {
                chunk.responseValidated = true;
            }
            // validateChunkResponse classifies 429/5xx as retryable on this one
            // chunk only. Healthy siblings keep running: a burst of 429s must
            // not fail (or cancel) ranges that the server already served.
        }

        if (reply->error() != QNetworkReply::NoError &&
            reply->error() != QNetworkReply::OperationCanceledError && !chunk.error) {
            const QString failure = classifyHttpFailure(reply);
            Logger::instance().error("Chunk " + QString::number(chunk.index) + " error: " + failure);
            chunk.error = true;
            chunk.errorMessage = failure;
            chunk.retryable = isTransientNetworkError(reply->error());
            chunk.retryAfterMs = chunk.retryable
                ? parseRetryAfterMs(reply->rawHeader("Retry-After")) : -1;
        }

        // A clean finish can leave trailing bytes buffered that never arrived
        // via readyRead; drain them into the file or they are lost. Never drain
        // an unvalidated response: it may be a full-body 200 reply to a ranged
        // request, and writing it would corrupt the chunk file.
        if (!paused && !cancelled && reply->error() == QNetworkReply::NoError &&
            chunk.responseValidated && !chunk.error) {
            QByteArray tail = reply->readAll();
            if (!tail.isEmpty() && chunk.file) {
                chunk.file->write(tail);
                chunk.downloaded += tail.size();
                downloadedBytes += tail.size();
                lastActivityMs = QDateTime::currentMSecsSinceEpoch();
                emit downloadProgress(downloadId, downloadedBytes, totalBytes);
            }
        }

        if (chunk.file) {
            chunk.file->close();
            chunk.file->deleteLater();
            chunk.file = nullptr;
        }
        reply->deleteLater();
        chunk.reply = nullptr;
        break;
    }

    // A reply that was already detached (aborted during cleanup or a restart)
    // must not drive completion: the state it describes no longer belongs to us.
    if (finishedIndex < 0) return;
    if (paused || cancelled || !downloading) return;

    ChunkState& finished = chunks[finishedIndex];

    if (!finished.error) {
        if (isChunkComplete(finished)) {
            finished.completed = true;
            noteChunkSuccess();
        } else if (finished.endByte < 0) {
            // Unknown-length single stream: a clean end of body is success.
            finished.completed = true;
            noteChunkSuccess();
        } else {
            // The connection ended cleanly but short of the promised range
            // (server closed early): retry this range, never merge a gap.
            finished.error = true;
            finished.errorMessage = tr("The connection closed before the byte range completed.");
            finished.retryable = true;
            finished.retryAfterMs = -1;
        }
    }

    if (finished.error && finished.retryable) {
        if (finished.attempts < chunkAttemptLimit) {
            const qint64 delay = retryDelayMs(finished);
            finished.retryAtMs = QDateTime::currentMSecsSinceEpoch() + delay;
            Logger::instance().warning("Chunk " + QString::number(finished.index) +
                ": transient failure, retrying in " + QString::number(delay) + " ms (attempt " +
                QString::number(finished.attempts + 1) + "/" + QString::number(chunkAttemptLimit) + ")");
        } else {
            finished.retryable = false;
            finished.exhausted = true;
            finished.errorMessage = tr("Giving up after %1 attempts: %2")
                .arg(finished.attempts).arg(finished.errorMessage);
        }
    }

    // pumpChunks starts pending ranges (and due retries) within the adaptive
    // window, schedules the next retry tick, and calls evaluateCompletion when
    // nothing is left in flight.
    pumpChunks();
}
void ChunkedDownloader::onChunkError(QNetworkReply::NetworkError error) {
    if (error == QNetworkReply::OperationCanceledError) return;

    QNetworkReply* reply = qobject_cast<QNetworkReply*>(sender());
    if (reply) {
        Logger::instance().error("Chunk download error: " + reply->errorString());
    }
}

void ChunkedDownloader::onSpeedTimer() {
    qint64 currentBytes = downloadedBytes;
    speed = currentBytes - lastSpeedBytes;
    lastSpeedBytes = currentBytes;
    emit speedUpdated(speed);
}

bool ChunkedDownloader::mergeChunks() {
    // Close any open chunk handles first (resume path can merge while files are open).
    for (ChunkState& chunk : chunks) {
        if (chunk.file) {
            chunk.file->close();
            chunk.file->deleteLater();
            chunk.file = nullptr;
        }
    }

    // Verify every chunk file BEFORE touching the destination: each ranged
    // chunk must hold exactly its requested byte range, and the sizes must sum
    // to the expected total. Nothing is written unless the input is complete.
    qint64 actualTotal = 0;
    for (const ChunkState& chunk : chunks) {
        qint64 size = QFileInfo(chunkFilePath(chunk.index)).size();
        if (chunk.endByte >= 0) {
            qint64 expected = chunk.endByte - chunk.startByte + 1;
            if (size != expected) {
                Logger::instance().error(QString("Chunk %1 size mismatch: %2 bytes on disk, expected %3 bytes")
                                              .arg(chunk.index).arg(size).arg(expected));
                return false;
            }
        } else if (totalBytes > 0 && size != totalBytes) {
            Logger::instance().error(QString("Download size mismatch: %1 bytes on disk, expected %2 bytes")
                                         .arg(size).arg(totalBytes));
            return false;
        }
        actualTotal += size;
    }
    if (totalBytes > 0 && actualTotal != totalBytes) {
        Logger::instance().error(QString("Chunk sizes sum to %1 bytes, expected %2 bytes")
                                     .arg(actualTotal).arg(totalBytes));
        return false;
    }

    if (chunks.size() == 1) {
        // Fast path: the single chunk is the whole file. Rename it into place
        // when the destination does not exist (atomic); otherwise stage through
        // QSaveFile below so an existing file is only ever replaced by a
        // verified one - never removed up front.
        QString chunkPath = chunkFilePath(0);
        if (!QFile::exists(saveFilePath) && QFile::rename(chunkPath, saveFilePath)) {
            cleanupTempFiles();
            return true;
        }
    }

    // Assemble through QSaveFile: data goes to a temporary file that is
    // atomically swapped in on commit, so a failure or crash mid-merge leaves
    // any previous file intact and never exposes a partial result.
    QSaveFile out(saveFilePath);
    if (!out.open(QIODevice::WriteOnly)) {
        Logger::instance().error("Cannot create output file: " + saveFilePath);
        return false;
    }

    for (const ChunkState& chunk : chunks) {
        QFile chunkFile(chunkFilePath(chunk.index));
        if (!chunkFile.open(QIODevice::ReadOnly)) {
            Logger::instance().error("Cannot read chunk file: " + chunkFilePath(chunk.index));
            return false;   // QSaveFile destructor discards the staged temp file
        }
        while (!chunkFile.atEnd()) {
            QByteArray block = chunkFile.read(1024 * 1024);
            if (block.isEmpty()) break;
            if (out.write(block) != block.size()) {
                Logger::instance().error("Write failed while assembling: " + saveFilePath);
                return false;
            }
        }
        chunkFile.close();
    }

    if (!out.commit()) {
        Logger::instance().error("Cannot finalize download file: " + saveFilePath);
        return false;
    }

    if (QFileInfo(saveFilePath).size() != actualTotal) {
        Logger::instance().error("Assembled file size differs from the sum of chunk sizes");
        return false;
    }

    cleanupTempFiles();
    return true;
}

void ChunkedDownloader::cleanupChunks() {
    for (ChunkState& chunk : chunks) {
        if (chunk.reply) {
            QNetworkReply* reply = chunk.reply;
            // Detach first: abort() may emit finished synchronously, and the
            // handler must not see a half-torn-down chunk (or null this pointer
            // out from under us).
            chunk.reply = nullptr;
            reply->abort();
            reply->deleteLater();
        }
        if (chunk.file) {
            chunk.file->close();
            chunk.file->deleteLater();
            chunk.file = nullptr;
        }
    }
    chunks.clear();
}

void ChunkedDownloader::cleanupTempFiles() {
    // Pattern-based so stray chunk files beyond the current chunk count (a
    // previous session with a different layout) cannot be left behind.
    QString tempDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/temp";
    QDirIterator it(tempDir, QStringList() << QString::number(downloadId) + "_*.chunk", QDir::Files);
    while (it.hasNext()) {
        QFile::remove(it.next());
    }
    QFile::remove(resumeStatePath());
}

QString ChunkedDownloader::chunkFilePath(int index) const {
    QString tempDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/temp";
    QDir().mkpath(tempDir);
    QString safeName = QString::number(downloadId) + "_" + QString::number(index);
    return tempDir + "/" + safeName + ".chunk";
}

void ChunkedDownloader::pause() {
    if (!downloading || paused) return;
    paused = true;

    if (pumpTimer) pumpTimer->stop();

    for (ChunkState& chunk : chunks) {
        if (chunk.reply) {
            chunk.reply->abort();
        }
    }

    drainTimer->stop();
    speedTimer->stop();
    hangTimer->stop();
    persistResumeState();
    Logger::instance().info("Download paused (id: " + QString::number(downloadId) + ")");
}

void ChunkedDownloader::resume() {
    if (!paused) return;
    paused = false;
    downloading = true;
    lastActivityMs = QDateTime::currentMSecsSinceEpoch();

    // Without Range support the partial chunks cannot be continued; restart from scratch.
    if (!supportsRange) {
        Logger::instance().info("Server does not support resume, restarting download (id: " + QString::number(downloadId) + ")");
        startDownload(downloadUrl, saveFilePath, totalChunks, downloadId);
        return;
    }

    // Stale partial data exists: attach If-Range validators so a server-side
    // change since the pause answers 200 OK instead of mixing file versions.
    attachingIfRange = true;

    // Do not launch every range at once on resume either: the same adaptive
    // window that protects the first attempt protects this one.
    maxConcurrency = qMin(totalChunks, 8);
    if (concurrencyLimit < 1 || concurrencyLimit > maxConcurrency) {
        concurrencyLimit = qMin(maxConcurrency, 4);
    }
    successStreak = 0;

    speedTimer->start(1000);
    hangTimer->start();
    pumpChunks();
    Logger::instance().info("Download resumed (id: " + QString::number(downloadId) + ")");
}

void ChunkedDownloader::resumeFromState(const QString& url, const QString& filePath, int numChunks, qint64 totalSize, bool range, int id) {
    Logger::instance().info("Resuming interrupted download from saved chunks (id: " + QString::number(id) + ")");

    downloadUrl = url;
    saveFilePath = filePath;
    totalChunks = qBound(1, numChunks, 128);
    downloadId = id;
    totalBytes = totalSize;
    supportsRange = range;
    downloading = true;
    paused = false;
    cancelled = false;
    lastActivityMs = QDateTime::currentMSecsSinceEpoch();

    resetThrottleState();
    if (pumpTimer) pumpTimer->stop();
    maxConcurrency = qMin(totalChunks, 8);
    concurrencyLimit = qMin(maxConcurrency, 4);
    successStreak = 0;
    const int retries = qBound(0, DatabaseManager::instance().getSetting("maxRetries", "3").toInt(), 10);
    chunkAttemptLimit = qBound(2, retries + 1, 8);

    // Validators recorded when the download first ran: If-Range on the resumed
    // requests makes the server refuse (200 OK) if the remote file changed, so
    // stale chunks can never be extended with bytes from a different file.
    QJsonObject state = readPersistedState(downloadId);
    respEtag = state.value("etag").toString();
    respLastModified = state.value("lastModified").toString();
    attachingIfRange = true;
    pendingRangeViolation = false;
    rangeViolationRestarted = false;
    forceNoRange = false;
    failureRetryable = false;

    // If the target already exists and is EXACTLY complete, this download
    // finished before the app stopped. Anything else (short OR oversized) is
    // not a verified result and must not be reported as done.
    if (QFile::exists(saveFilePath) && totalBytes > 0 && QFileInfo(saveFilePath).size() == totalBytes) {
        cleanupTempFiles();
        emit downloadProgress(id, totalBytes, totalBytes);
        emit downloadFinished(id);
        downloading = false;
        return;
    }

    if (!supportsRange || totalBytes <= 0) {
        Logger::instance().info("Server does not support resume after restart, restarting (id: " + QString::number(id) + ")");
        startDownload(downloadUrl, saveFilePath, totalChunks, downloadId);
        return;
    }

    QDir().mkpath(QFileInfo(saveFilePath).absolutePath());

    qint64 chunkSize = totalBytes / totalChunks;
    if (chunkSize < 1024) {
        totalChunks = 1;
        chunkSize = totalBytes;
    }

    downloadedBytes = 0;
    for (int i = 0; i < totalChunks; i++) {
        ChunkState chunk;
        chunk.index = i;
        chunk.startByte = i * chunkSize;
        chunk.endByte = (i == totalChunks - 1) ? (totalBytes - 1) : ((i + 1) * chunkSize - 1);

        // Recover how much of this chunk was written before the app stopped.
        // A file LARGER than its range means the on-disk data is not what the
        // range promised (interrupted write under a different layout, or a
        // corrupted/trimmed file): restart that chunk from scratch instead of
        // appending to bytes that cannot be part of a valid result.
        qint64 expected = chunk.endByte - chunk.startByte + 1;
        qint64 onDisk = 0;
        QFileInfo fi(chunkFilePath(i));
        if (fi.exists()) onDisk = fi.size();
        if (onDisk > expected) {
            Logger::instance().warning(QString("Chunk %1 on disk (%2 bytes) exceeds its range (%3 bytes); restarting that chunk")
                                           .arg(i).arg(onDisk).arg(expected));
            onDisk = 0;
        }
        chunk.downloaded = onDisk;
        downloadedBytes += chunk.downloaded;
        chunks.append(chunk);
    }

    if (downloadedBytes >= totalBytes) {
        // All chunks were already fully written; verify and merge them.
        if (!mergeChunks()) {
            emit downloadFailed(downloadId,
                tr("Failed to assemble the final file: on-disk size verification failed (see log for details)."));
            downloading = false;
            return;
        }
        emit downloadProgress(downloadId, totalBytes, totalBytes);
        emit downloadFinished(downloadId);
        downloading = false;
        return;
    }

    speedTimer->start(1000);
    hangTimer->start();
    emit downloadProgress(downloadId, downloadedBytes, totalBytes);
    pumpChunks();
}

void ChunkedDownloader::cancel() {
    downloading = false;
    paused = false;
    cancelled = true;
    speedTimer->stop();
    drainTimer->stop();
    hangTimer->stop();
    cleanupChunks();
    // Do NOT delete the partial .chunk files here: they are the resume data for
    // a subsequent app session. Explicit removal happens in discardPartialData()
    // (user cancel/remove) or after a completed merge (cleanupTempFiles).
    persistResumeState();
}

void ChunkedDownloader::discardPartialData() {
    cleanupTempFiles();
    QFile::remove(resumeStatePath());
}

void ChunkedDownloader::persistResumeState() const {
    if (downloadId <= 0) return;
    // Nothing to resume for a completed transfer: its chunk files are already
    // merged/removed, and a stale state file would make a future restore think
    // there is resumable data.
    if (totalBytes > 0 && downloadedBytes >= totalBytes) return;
    if (totalBytes > 0 && QFile::exists(saveFilePath) && QFileInfo(saveFilePath).size() >= totalBytes) return;

    QJsonObject state;
    state["version"] = 2;
    state["url"] = downloadUrl;
    state["filePath"] = saveFilePath;
    state["chunks"] = totalChunks;
    state["totalBytes"] = QString::number(totalBytes);
    state["supportsRange"] = supportsRange;
    state["downloaded"] = QString::number(downloadedBytes);
    // Integrity metadata for the resume: the validators let the next session
    // send If-Range, and the per-chunk sizes record exactly what was on disk so
    // a resume can detect a chunk that was corrupted or written past its range.
    state["etag"] = respEtag;
    state["lastModified"] = respLastModified;
    {
        QJsonArray sizes;
        for (int i = 0; i < totalChunks; i++) {
            QFileInfo fi(chunkFilePath(i));
            sizes.append(QString::number(fi.exists() ? fi.size() : 0));
        }
        state["chunkSizes"] = sizes;
    }

    // QSaveFile writes a temporary and atomically renames it into place, so a
    // crash mid-write can never leave a truncated/corrupt state file behind.
    QSaveFile f(resumeStatePath());
    if (!f.open(QIODevice::WriteOnly)) return;
    if (f.write(QJsonDocument(state).toJson(QJsonDocument::Compact)) < 0) return;
    if (!f.commit()) {
        Logger::instance().warning("Could not write resume state atomically: " + resumeStatePath());
    }
}

bool ChunkedDownloader::hasPersistedData(int downloadId) {
    QString tempDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/temp";
    QDir().mkpath(tempDir);
    if (!QFile::exists(tempDir + "/" + QString::number(downloadId) + ".resume.json")) return false;
    QDirIterator it(tempDir, QStringList() << QString::number(downloadId) + "_*.chunk", QDir::Files);
    return it.hasNext();
}

QJsonObject ChunkedDownloader::readPersistedState(int downloadId) {
    QJsonObject empty;
    QString tempDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/temp";
    QFile f(tempDir + "/" + QString::number(downloadId) + ".resume.json");
    if (!f.open(QIODevice::ReadOnly)) return empty;
    QByteArray data = f.readAll();
    f.close();
    QJsonParseError err;
    QJsonDocument doc = QJsonDocument::fromJson(data, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) return empty;
    return doc.object();
}

QString ChunkedDownloader::resumeStatePath() const {
    QString tempDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/temp";
    return tempDir + "/" + QString::number(downloadId) + ".resume.json";
}

void ChunkedDownloader::onHangTimer() {
    if (paused || cancelled || !downloading) return;

    qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - lastActivityMs < 90000) return;

    // No data received for 90s: fail the stalled chunks instead of hanging forever.
    QList<QNetworkReply*> toAbort;
    for (ChunkState& chunk : chunks) {
        if (chunk.reply && !chunk.error) {
            chunk.error = true;
            chunk.retryable = true;
            chunk.retryAfterMs = -1;
            chunk.errorMessage = tr("Chunk timed out (no data received for 90s)");
            toAbort.append(chunk.reply);
        }
    }
    for (QNetworkReply* reply : toAbort) {
        reply->abort();
    }
    emit downloadProgress(downloadId, downloadedBytes, totalBytes);
}

bool ChunkedDownloader::isDownloading() const { return downloading && !paused; }
bool ChunkedDownloader::isPaused() const { return paused; }
qint64 ChunkedDownloader::getDownloadedBytes() const { return downloadedBytes; }
qint64 ChunkedDownloader::getTotalBytes() const { return totalBytes; }
qint64 ChunkedDownloader::getSpeed() const { return speed; }

void ChunkedDownloader::setSpeedLimit(qint64 bytesPerSecond) {
    if (bytesPerSecond == limitBytesPerSec) return;

    limitBytesPerSec = qMax<qint64>(0, bytesPerSecond);
    throttleActive = limitBytesPerSec > 0;

    if (throttleActive) {
        refreshThrottleBudget();
    } else {
        // Unlimited: stop throttling and immediately drain any buffered data.
        drainTimer->stop();
        throttleRemaining = 0;
        drainAvailableData(Q_INT64_C(1) << 62);
    }
}

void ChunkedDownloader::refreshThrottleBudget() {
    if (!throttleActive) return;
    qint64 elapsedMs = qMax<qint64>(1, throttleTimer.elapsed());
    // Guard against overflow for absurdly large limits.
    qint64 allowance = (limitBytesPerSec > Q_INT64_C(0x7FFFFFFF))
        ? Q_INT64_C(1) << 62
        : (limitBytesPerSec * elapsedMs) / 1000;
    if (allowance > throttleRemaining) {
        throttleRemaining = allowance - throttleRemaining;
        throttleBudget = throttleRemaining;
    }
    throttleTimer.restart();
}

void ChunkedDownloader::drainAvailableData(qint64 maxBytes) {
    qint64 budgetLeft = maxBytes;
    lastActivityMs = QDateTime::currentMSecsSinceEpoch();
    for (ChunkState& chunk : chunks) {
        if (budgetLeft <= 0) break;
        if (!chunk.reply || !chunk.file) continue;
        if (chunk.reply->bytesAvailable() <= 0) continue;

        qint64 toRead = qMin<qint64>(budgetLeft, chunk.reply->bytesAvailable());
        QByteArray data = chunk.reply->read(toRead);
        if (data.isEmpty()) continue;
        chunk.file->write(data);
        chunk.downloaded += data.size();
        downloadedBytes += data.size();
        budgetLeft -= data.size();
        emit downloadProgress(downloadId, downloadedBytes, totalBytes);
    }
}

void ChunkedDownloader::onDrainTimer() {
    if (!downloading || paused || !throttleActive) {
        drainTimer->stop();
        return;
    }

    refreshThrottleBudget();
    if (throttleRemaining > 0) {
        drainAvailableData(throttleRemaining);
        throttleRemaining = 0;
    }

    // If any chunk still has buffered data, keep the drain timer running so the
    // data is consumed across windows. Otherwise stop it.
    bool buffered = false;
    for (const ChunkState& chunk : chunks) {
        if (chunk.reply && chunk.file && chunk.reply->bytesAvailable() > 0) {
            buffered = true;
            break;
        }
    }
    if (!buffered) {
        drainTimer->stop();
    }
}

void ChunkedDownloader::resetThrottleState() {
    limitBytesPerSec = 0;
    throttleActive = false;
    throttleRemaining = 0;
    throttleBudget = 0;
    drainTimer->stop();
    throttleTimer.restart();
}
