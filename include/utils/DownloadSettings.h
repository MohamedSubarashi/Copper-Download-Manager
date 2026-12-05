#ifndef DOWNLOADSETTINGS_H
#define DOWNLOADSETTINGS_H

#include <QString>
#include <QtGlobal>

// Pure resolution of the per-download chunk count. Kept separate from
// DownloadManager so the "honor the user's Default download chunks setting"
// contract can be unit-tested without a database or a live download.
namespace DownloadSettings {

// `requested` <= 0 means "use the user's configured HTTP chunk count".
// Non-HTTP engines (yt-dlp, torrent) keep the historical default of 16.
inline int resolveChunks(const QString& type, int requested, int configured) {
    const bool http = type == QLatin1String("HTTP") || type == QLatin1String("HTTPS") ||
                      type == QLatin1String("FTP");
    if (http) {
        return (requested <= 0) ? qBound(1, configured, 128) : qBound(1, requested, 128);
    }
    return qBound(1, requested > 0 ? requested : 16, 128);
}

} // namespace DownloadSettings

#endif // DOWNLOADSETTINGS_H
