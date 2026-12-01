#ifndef CAPTUREPREFLIGHT_H
#define CAPTUREPREFLIGHT_H

#include <QByteArray>
#include <QMap>
#include <QString>
#include <QtGlobal>

// Bounded checks applied to browser-originated captures before the download is
// registered. A refusal makes the local API return 400, which tells the browser
// extension to leave the click to the browser.
namespace CapturePreflight {

struct Settings {
    bool minSizeEnabled = false;
    qint64 minSizeBytes = 0;
    bool skipWebPages = false;
};

struct Probe {
    bool complete = false;
    int status = 0;
    QString contentType;
    qint64 contentLength = -1;
};

struct Result {
    bool allow = true;
    QString reason;
};

// Pure policy, unit-testable without a network. Unknown length/content type
// means "allow": refusing needs a positive signal, not the absence of one.
Result evaluate(const QString& url, const Probe& probe, const Settings& settings);

// Obvious page URLs (as opposed to extensionless pages discovered via HEAD).
bool isWebPageUrl(const QString& url);

// Issues a bounded HEAD request with the same per-download headers. No raw
// cookie/token values are logged here.
Probe head(const QString& url, const QMap<QByteArray, QByteArray>& headers,
           int timeoutMs = 1500);

}  // namespace CapturePreflight

#endif  // CAPTUREPREFLIGHT_H
