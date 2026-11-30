#ifndef INJECTEDHEADERS_H
#define INJECTEDHEADERS_H

#include <QByteArray>
#include <QJsonObject>
#include <QMap>
#include <QString>

// Validates the optional per-download context sent by a browser extension.
//
// These headers are applied to a single download only (never persisted to the
// database and never written to logs). Keeping the parsing here makes the
// security rules unit-testable without starting the GUI or the local server.
namespace InjectedHeaders {

struct Result {
    QMap<QByteArray, QByteArray> headers;
    QString error;
    bool ok() const { return error.isEmpty(); }
};

// Reads `userAgent`, `referer`, `headers` and `cookies` from a /api/download
// request object. Explicit `headers` entries win over the convenience fields.
Result fromJson(const QJsonObject& object);

// Human-safe summary for diagnostics: names and value lengths only. Never log
// raw values (they contain cookies and authentication tokens).
QString redactedSummary(const QMap<QByteArray, QByteArray>& headers);

}  // namespace InjectedHeaders

#endif  // INJECTEDHEADERS_H
