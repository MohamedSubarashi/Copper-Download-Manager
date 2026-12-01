#include "utils/CapturePreflight.h"

#include <QEventLoop>
#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>
#include <QUrl>

namespace CapturePreflight {
namespace {

bool isHtmlContentType(const QString& value) {
    const QString mime = value.section(';', 0, 0).trimmed().toLower();
    return mime == QLatin1String("text/html") ||
           mime == QLatin1String("application/xhtml+xml");
}

}  // namespace

bool isWebPageUrl(const QString& url) {
    const QString ext = QFileInfo(QUrl(url).path()).suffix().toLower();
    return ext == QLatin1String("html") || ext == QLatin1String("htm") ||
           ext == QLatin1String("xhtml");
}

Result evaluate(const QString& url, const Probe& probe, const Settings& settings) {
    if (settings.skipWebPages && isWebPageUrl(url)) {
        return {false, QStringLiteral("Web pages are not captured")};
    }

    // HEAD can fail (authenticated links often reject it), report a redirect
    // status, or omit metadata entirely. None of those is proof of a small file
    // or a web page, so the capture proceeds.
    if (!probe.complete || probe.status < 200 || probe.status >= 300) {
        return {};
    }

    if (settings.skipWebPages && isHtmlContentType(probe.contentType)) {
        return {false, QStringLiteral("Web pages are not captured")};
    }

    if (settings.minSizeEnabled && probe.contentLength >= 0 &&
        probe.contentLength < settings.minSizeBytes) {
        return {false, QStringLiteral("File is smaller than the minimum capture size")};
    }

    return {};
}

Probe head(const QString& url, const QMap<QByteArray, QByteArray>& headers,
           int timeoutMs) {
    Probe probe;
    const QUrl qurl(url);
    if (!qurl.isValid() || (qurl.scheme() != QLatin1String("http") &&
                            qurl.scheme() != QLatin1String("https"))) {
        return probe;
    }

    QNetworkAccessManager nam;
    QNetworkRequest request(qurl);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    for (auto it = headers.constBegin(); it != headers.constEnd(); ++it) {
        request.setRawHeader(it.key(), it.value());
    }

    QNetworkReply* reply = nam.head(request);
    if (!reply) return probe;

    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, reply, &QNetworkReply::abort);
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    timer.start(timeoutMs > 0 ? timeoutMs : 1500);
    loop.exec();
    timer.stop();

    probe.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    probe.contentType = reply->header(QNetworkRequest::ContentTypeHeader).toString();
    const QVariant length = reply->header(QNetworkRequest::ContentLengthHeader);
    if (length.isValid()) probe.contentLength = length.toLongLong();
    probe.complete = reply->error() == QNetworkReply::NoError;

    reply->deleteLater();
    return probe;
}

}  // namespace CapturePreflight
