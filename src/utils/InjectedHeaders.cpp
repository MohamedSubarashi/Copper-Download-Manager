#include "utils/InjectedHeaders.h"

#include <QJsonArray>
#include <QRegularExpression>
#include <QUrl>

namespace {

constexpr int kMaxHeaders = 32;
constexpr int kMaxHeaderNameBytes = 128;
constexpr int kMaxHeaderValueBytes = 8192;
constexpr int kMaxTotalHeaderBytes = 64 * 1024;

const QRegularExpression& headerNamePattern() {
    static const QRegularExpression re(QStringLiteral("^[!#$%&'*+\\-.^_`|~0-9A-Za-z]+$"));
    return re;
}

const QRegularExpression& cookieNamePattern() {
    static const QRegularExpression re(QStringLiteral("^[!#$%&'*+\\-.^_`|~0-9A-Za-z]+$"));
    return re;
}

bool safeHeaderValue(const QString& value) {
    const QByteArray bytes = value.toUtf8();
    if (bytes.isEmpty() || bytes.size() > kMaxHeaderValueBytes) return false;
    for (unsigned char c : bytes) {
        // CR/LF must never reach QNetworkRequest: it would let a local caller
        // smuggle extra HTTP request lines into an outbound transfer. NUL is
        // equally invalid in an HTTP header value.
        if (c == '\r' || c == '\n' || c == '\0') return false;
    }
    return true;
}

bool safeCookieValue(const QString& value) {
    const QByteArray bytes = value.toUtf8();
    if (bytes.isEmpty() || bytes.size() > kMaxHeaderValueBytes) return false;
    for (unsigned char c : bytes) {
        // RFC 6265 cookie-octet, minus separators and controls.
        const bool allowed =
            c == 0x21 ||
            (c >= 0x23 && c <= 0x2B) ||
            (c >= 0x2D && c <= 0x3A) ||
            (c >= 0x3C && c <= 0x5B) ||
            (c >= 0x5D && c <= 0x7E);
        if (!allowed) return false;
    }
    return true;
}

bool blockedHeader(const QString& lowerName) {
    static const QStringList blocked{
        QStringLiteral("host"),
        QStringLiteral("connection"),
        QStringLiteral("proxy-connection"),
        QStringLiteral("keep-alive"),
        QStringLiteral("transfer-encoding"),
        QStringLiteral("upgrade"),
        QStringLiteral("te"),
        QStringLiteral("trailer"),
        QStringLiteral("range"),
        QStringLiteral("if-range"),
        QStringLiteral("content-length"),
        QStringLiteral("expect"),
        QStringLiteral("proxy-authorization"),
    };
    return blocked.contains(lowerName);
}

QString jsonString(const QJsonObject& object, const QString& key, bool& present) {
    present = object.contains(key);
    if (!present) return QString();
    if (!object.value(key).isString()) {
        present = false;
        return QString();
    }
    return object.value(key).toString();
}

}  // namespace

namespace InjectedHeaders {

Result fromJson(const QJsonObject& object) {
    Result out;
    // Keyed by lower-case name (HTTP names are case-insensitive) while keeping
    // the caller's casing for the final QNetworkRequest raw header.
    QMap<QString, QPair<QString, QByteArray>> byName;
    int totalBytes = 0;

    auto put = [&](const QString& name, const QByteArray& value) -> QString {
        const QString lower = name.toLower();
        if (byName.contains(lower)) {
            // Explicit headers are parsed after the convenience fields, so a
            // later entry deliberately overrides an earlier one.
            byName.insert(lower, qMakePair(name, value));
            return QString();
        }
        if (blockedHeader(lower)) {
            return QStringLiteral("Header '%1' is not allowed").arg(name);
        }
        const int cost = name.toUtf8().size() + value.size();
        if (byName.size() >= kMaxHeaders || totalBytes + cost > kMaxTotalHeaderBytes) {
            return QStringLiteral("Too many or too large request headers");
        }
        byName.insert(lower, qMakePair(name, value));
        totalBytes += cost;
        return QString();
    };

    bool present = false;
    const QString userAgent = jsonString(object, QStringLiteral("userAgent"), present);
    // A present-but-empty convenience field means "not supplied". Older
    // browser-extension builds sent empty strings on normal downloads; treating
    // those as invalid broke every capture. Non-empty values are still fully
    // validated below.
    if (present && !userAgent.trimmed().isEmpty()) {
        if (!safeHeaderValue(userAgent) || userAgent.toUtf8().size() > 512) {
            out.error = QStringLiteral("Invalid userAgent");
            return out;
        }
        const QString err = put(QStringLiteral("User-Agent"), userAgent.toUtf8());
        if (!err.isEmpty()) { out.error = err; return out; }
    }

    const QString referer = jsonString(object, QStringLiteral("referer"), present);
    if (present && !referer.trimmed().isEmpty()) {
        if (!safeHeaderValue(referer) || referer.toUtf8().size() > 8192 ||
            (!referer.startsWith(QStringLiteral("http://"), Qt::CaseInsensitive) &&
             !referer.startsWith(QStringLiteral("https://"), Qt::CaseInsensitive))) {
            out.error = QStringLiteral("Invalid referer");
            return out;
        }
        const QString err = put(QStringLiteral("Referer"), referer.toUtf8());
        if (!err.isEmpty()) { out.error = err; return out; }
    }

    if (object.contains(QStringLiteral("cookies"))) {
        const QJsonValue cookies = object.value(QStringLiteral("cookies"));
        if (!cookies.isObject()) {
            out.error = QStringLiteral("cookies must be an object");
            return out;
        }
        QStringList pairs;
        const QJsonObject cookieObj = cookies.toObject();
        for (auto it = cookieObj.constBegin(); it != cookieObj.constEnd(); ++it) {
            if (!it.value().isString() ||
                !cookieNamePattern().match(it.key()).hasMatch() ||
                !safeCookieValue(it.value().toString())) {
                out.error = QStringLiteral("Invalid cookie value");
                return out;
            }
            pairs << it.key() + QStringLiteral("=") + it.value().toString();
        }
        if (!pairs.isEmpty()) {
            const QByteArray value = pairs.join(QStringLiteral("; ")).toUtf8();
            const QString err = put(QStringLiteral("Cookie"), value);
            if (!err.isEmpty()) { out.error = err; return out; }
        }
    }

    if (object.contains(QStringLiteral("headers"))) {
        const QJsonValue headers = object.value(QStringLiteral("headers"));
        if (!headers.isObject()) {
            out.error = QStringLiteral("headers must be an object");
            return out;
        }
        const QJsonObject headerObj = headers.toObject();
        for (auto it = headerObj.constBegin(); it != headerObj.constEnd(); ++it) {
            const QString name = it.key();
            if (name.isEmpty() || name.toUtf8().size() > kMaxHeaderNameBytes ||
                !headerNamePattern().match(name).hasMatch() ||
                !it.value().isString() || !safeHeaderValue(it.value().toString())) {
                out.error = QStringLiteral("Invalid request header");
                return out;
            }
            const QByteArray value = it.value().toString().toUtf8();
            const QString err = put(name, value);
            if (!err.isEmpty()) { out.error = err; return out; }
        }
    }

    for (auto it = byName.constBegin(); it != byName.constEnd(); ++it) {
        out.headers.insert(it.value().first.toUtf8(), it.value().second);
    }
    return out;
}

QString redactedSummary(const QMap<QByteArray, QByteArray>& headers) {
    QStringList parts;
    for (auto it = headers.constBegin(); it != headers.constEnd(); ++it) {
        parts << QString::fromLatin1(it.key()) + QStringLiteral("(") +
                  QString::number(it.value().size()) + QStringLiteral(" bytes)");
    }
    return parts.join(QStringLiteral(", "));
}

}  // namespace InjectedHeaders
