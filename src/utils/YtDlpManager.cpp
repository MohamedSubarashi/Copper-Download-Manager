#include "utils/YtDlpManager.h"
#include "utils/YtDlpArgs.h"
#include "utils/Logger.h"
#include "utils/FfmpegManager.h"
#include "utils/UserAgent.h"
#include "utils/DependencyVerifier.h"
#include "db/DatabaseManager.h"
#include <QStandardPaths>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QOperatingSystemVersion>
#include <QProcessEnvironment>
#include <QNetworkAccessManager>
#include <QNetworkRequest>
#include <QNetworkReply>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QRegularExpression>
#include <algorithm>

namespace {

// yt-dlp prints "NA" for unknown values in templates.
qint64 parseNum(const QString& s, qint64 def = -1) {
    if (s.isEmpty() || s == "NA") return def;
    bool ok = false;
    double v = s.toDouble(&ok);
    if (!ok) return def;
    if (v < 0) return def;
    return (qint64)v;
}

int parseInt(const QString& s, int def = -1) {
    if (s.isEmpty() || s == "NA") return def;
    bool ok = false;
    int v = s.toInt(&ok);
    return ok ? v : def;
}

// Kill the child and its descendants. On Windows terminate()/kill() only reach
// the direct process, which would orphan the ffmpeg child yt-dlp spawns for
// merging; taskkill /T takes the whole tree down.
void killProcessTree(QProcess* p) {
    if (!p || p->state() == QProcess::NotRunning) return;
#ifdef PLATFORM_WINDOWS
    if (p->processId() > 0) {
        QProcess::execute("taskkill", QStringList() << "/T" << "/F" << "/PID" << QString::number(p->processId()));
    }
    p->waitForFinished(3000);
#else
    p->terminate();
    if (!p->waitForFinished(3000)) p->kill();
#endif
}

}  // namespace

YtDlpManager::YtDlpManager() : isDownloading(false), nam(new QNetworkAccessManager(this)), activeReply(nullptr) {}

YtDlpManager& YtDlpManager::instance() {
    static YtDlpManager instance;
    return instance;
}

QString YtDlpManager::getToolsDir() {
#ifdef PLATFORM_WINDOWS
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + "/tools";
#else
    return QStandardPaths::writableLocation(QStandardPaths::HomeLocation) + "/.copper/tools";
#endif
}

QString YtDlpManager::getYtDlpPath() {
    QString dir = getToolsDir();
    QDir().mkpath(dir);
#ifdef PLATFORM_WINDOWS
    return dir + "/yt-dlp.exe";
#else
    return dir + "/yt-dlp";
#endif
}

bool YtDlpManager::isInstalled() {
    return QFile::exists(getYtDlpPath());
}

QString YtDlpManager::getVersion() {
    if (!isInstalled()) return "Not installed";
    QProcess process;
    process.start(getYtDlpPath(), QStringList() << "--version");
    process.waitForFinished(5000);
    return process.readAllStandardOutput().trimmed();
}

void YtDlpManager::installOrUpdate() {
    if (isDownloading) {
        Logger::instance().info("yt-dlp installation already in progress");
        return;
    }

    isDownloading = true;
    Logger::instance().info("Installing/updating yt-dlp...");
    emit installationProgress(tr("Checking latest version..."));

    QNetworkRequest request(QUrl("https://api.github.com/repos/yt-dlp/yt-dlp/releases/latest"));
    request.setRawHeader("Accept", "application/vnd.github.v3+json");
    request.setRawHeader("User-Agent", Copper::bareUserAgent().toUtf8());

    QNetworkReply* reply = nam->get(request);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        reply->deleteLater();

        if (reply->error() != QNetworkReply::NoError) {
            Logger::instance().error("yt-dlp version check failed: " + reply->errorString());
            emit installationProgress(tr("Version check failed: %1").arg(reply->errorString()));
            emit errorOccurred(reply->errorString());
            isDownloading = false;
            return;
        }

        QJsonDocument doc = QJsonDocument::fromJson(reply->readAll());
        QJsonObject release = doc.object();
        QString tagName = release["tag_name"].toString();
        QJsonArray assets = release["assets"].toArray();

        // If yt-dlp is already installed, only re-download when a newer release exists.
        if (isInstalled()) {
            QString installed = getVersion().trimmed();
            if (installed == tagName || (installed.compare(tagName) >= 0)) {
                Logger::instance().info("yt-dlp is up to date: " + installed + " == latest " + tagName + " (skipping download)");
                emit installationProgress(tr("Already up to date: %1").arg(installed));
                isDownloading = false;
                return;
            }
            Logger::instance().info("yt-dlp update available: installed=" + installed + ", latest=" + tagName);
        }

        QString assetUrl;
        QString fileName;
#ifdef PLATFORM_WINDOWS
        QString assetName = "yt-dlp.exe";
#else
        QString assetName = "yt-dlp";
#endif

        QString sumsUrl;
        for (const QJsonValue& asset : assets) {
            QJsonObject a = asset.toObject();
            if (a["name"].toString() == assetName) {
                assetUrl = a["browser_download_url"].toString();
                fileName = a["name"].toString();
            } else if (a["name"].toString() == "SHA2-256SUMS") {
                // Checksums published with this exact release; the binary is
                // verified against them before it touches disk.
                sumsUrl = a["browser_download_url"].toString();
            }
        }

        if (assetUrl.isEmpty()) {
            Logger::instance().error("yt-dlp asset not found in release " + tagName);
            emit installationProgress(tr("Asset not found in release"));
            isDownloading = false;
            return;
        }

        Logger::instance().info("yt-dlp latest version: " + tagName + ", downloading from: " + assetUrl);
        emit installationProgress(tr("Downloading yt-dlp %1...").arg(tagName));
        startBinaryDownload(assetUrl, fileName, sumsUrl);
    });
}

void YtDlpManager::startBinaryDownload(const QString& url, const QString& fileName, const QString& sumsUrl) {
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setRawHeader("User-Agent", Copper::copperUserAgent().toUtf8());
    request.setRawHeader("Accept", "application/octet-stream");

    activeReply = nam->get(request);

    connect(activeReply, &QNetworkReply::downloadProgress, [this](qint64 received, qint64 total) {
        if (total > 0) {
            int pct = (int)((received * 100) / total);
            emit installationProgress(tr("Downloading: %1%").arg(pct));
        }
    });

    connect(activeReply, &QNetworkReply::finished, this, [this, fileName, sumsUrl]() {
        QNetworkReply* reply = activeReply;
        activeReply = nullptr;

        if (!reply) return;

        if (reply->error() != QNetworkReply::NoError) {
            Logger::instance().error("yt-dlp download failed: " + reply->errorString());
            emit installationProgress(tr("Download failed: %1").arg(reply->errorString()));
            emit errorOccurred(reply->errorString());
            isDownloading = false;
            reply->deleteLater();
            return;
        }

        const QByteArray data = reply->readAll();
        reply->deleteLater();

        // yt-dlp is executed, so the download must be verified against the
        // checksums published with the same release before it touches disk.
        // Fail closed: no published checksums, no install.
        if (sumsUrl.isEmpty()) {
            Logger::instance().error("yt-dlp release ships no SHA2-256SUMS; refusing to install an unverified binary");
            emit installationProgress(tr("Verification unavailable - install blocked"));
            emit errorOccurred(tr("The yt-dlp release has no published checksums; install blocked."));
            isDownloading = false;
            return;
        }
        QNetworkRequest sumsRequest(sumsUrl);
        sumsRequest.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
        sumsRequest.setRawHeader("User-Agent", Copper::copperUserAgent().toUtf8());
        sumsRequest.setTransferTimeout(60000);
        QNetworkReply* sumsReply = nam->get(sumsRequest);
        connect(sumsReply, &QNetworkReply::finished, this, [this, fileName, data, sumsReply]() {
            sumsReply->deleteLater();
            if (sumsReply->error() != QNetworkReply::NoError) {
                Logger::instance().error("yt-dlp checksum download failed: " + sumsReply->errorString());
                emit installationProgress(tr("Checksum download failed - install blocked"));
                emit errorOccurred(tr("Could not download yt-dlp checksums; install blocked."));
                isDownloading = false;
                return;
            }
            QString verifyError;
            if (!DependencyVerifier::verifyAgainstSumsText(sumsReply->readAll(), fileName, data, &verifyError)) {
                Logger::instance().error("yt-dlp install blocked: " + verifyError);
                emit installationProgress(tr("Verification failed - install blocked"));
                emit errorOccurred(verifyError);
                isDownloading = false;
                return;
            }

            QString toolsDir = getToolsDir();
            QDir().mkpath(toolsDir);
            QString filePath = toolsDir + "/" + fileName;

            QFile file(filePath);
            if (!file.open(QIODevice::WriteOnly)) {
                emit installationProgress(tr("Write error"));
                isDownloading = false;
                return;
            }
            file.write(data);
            file.close();

#ifdef PLATFORM_UNIX
            QFile::setPermissions(filePath, QFileDevice::ExeUser | QFileDevice::ExeOwner | QFileDevice::ExeOther | QFileDevice::ReadUser | QFileDevice::ReadOwner);
#endif

            if (isInstalled()) {
                emit installationProgress(tr("Installed: %1").arg(getVersion()));
                Logger::instance().info("yt-dlp installed successfully");
            } else {
                emit installationProgress(tr("Installation failed"));
            }

            isDownloading = false;
        });
    });
}

// ---------------------------------------------------------------------------
// Downloads
// ---------------------------------------------------------------------------

bool YtDlpManager::hasFfmpegFor(const QString& format) const {
    // Every supported format needs ffmpeg (mp3 transcodes; mp4/mkv/best mux the
    // separate video+audio streams). The previous expression returned false for
    // "mkv" and "best" unconditionally, so those formats were rejected even when
    // ffmpeg was installed.
    return YtDlpArgs::requiresFfmpeg(format) && FfmpegManager::instance().isInstalled();
}

QString YtDlpManager::getOutputTemplate(const QString& outputPath) const {
    // A bare path with no extension and no placeholder makes yt-dlp write an
    // extension-less file, which looks like the download never happened. Fall
    // back to a template in the parent directory so the file is named properly.
    if (outputPath.contains("%(")) return outputPath;
    if (!QFileInfo(outputPath).suffix().isEmpty()) return outputPath;
    QString outDir = QFileInfo(outputPath).absolutePath();
    if (outDir.isEmpty()) outDir = outputPath;
    return outDir + "/%(title)s.%(ext)s";
}

void YtDlpManager::startDownload(const QString& url, const QString& outputPath, int downloadId,
                                 const QString& format, const QMap<QByteArray, QByteArray>& extraHeaders) {
    if (!isInstalled()) {
        emit downloadFailed(downloadId, tr("yt-dlp not installed"));
        return;
    }

    if (!hasFfmpegFor(format)) {
        emit downloadFailed(downloadId,
            tr("FFmpeg is required for \"%1\" output but is not installed. "
            "Install it from Settings > Tools, then retry the download.").arg(format));
        return;
    }

    YtDlpJobSpec spec;
    spec.url = url;
    spec.outputTemplate = getOutputTemplate(outputPath);
    spec.format = format;
    spec.isPlaylist = false;
    spec.extraHeaders = extraHeaders;
    launchJob(downloadId, spec);
}

void YtDlpManager::startPlaylistJob(int jobId, const QString& playlistUrl, const QString& outputDir,
                                    int trackNumberWidth, const QString& format, int fragments,
                                    const QVector<int>& selectedItems, bool trackNumbers,
                                    const QMap<QByteArray, QByteArray>& extraHeaders) {
    // These two are reported through playlistFinished(), not downloadFailed():
    // DownloadManager ignores downloadFailed for folder rows (a folder reports
    // through playlistFinished), so emitting it here would leave the job sitting
    // in "Downloading" forever with no reason shown.
    if (!isInstalled()) {
        emit playlistFinished(jobId, false, tr("yt-dlp not installed"));
        return;
    }

    if (!hasFfmpegFor(format)) {
        emit playlistFinished(jobId, false,
            tr("FFmpeg is required for \"%1\" output but is not installed. "
            "Install it from Settings > Tools, then retry the download.").arg(format));
        return;
    }

    int width = trackNumberWidth > 0 ? trackNumberWidth : 3;
    YtDlpJobSpec spec;
    spec.url = playlistUrl;
    // yt-dlp can only number by playlist position. With track numbers on, this
    // template is only the shape the file is written in: DownloadManager renames
    // it to its number in the user's selection once it lands. Without them the
    // prefix must not appear at all (the checkbox used to do nothing here).
    spec.outputTemplate = trackNumbers
                              ? QString("%1/%(playlist_index)0%2d.%(title)s.%(ext)s")
                                    .arg(outputDir)
                                    .arg(width, 2, 10, QChar('0'))
                              : outputDir + "/%(title)s.%(ext)s";
    spec.format = format;
    spec.isPlaylist = true;
    spec.fragments = qBound(1, fragments, 16);
    spec.archivePath = outputDir + "/.copper-archive.txt";
    // Playlist positions are 1-based; drop duplicates and anything out of range.
    QVector<int> items;
    for (int idx : selectedItems) {
        if (idx > 0 && !items.contains(idx)) items.append(idx);
    }
    std::sort(items.begin(), items.end());
    spec.selectedItems = items;
    spec.extraHeaders = extraHeaders;
    launchJob(jobId, spec);
}

void YtDlpManager::launchJob(int id, const YtDlpJobSpec& spec) {
    // A restart of the same id replaces the old child (e.g. resume after pause).
    if (jobs.contains(id)) destroyJob(id);

    Logger::instance().info("Starting yt-dlp job: " + spec.url + " (format: " + spec.format +
                            (spec.isPlaylist ? ", playlist" : "") + ")");

    QProcess* process = new QProcess(this);

    YtDlpJob job;
    job.process = process;
    job.spec = spec;
    jobs.insert(id, job);

    // Hand yt-dlp the ffmpeg Copper installed in its own tools dir. Without this
    // yt-dlp cannot mux bestvideo+bestaudio and silently leaves the video and the
    // audio as two separate files (see YtDlpArgs::build).
    const bool ffmpegReady = FfmpegManager::instance().isInstalled();
    const QString ffmpegPath = ffmpegReady ? FfmpegManager::instance().getFfmpegPath() : QString();
    QStringList args = YtDlpArgs::build(spec, DatabaseManager::instance().getUserAgent(), ffmpegPath);

    if (ffmpegReady) {
        // Belt-and-suspenders: also put the tools dir on PATH so anything yt-dlp
        // spawns (including its own ffprobe lookup) resolves even if it ignores
        // --ffmpeg-location.
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        const QString toolsDir = QFileInfo(ffmpegPath).absolutePath();
        const QString key = QStringLiteral("PATH");
        const QString existing = env.value(key);
        env.insert(key, existing.isEmpty() ? toolsDir
                                           : toolsDir + QDir::listSeparator() + existing);
        process->setProcessEnvironment(env);
    }

    // Drain BOTH channels continuously. If stdout is never read the OS pipe
    // buffer fills and yt-dlp blocks, which hangs the transfer.
    connect(process, &QProcess::readyReadStandardOutput, this, [this, id]() { drainOutput(id, false); });
    connect(process, &QProcess::readyReadStandardError, this, [this, id]() { drainOutput(id, true); });

    armStallWatchdog(id);

    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, id](int exitCode, QProcess::ExitStatus) { finalizeJob(id, exitCode); });

    // Log the exact command line. "Was the user's selection honoured?" can only
    // be answered from what was actually asked for, and the URL alone does not
    // say it.
    QStringList printable;
    for (const QString& a : args) {
        printable << (a.contains(' ') ? "\"" + a + "\"" : a);
    }
    Logger::instance().info("yt-dlp argv: " + printable.join(" "));

    process->start(getYtDlpPath(), args);
}

void YtDlpManager::drainOutput(int id, bool isStdErr) {
    {
        auto it = jobs.find(id);
        if (it == jobs.end()) return;
        YtDlpJob& job = it.value();
        if (!job.process) return;

        const QByteArray data = isStdErr ? job.process->readAllStandardError()
                                         : job.process->readAllStandardOutput();
        if (data.isEmpty()) return;

        // First byte of output from the child proves it is alive and working.
        if (!job.sawOutput) {
            job.sawOutput = true;
            armStallWatchdog(id);
        }

        QString& buf = isStdErr ? job.errBuf : job.outBuf;
        buf += QString::fromUtf8(data);
        // Keep a bounded tail so a long line cannot grow without limit.
        if (buf.size() > 16384) buf = buf.right(4096);
    }

    // Split and dispatch outside the map lookup: a signal handler reached from
    // handleProtocolLine() can add or remove jobs, which may rehash the map and
    // invalidate any reference into it.
    QStringList lines;
    {
        auto it = jobs.find(id);
        if (it == jobs.end()) return;
        QString& buf = isStdErr ? it.value().errBuf : it.value().outBuf;
        int nl;
        while ((nl = buf.indexOf('\n')) >= 0) {
            lines << buf.left(nl).trimmed();
            buf.remove(0, nl + 1);
        }
    }

    for (const QString& line : lines) {
        if (line.isEmpty()) continue;
        handleLine(id, line, isStdErr);
    }
}

void YtDlpManager::handleLine(int id, const QString& line, bool isStdErr) {
    if (line.isEmpty()) return;
    auto it = jobs.find(id);
    if (it == jobs.end()) return;
    YtDlpJob& job = it.value();

    if (isStdErr) {
        job.errorTail += line + "\n";
        if (job.errorTail.size() > 4000) job.errorTail = job.errorTail.right(2000);
        // yt-dlp exits 0 even when it skips the mux step, so this warning is the
        // only signal that the video and audio were left as two files instead of
        // one. Record it so finalizeJob can fail the download with an actionable
        // message rather than reporting a silent success.
        if (line.contains("won't be merged", Qt::CaseInsensitive) ||
            line.contains("merging of multiple formats", Qt::CaseInsensitive) ||
            line.contains("ffmpeg is not installed", Qt::CaseInsensitive)) {
            job.ffmpegMissing = true;
        }
        return;
    }

    handleProtocolLine(id, line);

    // Anything printed at all means the child is alive, so re-arm the watchdog.
    // Only *consecutive* quiet periods count toward giving up: a long playlist
    // spans many videos, each with its own quiet moments (format negotiation,
    // throttled retry, merge), and treating two of those spread across the run
    // as a hang would kill a perfectly healthy job.
    if (auto jt = jobs.find(id); jt != jobs.end()) jt.value().stallTrips = 0;
    armStallWatchdog(id);
}

void YtDlpManager::handleProtocolLine(int id, const QString& line) {
    if (line.startsWith("COPPERPATH|")) {
        const QStringList parts = line.split('|');
        if (parts.size() >= 3) {
            int index = parseInt(parts[1]);
            emit videoPath(id, index, parts.mid(2).join('|'));
        }
        return;
    }

    if (line.startsWith("COPPER|")) {
        const QStringList parts = line.split('|');
        if (parts.size() < 9) return;
        emit videoProgress(id, parts[6], parts[1],
                           parseNum(parts[2]), parseNum(parts[3]),
                           parseNum(parts[4]), parseNum(parts[5]),
                           parseInt(parts[7]), parseInt(parts[8]));
        return;
    }

    // "[download] Destination: <path>" gives the real final file name, and for
    // playlist jobs the leading track number identifies which row it belongs to.
    if (line.startsWith("[download] Destination: ")) {
        QString path = line.mid(QString("[download] Destination: ").size()).trimmed();
        if (path.isEmpty()) return;
        int index = -1;
        int dot = path.indexOf('.');
        if (dot > 0) {
            bool allDigits = true;
            for (int i = 0; i < dot; i++) {
                if (!path.at(i).isDigit()) { allDigits = false; break; }
            }
            if (allDigits) index = path.left(dot).toInt();
        }
        emit videoPath(id, index, path);
        return;
    }

    static const QRegularExpression itemRe("^\\[download\\] Downloading item (\\d+) of (\\d+)");
    QRegularExpressionMatch m = itemRe.match(line);
    if (m.hasMatch()) {
        emit playlistItemStarted(id, m.captured(1).toInt(), m.captured(2).toInt());
    }
}

void YtDlpManager::finalizeJob(int id, int exitCode) {
    // Flush whatever is still buffered so the last progress/path lines and the
    // error text are not lost.
    drainOutput(id, false);
    drainOutput(id, true);

    QString tail;
    bool wasPaused = false;
    bool wasCancelled = false;
    bool isPlaylist = false;
    bool ffmpegMissing = false;
    {
        auto it = jobs.find(id);
        if (it == jobs.end()) return;
        tail = it.value().errorTail.trimmed();
        wasPaused = it.value().paused;
        wasCancelled = it.value().cancelled;
        isPlaylist = it.value().spec.isPlaylist;
        ffmpegMissing = it.value().ffmpegMissing;
        stopStallWatchdog(id);
        if (it.value().process) {
            it.value().process->deleteLater();
            it.value().process = nullptr;
        }
    }
    jobs.remove(id);

    // A pause or a cancel is not a failure: the caller restarts or drops the job.
    if (wasPaused || wasCancelled) {
        Logger::instance().info("yt-dlp job " + QString::number(id) + " stopped (" +
                                (wasPaused ? "paused" : "cancelled") + ")");
        return;
    }

    if (exitCode == 0 && !ffmpegMissing) {
        Logger::instance().info("yt-dlp job finished: " + QString::number(id));
        emit downloadFinished(id);
        if (isPlaylist) emit playlistFinished(id, true, QString());
    } else {
        QString err;
        if (ffmpegMissing) {
            // yt-dlp reported success but could not find ffmpeg, so it left the
            // video and audio as separate files. Surface the real cause instead of
            // pretending the merge worked.
            err = "yt-dlp could not find FFmpeg, so it left the video and audio as "
                  "separate files instead of merging them. Open Settings > Tools, "
                  "install (or reinstall) FFmpeg, then retry the download.";
        } else {
            err = tail;
            if (err.isEmpty()) err = QString("yt-dlp exited with code %1").arg(exitCode);
        }
        Logger::instance().error("yt-dlp job failed: " + err);
        emit downloadFailed(id, err);
        if (isPlaylist) emit playlistFinished(id, false, err);
    }
}

void YtDlpManager::destroyJob(int id) {
    auto it = jobs.find(id);
    if (it == jobs.end()) return;
    stopStallWatchdog(id);
    if (it.value().process) {
        QObject::disconnect(it.value().process, nullptr, this, nullptr);
        killProcessTree(it.value().process);
        it.value().process->deleteLater();
    }
    jobs.erase(it);
}

void YtDlpManager::armStallWatchdog(int id) {
    auto it = jobs.find(id);
    if (it == jobs.end()) return;
    YtDlpJob& job = it.value();

    if (job.paused || job.cancelled) return;

    if (!job.stallTimer) {
        job.stallTimer = new QTimer(this);
        job.stallTimer->setSingleShot(true);
        connect(job.stallTimer, &QTimer::timeout, this, [this, id]() {
            auto jt = jobs.find(id);
            if (jt == jobs.end()) return;
            if (jt.value().paused || jt.value().cancelled) return;

            jt.value().stallTrips++;
            if (jt.value().stallTrips == 1) {
                // yt-dlp is routinely silent for minutes while it extracts a page,
                // negotiates formats, waits out a throttled retry or runs ffmpeg.
                // Killing on the first quiet period is what used to abort healthy
                // playlist downloads, so the first trip only warns.
                Logger::instance().warning("yt-dlp job " + QString::number(id) +
                                           " has produced no output for a long time (still running)");
                armStallWatchdog(id);
                return;
            }

            Logger::instance().error("yt-dlp job " + QString::number(id) + " stalled repeatedly, killing it");
            stopStallWatchdog(id);
            // Let finalizeJob() report it as a genuine failure with a message that
            // explains itself, rather than leaving the row stuck on "Downloading".
            jt.value().errorTail = "yt-dlp produced no output for over 6 minutes and was stopped.\n"
                                   "(The partial file is kept - use Resume to continue it.)";
            if (jt.value().process) killProcessTree(jt.value().process);
        });
    }

    // Before the first byte of output the child may still be extracting; measured
    // silence of >2 minutes is normal, so that window is much wider.
    const int kSteadyStallMs = 180 * 1000;
    const int kStartupStallMs = 300 * 1000;
    job.stallTimer->start(job.sawOutput ? kSteadyStallMs : kStartupStallMs);
}

void YtDlpManager::stopStallWatchdog(int id) {
    auto it = jobs.find(id);
    if (it == jobs.end()) return;
    if (it.value().stallTimer) {
        it.value().stallTimer->stop();
        it.value().stallTimer->deleteLater();
        it.value().stallTimer = nullptr;
    }
}

void YtDlpManager::pauseDownload(int id) {
    auto it = jobs.find(id);
    if (it == jobs.end()) return;
    YtDlpJob& job = it.value();
    if (job.paused) return;

    job.paused = true;
    stopStallWatchdog(id);
    // Terminate rather than suspend the process: a suspended child stops writing
    // output (which used to trip the stall watchdog and get it killed), and its
    // sockets/ffmpeg children go stale. The .part files stay on disk and yt-dlp
    // continues them with --continue when the job is restarted.
    if (job.process) killProcessTree(job.process);
    Logger::instance().info("yt-dlp job paused: " + QString::number(id));
}

void YtDlpManager::resumeDownload(int id) {
    auto it = jobs.find(id);
    if (it == jobs.end()) return;
    YtDlpJob& job = it.value();
    if (!job.paused) return;
    launchJob(id, job.spec);
    Logger::instance().info("yt-dlp job resumed: " + QString::number(id));
}

void YtDlpManager::cancelDownload(int id) {
    auto it = jobs.find(id);
    if (it == jobs.end()) {
        return;
    }
    it.value().cancelled = true;
    Logger::instance().info("yt-dlp job cancelled: " + QString::number(id));
    destroyJob(id);
}

bool YtDlpManager::isRunning(int id) const {
    auto it = jobs.constFind(id);
    if (it == jobs.constEnd()) return false;
    return it.value().process && it.value().process->state() != QProcess::NotRunning;
}

bool YtDlpManager::isPaused(int id) const {
    auto it = jobs.constFind(id);
    if (it == jobs.constEnd()) return false;
    return it.value().paused;
}

void YtDlpManager::fetchVideoInfo(const QString& url, std::function<void(const QString&)> callback) {
    if (!isInstalled()) {
        callback("yt-dlp not installed");
        return;
    }

    QProcess* process = new QProcess(this);
    QStringList args;
    args << "-j" << "--no-playlist" << url;

    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, [process, callback](int, QProcess::ExitStatus) {
        QString output = QString::fromUtf8(process->readAllStandardOutput());
        callback(output);
        process->deleteLater();
    });

    process->start(getYtDlpPath(), args);
}

void YtDlpManager::fetchPlaylistInfo(const QString& url, std::function<void(const QVector<PlaylistEntry>&)> callback) {
    if (!isInstalled()) {
        Logger::instance().error("yt-dlp not installed");
        callback(QVector<PlaylistEntry>());
        return;
    }

    QProcess* process = new QProcess(this);
    QStringList args;
    args << "--flat-playlist" << "-J" << url;

    connect(process, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this, [process, callback](int exitCode, QProcess::ExitStatus) {
        QVector<PlaylistEntry> entries;

        if (exitCode == 0) {
            QByteArray output = process->readAllStandardOutput();
            QJsonDocument doc = QJsonDocument::fromJson(output);

            if (doc.isObject()) {
                QJsonObject obj = doc.object();

                if (obj.contains("entries")) {
                    QJsonArray arr = obj["entries"].toArray();
                    for (int i = 0; i < arr.size(); i++) {
                        QJsonObject entryObj = arr[i].toObject();
                        PlaylistEntry entry;
                        entry.index = i + 1;
                        entry.videoId = entryObj["id"].toString();

                        // Flat-playlist entries carry a full watch URL on current
                        // yt-dlp versions, but older ones only had the bare id.
                        // Accept both so a child row is never left with a URL that
                        // yt-dlp cannot resolve.
                        QString entryUrl = entryObj["url"].toString();
                        if (entryUrl.startsWith("http://") || entryUrl.startsWith("https://")) {
                            entry.url = entryUrl;
                        } else if (entryObj.contains("webpage_url")) {
                            entry.url = entryObj["webpage_url"].toString();
                        } else if (!entry.videoId.isEmpty()) {
                            entry.url = "https://www.youtube.com/watch?v=" + entry.videoId;
                        } else {
                            entry.url = entryUrl;
                        }

                        entry.title = entryObj["title"].toString();
                        if (entry.title.isEmpty()) entry.title = "Video " + QString::number(i + 1);
                        entry.extension = "mp4";
                        entry.fileSize = entryObj["duration_string"].toString();
                        entry.duration = (qint64)entryObj["duration"].toDouble();
                        entry.selected = true;
                        entries.append(entry);
                    }
                } else {
                    PlaylistEntry entry;
                    entry.index = 1;
                    entry.url = obj["webpage_url"].toString();
                    entry.videoId = obj["id"].toString();
                    entry.title = obj["title"].toString();
                    entry.extension = "mp4";
                    entry.selected = true;
                    entries.append(entry);
                }
            }
        }

        Logger::instance().info("Fetched " + QString::number(entries.size()) + " playlist entries");
        callback(entries);
        process->deleteLater();
    });

    process->start(getYtDlpPath(), args);
}
