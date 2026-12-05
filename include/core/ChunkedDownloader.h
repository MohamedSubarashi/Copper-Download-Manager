#ifndef CHUNKEDDOWNLOADER_H
#define CHUNKEDDOWNLOADER_H

#include <QObject>
#include <QByteArray>
#include <QMap>
#include <QString>
#include <QVector>
#include <QTimer>
#include <QElapsedTimer>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QFile>
#include <QJsonObject>

struct ChunkState {
    int index = 0;
    qint64 startByte = 0;
    qint64 endByte = -1;
    qint64 downloaded = 0;
    // Byte offset the in-flight request actually asked for (startByte +
    // downloaded on resume); the response's Content-Range must match it.
    qint64 requestStart = -1;
    // Whether the in-flight request carried a Range header; only then does a
    // 206 + exact Content-Range contract exist to validate.
    bool requestedRange = false;
    QNetworkReply* reply = nullptr;
    QFile* file = nullptr;
    bool error = false;
    // Set once the response headers of the in-flight request have been checked
    // (206 + exact Content-Range); no body byte is consumed before that.
    bool responseValidated = false;
    // A chunk that has delivered its whole range (or, for a single-stream
    // transfer, a clean end of body). Distinct from a merely idle chunk.
    bool completed = false;
    // Transient failure (429/5xx/timeout/connection drop) that may be retried
    // without discarding the bytes already written for this chunk.
    bool retryable = false;
    // Set when a retryable failure exhausted the per-chunk attempt limit. The
    // whole transfer may still be worth retrying later (unlike a permanent
    // 404/403/malformed-range answer), which DownloadManager uses to decide
    // between scheduleRetry and a final failure.
    bool exhausted = false;
    int attempts = 0;
    // Earliest time this chunk may be requested again (epoch ms).
    qint64 retryAtMs = 0;
    // Server-supplied Retry-After in milliseconds (-1 when absent).
    qint64 retryAfterMs = -1;
    QString errorMessage;
};

class ChunkedDownloader : public QObject {
    Q_OBJECT
public:
    explicit ChunkedDownloader(QObject* parent = nullptr);
    ~ChunkedDownloader();

    void startDownload(const QString& url, const QString& filePath, int chunks = 16, int downloadId = 0);
    void resumeFromState(const QString& url, const QString& filePath, int chunks, qint64 totalSize, bool range, int downloadId);
    void pause();
    void resume();
    void cancel();
    void discardPartialData();
    bool isDownloading() const;
    bool isPaused() const;
    qint64 getDownloadedBytes() const;
    qint64 getTotalBytes() const;
    qint64 getSpeed() const;
    void setSpeedLimit(qint64 bytesPerSecond);
    // One-shot headers supplied by the browser extension (cookies, Referer,
    // User-Agent). Applied to HEAD, fallback GET and every chunk request.
    void setRequestHeaders(const QMap<QByteArray, QByteArray>& headers);
    // Whether the last downloadFailed() came from a transient condition worth
    // a whole-transfer retry (rate limit/5xx/timeout) rather than a permanent
    // answer (404/403/malformed range). Valid while the downloader is alive.
    bool lastFailureRetryable() const { return failureRetryable; }

    // Persists the metadata needed to resume this download after an app
    // restart (url, target path, chunk count, total size, range support).
    void persistResumeState() const;
    // Returns true when a previous session left resumable .chunk data on disk.
    static bool hasPersistedData(int downloadId);
    // Reads the saved resume metadata for a download id (empty object if absent).
    static QJsonObject readPersistedState(int downloadId);

signals:
    void downloadProgress(int id, qint64 downloaded, qint64 total);
    void downloadFinished(int id);
    void downloadFailed(int id, const QString& error);
    void speedUpdated(qint64 speed);
    void filePathChanged(int id, const QString& newPath);

private slots:
    void onChunkReadyRead();
    void onChunkFinished();
    void onChunkError(QNetworkReply::NetworkError error);
    void onSpeedTimer();
    void onHeadFinished();
    void onDrainTimer();
    void onHangTimer();

private:
    void setupChunks(qint64 totalSize);
    bool startChunkRequest(ChunkState& chunk);
    bool validateChunkResponse(ChunkState& chunk);
    bool mergeChunks();
    void cleanupChunks();
    void cleanupTempFiles();
    QString chunkFilePath(int index) const;
    QString resumeStatePath() const;
    QNetworkRequest buildChunkRequest(qint64 fromByte, qint64 toByte) const;
    void prepareRequest(QNetworkRequest& request) const;
    void checkFallbackReply(QNetworkReply* reply);
    QString extractFilenameFromContentDisposition(const QByteArray& header);
    QString extractUrlFromHtml(const QByteArray& html);
    bool isHtmlResponse(QNetworkReply* reply);
    void refreshThrottleBudget();
    void drainAvailableData(qint64 maxBytes);
    void resetThrottleState();
    // Starts as many pending chunks as the adaptive window allows. Retries are
    // scheduled through the single-shot pump timer so a batch of 429s cannot
    // immediately re-hammer the server.
    void pumpChunks();
    void evaluateCompletion();
    void schedulePump(qint64 delayMs);
    bool isChunkComplete(const ChunkState& chunk) const;
    bool hasPermanentError() const;
    void noteChunkSuccess();
    void noteRateLimit();
    qint64 retryDelayMs(const ChunkState& chunk) const;
    qint64 parseRetryAfterMs(const QByteArray& value) const;
    static bool isRetryableStatus(int status);
    static bool isTransientNetworkError(QNetworkReply::NetworkError error);

    QString downloadUrl;
    QString saveFilePath;
    int totalChunks;
    int downloadId;
    bool downloading;
    bool paused;
    bool cancelled;
    bool supportsRange;
    // Validators from the HEAD/fallback response, sent as If-Range on resumed
    // requests so a remote file that changed between sessions cannot be
    // silently appended to stale partial chunks (the server answers 200 OK,
    // which the response validation treats as a range violation).
    QString respEtag;
    QString respLastModified;
    bool pendingRangeViolation = false;   // a 200-for-ranged response arrived
    bool rangeViolationRestarted = false; // the one clean restart was consumed
    bool forceNoRange = false;            // learned: server ignores Range headers
    bool failureRetryable = false;        // last failure deserves a whole retry
    // Attach If-Range validators to chunk requests (resume paths only, where
    // stale partial data exists); fresh downloads must not send it.
    bool attachingIfRange = false;
    qint64 totalBytes;
    qint64 downloadedBytes;
    qint64 lastSpeedBytes;
    qint64 speed;
    qint64 lastActivityMs;

    QNetworkAccessManager* nam;
    QVector<ChunkState> chunks;
    QMap<QByteArray, QByteArray> requestHeaders;
    QTimer* speedTimer;
    QTimer* hangTimer;
    QNetworkReply* headReply;
    // Adaptive concurrency. A slow start avoids the burst of range requests
    // that gets strict CDNs to answer 429; a 429 collapses the window to one
    // connection, and sustained successes ramp it back up.
    int maxConcurrency;
    int concurrencyLimit;
    int successStreak;
    int chunkAttemptLimit;
    QTimer* pumpTimer;

    qint64 limitBytesPerSec;
    QElapsedTimer throttleTimer;
    qint64 throttleBudget;
    qint64 throttleRemaining;
    QTimer* drainTimer;
    bool throttleActive;
};

#endif
