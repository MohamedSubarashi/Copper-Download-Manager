#ifndef RETRYPOLICY_H
#define RETRYPOLICY_H

#include <QByteArray>
#include <QDateTime>
#include <QString>
#include <QStringList>
#include <QTimeZone>
#include <QtGlobal>

// Pure retry/backoff decisions shared by the HTTP download engine and the unit
// tests. Keeping these free of Qt object state makes the policy testable in
// isolation and keeps ChunkedDownloader's network code focused on I/O.
namespace RetryPolicy {

// HTTP statuses where retrying the same range later is worthwhile: rate limits,
// request timeouts, and transient server-side failures. Everything else (404,
// 403, malformed range) is a permanent answer for this transfer.
inline bool isRetryableHttpStatus(int status) {
    switch (status) {
        case 408:   // Request Timeout
        case 425:   // Too Early
        case 429:   // Too Many Requests
        case 500:
        case 502:
        case 503:
        case 504:
            return true;
        default:
            return false;
    }
}

// Parse a Retry-After header value (delta seconds or an HTTP-date) into a
// bounded delay in milliseconds. Returns -1 when the value is unusable.
// `nowUtc` is passed in so the date form is deterministic in tests.
inline qint64 parseRetryAfterMs(const QByteArray& value, const QDateTime& nowUtc) {
    const QString text = QString::fromLatin1(value).trimmed();
    if (text.isEmpty()) return -1;

    bool ok = false;
    const int seconds = text.toInt(&ok);
    if (ok) return qBound<qint64>(qint64(0), qint64(seconds) * 1000, qint64(120000));

    // HTTP-date (IMF-fixdate). QNetworkReply does not decode Retry-After, and
    // Qt's RFC2822 parser rejects some valid spellings (notably a literal
    // "GMT"), so try the common forms explicitly.
    QDateTime when = QDateTime::fromString(text, Qt::RFC2822Date);
    if (!when.isValid()) {
        const bool utc = text.contains(QLatin1String("GMT"), Qt::CaseInsensitive) ||
                         text.contains(QLatin1String("UTC"), Qt::CaseInsensitive);
        static const QStringList formats = {
            QStringLiteral("ddd, dd MMM yyyy HH:mm:ss 'GMT'"),
            QStringLiteral("dd MMM yyyy HH:mm:ss 'GMT'"),
            QStringLiteral("ddd, dd MMM yyyy HH:mm:ss"),
            QStringLiteral("dd MMM yyyy HH:mm:ss"),
        };
        for (const QString& format : formats) {
            when = QDateTime::fromString(text, format);
            if (!when.isValid()) continue;
            if (utc) when.setTimeZone(QTimeZone::UTC);
            break;
        }
    }
    if (when.isValid()) {
        const qint64 ms = nowUtc.msecsTo(when.toUTC());
        return qBound<qint64>(qint64(0), ms, qint64(120000));
    }
    return -1;
}

// Exponential backoff (2s, 4s, 8s, ...) capped at a minute with a small
// per-range stagger, so a batch of failed ranges does not retry in lockstep.
inline qint64 backoffDelayMs(int attempts, int index) {
    const int shift = qBound(1, attempts, 6);
    const qint64 base = qMin<qint64>(qint64(60000), qint64(1000) << shift);
    return base + (index % 8) * 250;
}

} // namespace RetryPolicy

#endif // RETRYPOLICY_H
