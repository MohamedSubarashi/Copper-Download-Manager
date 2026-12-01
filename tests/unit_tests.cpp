// Copper Download Manager - unit tests for the dependency-light utilities.
//
// Deliberately curated: only sources that build without the GUI stack, so the
// binary runs headless anywhere (CI, dev shells). Isolation mirrors the
// integration harness - QStandardPaths test mode plus per-run APPDATA /
// LOCALAPPDATA overrides - so a test run never touches the real profile.

#include <QtTest>
#include <QCoreApplication>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QTranslator>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTcpServer>
#include <QTcpSocket>

#include "copper_version.h"
#include "utils/DependencyVerifier.h"
#include "utils/FileNameSanitizer.h"
#include "utils/UserAgent.h"
#include "utils/ApiToken.h"
#include "utils/InjectedHeaders.h"
#include "utils/CapturePreflight.h"
#include "utils/NativeMessaging.h"
#include "utils/UrlDetector.h"
#include "utils/YtDlpArgs.h"

class CopperUnitTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();

    // DependencyVerifier: the fail-closed contract for downloaded binaries.
    void sha256Hex_knownVector();
    void manifest_hasPins();
    void verifyPinned_failsClosedOnWrongUrl();
    void verifyPinned_failsClosedOnTamperedData();
    void verifyPinned_failsClosedWithoutPin();
    void publishedHash_parsesCoreutilsFormat();
    void publishedHash_absentFileIsEmpty();
    void verifyAgainstSumsText_acceptsMatchRejectsMismatch();

    // FileNameSanitizer: hostile names never become paths.
    void sanitizeFileName_stripsForbiddenCharacters();
    void sanitizeFileName_blocksPathTraversal();
    void sanitizeFileName_fallbacksAndLimits();

    // UrlDetector: intake classification (the 0.5.3 "vivid intake" contract).
    void urlDetector_classifiesIntakeUrls();

    // Version single-source (0.4.0): the UA derives from the generated header.
    void version_isThreePartSemver();
    void userAgent_followsApplicationVersion();

    // Translations: the .qm catalogs are embedded at
    // ":/translations/copper_<code>.qm" and must resolve localized strings.
    void translations_areEmbeddedAndLocalized();

    // API token (0.4.0): 64-hex, stable, constant-time matching semantics.
    void apiToken_roundTrip();

    // Native messaging (0.4.3): the stable store IDs must be registered so the
    // extension can fetch the token; registration must merge, not clobber, and
    // on Windows must record the manifest path in the HKCU host key the browser
    // actually reads (the JSON file alone is not enough).
    void nativeMessaging_stableStoreIds();
    void nativeMessaging_manifestMergesAllowedIds();
    void nativeMessaging_isExtensionAllowed();
    void nativeMessaging_registryRegistration();

    // yt-dlp arguments (0.4.1): ffmpeg must be locatable or the video and audio
    // are left as two separate files; the merge container must match the choice.
    void ytDlpArgs_passesFfmpegLocation();
    void ytDlpArgs_omitsFfmpegLocationWhenUnavailable();
    void ytDlpArgs_picksContainerForMergeFormats();
    void ytDlpArgs_allFormatsRequireFfmpeg();

    // Browser-injected headers (1.0.1): authenticated downloads must work
    // without letting a local caller smuggle arbitrary request lines.
    void injectedHeaders_acceptsBrowserContext();
    void injectedHeaders_rejectsUnsafeHeaders();
    void injectedHeaders_overrideAndRedaction();
    void ytDlpArgs_passesBrowserHeaders();

    // Browser-capture filters (small files / web pages).
    void capturePreflight_evaluatesSizeAndPages();
    void capturePreflight_allowsUnknownAndDisabled();
    void capturePreflight_headReadsMetadata();

private:
    QTemporaryDir m_profile;
};

void CopperUnitTests::initTestCase() {
    // Redirect every profile path into a per-run temp dir BEFORE the first
    // Logger/ApiToken use (they are lazy singletons).
    QVERIFY(m_profile.isValid());
    QStandardPaths::setTestModeEnabled(true);
    qputenv("APPDATA", m_profile.path().toUtf8() + "/appdata");
    qputenv("LOCALAPPDATA", m_profile.path().toUtf8() + "/localappdata");

    // Same wiring main.cpp applies: one version source (copper_version.h).
    QCoreApplication::setApplicationVersion(QStringLiteral(COPPER_VERSION_STRING));
}

// --- DependencyVerifier -----------------------------------------------------

void CopperUnitTests::sha256Hex_knownVector() {
    // FIPS 180-2 known-answer test for "abc".
    QCOMPARE(DependencyVerifier::sha256Hex(QByteArrayLiteral("abc")),
             QStringLiteral("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
}

void CopperUnitTests::manifest_hasPins() {
    QVERIFY2(DependencyVerifier::hasPin("aria2"), "aria2 pin missing from :/dependencies.json");
    // ffmpeg's entry is keyed per platform and dependencies.json ships a
    // windows pin only, so the assertion follows the platform.
#ifdef Q_OS_WIN
    QVERIFY2(DependencyVerifier::hasPin("ffmpeg"), "ffmpeg pin missing from :/dependencies.json");
#else
    QVERIFY(!DependencyVerifier::hasPin("ffmpeg"));
#endif
    QVERIFY(!DependencyVerifier::hasPin("no-such-tool"));
}

void CopperUnitTests::verifyPinned_failsClosedOnWrongUrl() {
    // The pin is tied to the URL: a download URL changed in code without a
    // matching manifest update must block the install, not skip verification.
    QString err;
    QVERIFY(!DependencyVerifier::verifyPinned("aria2", "https://evil.example/aria2.zip",
                                              QByteArrayLiteral("data"), &err));
    QVERIFY2(err.contains("manifest"), qPrintable(err));
}

void CopperUnitTests::verifyPinned_failsClosedOnTamperedData() {
    // Right URL, wrong bytes: hash mismatch blocks the install.
    QString err;
    const QByteArray url = "https://github.com/aria2/aria2/releases/download/"
                           "release-1.37.0/aria2-1.37.0-win-64bit-build1.zip";
    QVERIFY(!DependencyVerifier::verifyPinned("aria2", QString::fromUtf8(url),
                                              QByteArrayLiteral("not the real archive"), &err));
    QVERIFY2(err.contains("sha256"), qPrintable(err));
}

void CopperUnitTests::verifyPinned_failsClosedWithoutPin() {
    QString err;
    QVERIFY(!DependencyVerifier::verifyPinned("no-such-tool", "https://example.com/x.zip",
                                              QByteArrayLiteral("data"), &err));
    QVERIFY2(err.contains("refusing"), qPrintable(err));
}

void CopperUnitTests::publishedHash_parsesCoreutilsFormat() {
    const QByteArray sums =
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855  file.bin\n"
        "d2a84f4b8b650937ec8f73cd8be2c74add5a911ba64df27458ed8229da804a26  other.bin\n";
    QCOMPARE(DependencyVerifier::publishedHashFor(sums, "file.bin"),
             QStringLiteral("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    // CRLF-tolerant (published files vary).
    QCOMPARE(DependencyVerifier::publishedHashFor("abc123\r\n", QStringLiteral("x")), QString());
}

void CopperUnitTests::publishedHash_absentFileIsEmpty() {
    const QByteArray sums =
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855  file.bin\n";
    QVERIFY(DependencyVerifier::publishedHashFor(sums, "missing.bin").isEmpty());
    QVERIFY(DependencyVerifier::publishedHashFor(QByteArrayLiteral("garbage"), "file.bin").isEmpty());
    QVERIFY(DependencyVerifier::publishedHashFor(QByteArray(), "file.bin").isEmpty());
}

void CopperUnitTests::verifyAgainstSumsText_acceptsMatchRejectsMismatch() {
    const QByteArray data = QByteArrayLiteral("hello");
    const QByteArray sums = DependencyVerifier::sha256Hex(data).toLatin1() + "  hello.txt\n";
    QString err;
    QVERIFY2(DependencyVerifier::verifyAgainstSumsText(sums, "hello.txt", data, &err),
             qPrintable(err));

    QVERIFY(!DependencyVerifier::verifyAgainstSumsText(sums, "hello.txt",
                                                       QByteArrayLiteral("hellO"), &err));
    QVERIFY(!err.isEmpty());
    // Fail closed when the file simply is not listed.
    QVERIFY(!DependencyVerifier::verifyAgainstSumsText(sums, "other.txt", data, &err));
    QVERIFY(err.contains("refusing"));
}

// --- FileNameSanitizer ------------------------------------------------------

void CopperUnitTests::sanitizeFileName_stripsForbiddenCharacters() {
    QCOMPARE(sanitizeFileName("a<b>c.txt"), QStringLiteral("abc.txt"));
    QCOMPARE(sanitizeFileName("report: draft?.pdf"), QStringLiteral("report draft.pdf"));
    QCOMPARE(sanitizeFileName("trailing."), QStringLiteral("trailing"));
    QCOMPARE(sanitizeFileName("tab\tand\ncontrol\x01" "chars"), QStringLiteral("tabandcontrolchars"));
}

void CopperUnitTests::sanitizeFileName_blocksPathTraversal() {
    QCOMPARE(sanitizeFileName("..\\..\\evil.exe"), QStringLiteral("evil.exe"));
    QCOMPARE(sanitizeFileName("../../etc/passwd"), QStringLiteral("passwd"));
    QCOMPARE(sanitizeFileName(".."), QStringLiteral("download"));
    QCOMPARE(sanitizeFileName("."), QStringLiteral("download"));
}

void CopperUnitTests::sanitizeFileName_fallbacksAndLimits() {
    QCOMPARE(sanitizeFileName(""), QStringLiteral("download"));
    QCOMPARE(sanitizeFileName("..."), QStringLiteral("download"));
    // The fallback only replaces results that sanitize down to nothing.
    QCOMPARE(sanitizeFileName("", "custom.bin"), QStringLiteral("custom.bin"));
    QCOMPARE(sanitizeFileName("...", "custom.bin"), QStringLiteral("custom.bin"));
    QCOMPARE(sanitizeFileName("keep.txt", "custom.bin"), QStringLiteral("keep.txt"));
    QCOMPARE(sanitizeFileName(QString(250, 'a')).size(), 200);
}

// --- UrlDetector ------------------------------------------------------------

void CopperUnitTests::urlDetector_classifiesIntakeUrls() {
    QCOMPARE(UrlDetector::detect("magnet:?xt=urn:btih:0123456789abcdef"), UrlTorrent);
    QCOMPARE(UrlDetector::detect("https://example.com/files/x.torrent"), UrlTorrent);
    QCOMPARE(UrlDetector::detect("https://www.youtube.com/playlist?list=PL123"), UrlPlaylist);
    QCOMPARE(UrlDetector::detect("https://www.youtube.com/watch?v=abc&list=PL1"), UrlPlaylist);
    QCOMPARE(UrlDetector::detect("https://www.youtube.com/watch?v=abc"), UrlYtDlp);
    QCOMPARE(UrlDetector::detect("https://vimeo.com/12345"), UrlYtDlp);
    QCOMPARE(UrlDetector::detect("https://example.com/files/video.mp4"), UrlDirect);
    QCOMPARE(UrlDetector::detect("https://example.com/"), UrlUnknown);
    QCOMPARE(UrlDetector::detect("nonsense"), UrlUnknown);
    QCOMPARE(UrlDetector::typeToString(UrlYtDlp), QStringLiteral("Video (yt-dlp)"));
}

// --- Version single-source --------------------------------------------------

void CopperUnitTests::version_isThreePartSemver() {
    const QString v = QStringLiteral(COPPER_VERSION_STRING);
    QVERIFY2(QRegularExpression("^[0-9]+\\.[0-9]+\\.[0-9]+$").match(v).hasMatch(),
             qPrintable("COPPER_VERSION_STRING is not x.y.z: " + v));
}

void CopperUnitTests::userAgent_followsApplicationVersion() {
    // Prefix assembled separately from the version so this test asserts the
    // single-source wiring rather than hardcoding a UA string the version
    // linter would (rightly) reject.
    const QString prefix = QStringLiteral("CopperDownloadManager/");
    QCoreApplication::setApplicationVersion("9.9.9-test");
    QVERIFY(Copper::copperUserAgent().contains(prefix + "9.9.9-test"));
    QCOMPARE(Copper::bareUserAgent(), prefix + "9.9.9-test");
    QCoreApplication::setApplicationVersion(QStringLiteral(COPPER_VERSION_STRING));
    // After restoring, the UA must carry the single-source version - this is
    // what catches a stale hardcoded UA version suffix.
    QVERIFY(Copper::bareUserAgent().endsWith(QStringLiteral(COPPER_VERSION_STRING)));
}

// --- API token --------------------------------------------------------------

void CopperUnitTests::apiToken_roundTrip() {
    const QString token = ApiToken::token();
    QCOMPARE(token.size(), 64);
    QVERIFY2(QRegularExpression("^[0-9a-f]{64}$").match(token).hasMatch(),
             qPrintable("token is not 64 lowercase hex: " + token));
    QVERIFY(ApiToken::matches(token));
    QVERIFY(!ApiToken::matches(QString(64, '0')));
    QVERIFY(!ApiToken::matches(""));
    QVERIFY(!ApiToken::matches(token.left(63)));
    // Stable across calls (persisted + cached).
    QCOMPARE(ApiToken::token(), token);
}

// --- Native messaging (0.4.3) ----------------------------------------------

void CopperUnitTests::nativeMessaging_stableStoreIds() {
    // Regression: these used to be empty/mismatched, so the app never authorized
    // the real extensions and they could not read the API token (401 on every
    // browser-injected download).
    const QString chrome = NativeMessaging::defaultChromeExtensionId();
    const QString edge = NativeMessaging::edgeExtensionId();
    const QString firefox = NativeMessaging::firefoxExtensionId();
    QVERIFY2(QRegularExpression("^[a-p]{32}$").match(chrome).hasMatch(), qPrintable(chrome));
    QVERIFY2(QRegularExpression("^[a-p]{32}$").match(edge).hasMatch(), qPrintable(edge));
    // Must match the shipped Firefox manifest's browser_specific_settings.gecko.id.
    QCOMPARE(firefox, QStringLiteral("CopperDownloadManager@mohamedsubarashi"));
}

void CopperUnitTests::nativeMessaging_manifestMergesAllowedIds() {
    const QString devId = QStringLiteral("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");

    // A sideloaded dev build registers its own id first...
    QString path = NativeMessaging::installManifest("chrome", {devId});
    QVERIFY2(!path.isEmpty(), qPrintable(path));
    // ...then the startup refresh registers the stable store id.
    path = NativeMessaging::installManifest("chrome", {NativeMessaging::defaultChromeExtensionId()});
    QVERIFY2(!path.isEmpty(), qPrintable(path));

    QFile f(path);
    QVERIFY(f.open(QIODevice::ReadOnly));
    const QJsonArray origins = QJsonDocument::fromJson(f.readAll()).object()
                                   .value(QStringLiteral("allowed_origins")).toArray();
    QStringList got;
    for (const QJsonValue& v : origins) got.append(v.toString());
    // Both must survive - clobbering either one breaks a real install.
    QVERIFY2(got.contains("chrome-extension://" + devId + "/"), qPrintable(got.join(',')));
    QVERIFY2(got.contains("chrome-extension://" +
                          NativeMessaging::defaultChromeExtensionId() + "/"),
             qPrintable(got.join(',')));
    // A malformed id is rejected rather than written as dead weight.
    const QString bad = QStringLiteral("ZZZZ-not-an-id");
    NativeMessaging::installManifest("chrome", {bad});
    QFile f2(path);
    QVERIFY(f2.open(QIODevice::ReadOnly));
    for (const QJsonValue& v : QJsonDocument::fromJson(f2.readAll()).object()
                                   .value(QStringLiteral("allowed_origins")).toArray()) {
        QVERIFY2(!v.toString().contains(bad), qPrintable(v.toString()));
    }
    QFile::remove(path);
}

void CopperUnitTests::nativeMessaging_isExtensionAllowed() {
    // installManifest persists the id, and isExtensionAllowed is how the local
    // API decides between "known id, hand back the token silently" and "unknown
    // id, ask the user" (LocalServer /api/register).
    const QString devId = QStringLiteral("cccccccccccccccccccccccccccccccc");
    const QString path = NativeMessaging::installManifest("firefox", {devId});
    QVERIFY2(!path.isEmpty(), qPrintable(path));
    QVERIFY(NativeMessaging::isExtensionAllowed("firefox", devId));
    // The stable store id is a fallback only when no id is supplied, so it is not
    // present until startup registers it (what main.cpp does).
    QVERIFY(!NativeMessaging::isExtensionAllowed("firefox",
                                                 NativeMessaging::firefoxExtensionId()));
    NativeMessaging::installManifest("firefox", {NativeMessaging::firefoxExtensionId()});
    QVERIFY(NativeMessaging::isExtensionAllowed("firefox", devId));
    QVERIFY(NativeMessaging::isExtensionAllowed("firefox",
                                                NativeMessaging::firefoxExtensionId()));
    QVERIFY(!NativeMessaging::isExtensionAllowed("firefox", QStringLiteral("not-registered")));
    QVERIFY(!NativeMessaging::isExtensionAllowed("firefox", QString()));

    // Chromium ids are stored as chrome-extension://<id>/ and matched exactly.
    const QString chromeDev = QStringLiteral("dddddddddddddddddddddddddddddddd");
    NativeMessaging::installManifest("chrome", {chromeDev});
    QVERIFY(NativeMessaging::isExtensionAllowed("chrome", chromeDev));
    QVERIFY(!NativeMessaging::isExtensionAllowed("chrome", QStringLiteral("eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee")));

    QFile::remove(path);
    QFile::remove(NativeMessaging::installManifest("chrome", {}));
}

void CopperUnitTests::nativeMessaging_registryRegistration() {
#ifdef PLATFORM_WINDOWS
    // Windows browsers resolve the host through HKCU, not by scanning the profile
    // (the JSON-only registration the app used to do was invisible to them, which
    // is why native messaging - and therefore the API token - never worked).
    // Test mode redirects the key under Software\Copper\... so this test can
    // never re-point the developer's real Chrome at a throwaway profile.
    const QString devId = QStringLiteral("ffffffffffffffffffffffffffffffff");
    const QString path = NativeMessaging::installManifest("chrome", {devId});
    QVERIFY2(!path.isEmpty(), qPrintable(path));

    QSettings reg(QStringLiteral("HKEY_CURRENT_USER\\Software\\Copper\\"
                                 "TestNativeMessagingHosts\\Google\\Chrome\\"
                                 "NativeMessagingHosts\\com.copper.dm"),
                  QSettings::NativeFormat);
    const QString value = reg.value(QStringLiteral(".")).toString();
    QVERIFY2(!value.isEmpty(), "registry default value was not written");
    QCOMPARE(QDir::fromNativeSeparators(value), path);
    // The value must point at a manifest that exists - a stale path is the exact
    // failure that broke real installs.
    QVERIFY2(QFileInfo::exists(value), qPrintable("missing manifest: " + value));

    // Edge and Firefox get their own keys pointing at their own manifests.
    QSettings edgeReg(QStringLiteral("HKEY_CURRENT_USER\\Software\\Copper\\"
                                     "TestNativeMessagingHosts\\Microsoft\\Edge\\"
                                     "NativeMessagingHosts\\com.copper.dm"),
                      QSettings::NativeFormat);
    QCOMPARE(QDir::fromNativeSeparators(edgeReg.value(QStringLiteral(".")).toString()),
             NativeMessaging::installManifest("edge", {devId}));

    QSettings ffReg(QStringLiteral("HKEY_CURRENT_USER\\Software\\Copper\\"
                                   "TestNativeMessagingHosts\\Mozilla\\"
                                   "NativeMessagingHosts\\com.copper.dm"),
                    QSettings::NativeFormat);
    QCOMPARE(QDir::fromNativeSeparators(ffReg.value(QStringLiteral(".")).toString()),
             NativeMessaging::installManifest("firefox", {devId}));
#else
    QSKIP("Windows-only: registry-based native-messaging registration");
#endif
}

// --- yt-dlp arguments (0.4.1) -----------------------------------------------

namespace {
// Value that follows `flag` in argv, or an empty string when the flag is absent.
QString flagValue(const QStringList& args, const QString& flag) {
    const int i = args.indexOf(flag);
    return i >= 0 ? args.value(i + 1) : QString();
}
}  // namespace

void CopperUnitTests::ytDlpArgs_passesFfmpegLocation() {
    // Regression: the bundled ffmpeg was never handed to yt-dlp, so yt-dlp could
    // not mux bestvideo+bestaudio and wrote the video and audio as two files.
    YtDlpJobSpec spec;
    spec.url = "https://www.youtube.com/watch?v=abc";
    spec.outputTemplate = "%(title)s.%(ext)s";
    spec.format = "mp4";
    const QString ffmpeg = "C:/Users/x/AppData/Roaming/Copper Download Manager/tools/ffmpeg.exe";
    const QStringList args = YtDlpArgs::build(spec, "Copper/1.0", ffmpeg);
    QCOMPARE(flagValue(args, "--ffmpeg-location"), ffmpeg);
    QCOMPARE(args.last(), spec.url);
    QCOMPARE(flagValue(args, "--merge-output-format"), QStringLiteral("mp4"));
}

void CopperUnitTests::ytDlpArgs_omitsFfmpegLocationWhenUnavailable() {
    YtDlpJobSpec spec;
    spec.url = "u";
    spec.outputTemplate = "t";
    spec.format = "mp4";
    const QStringList args = YtDlpArgs::build(spec, "UA", QString());
    QVERIFY(!args.contains("--ffmpeg-location"));
}

void CopperUnitTests::ytDlpArgs_picksContainerForMergeFormats() {
    YtDlpJobSpec spec;
    spec.url = "u";
    spec.outputTemplate = "t";

    spec.format = "mp4";
    QCOMPARE(flagValue(YtDlpArgs::build(spec, "UA", "f"), "--merge-output-format"),
             QStringLiteral("mp4"));
    // MKV used to be unmapped and silently became mp4.
    spec.format = "mkv";
    QCOMPARE(flagValue(YtDlpArgs::build(spec, "UA", "f"), "--merge-output-format"),
             QStringLiteral("mkv"));
    // mp3 asks yt-dlp to extract audio rather than merge a video container.
    spec.format = "mp3";
    {
        const QStringList args = YtDlpArgs::build(spec, "UA", "f");
        QVERIFY(args.contains("--extract-audio"));
        QCOMPARE(flagValue(args, "--audio-format"), QStringLiteral("mp3"));
        QVERIFY(!args.contains("--merge-output-format"));
    }
    // "best" lets yt-dlp choose the container.
    spec.format = "best";
    QVERIFY(!YtDlpArgs::build(spec, "UA", "f").contains("--merge-output-format"));
}

void CopperUnitTests::ytDlpArgs_allFormatsRequireFfmpeg() {
    // Regression: mkv/best were reported as not requiring ffmpeg and then
    // rejected outright, so those formats never worked even with ffmpeg present.
    QVERIFY(YtDlpArgs::requiresFfmpeg("mp3"));
    QVERIFY(YtDlpArgs::requiresFfmpeg("mp4"));
    QVERIFY(YtDlpArgs::requiresFfmpeg("mkv"));
    QVERIFY(YtDlpArgs::requiresFfmpeg("best"));
}

// --- Browser-injected request context (1.0.1) -------------------------------

void CopperUnitTests::injectedHeaders_acceptsBrowserContext() {
    QJsonObject cookies;
    cookies.insert(QStringLiteral("session"), QStringLiteral("abc123"));
    cookies.insert(QStringLiteral("theme"), QStringLiteral("dark"));

    QJsonObject obj;
    obj.insert(QStringLiteral("userAgent"), QStringLiteral("Mozilla/5.0 CopperTest"));
    obj.insert(QStringLiteral("referer"), QStringLiteral("https://example.com/files"));
    obj.insert(QStringLiteral("cookies"), cookies);

    const InjectedHeaders::Result r = InjectedHeaders::fromJson(obj);
    QVERIFY2(r.ok(), qPrintable(r.error));
    QCOMPARE(r.headers.value("User-Agent"), QByteArray("Mozilla/5.0 CopperTest"));
    QCOMPARE(r.headers.value("Referer"), QByteArray("https://example.com/files"));
    QVERIFY(r.headers.contains("Cookie"));
    QVERIFY(r.headers.value("Cookie").contains("session=abc123"));
    QVERIFY(r.headers.value("Cookie").contains("theme=dark"));
}

void CopperUnitTests::injectedHeaders_rejectsUnsafeHeaders() {
    {
        QJsonObject headers;
        headers.insert(QStringLiteral("X-Evil"), QStringLiteral("ok\r\nHost: attacker.test"));
        QJsonObject obj;
        obj.insert(QStringLiteral("headers"), headers);
        QVERIFY(!InjectedHeaders::fromJson(obj).ok());
    }
    {
        QJsonObject headers;
        headers.insert(QStringLiteral("Host"), QStringLiteral("attacker.test"));
        QJsonObject obj;
        obj.insert(QStringLiteral("headers"), headers);
        QVERIFY(!InjectedHeaders::fromJson(obj).ok());
    }
    {
        QJsonObject headers;
        headers.insert(QStringLiteral("Connection"), QStringLiteral("close"));
        QJsonObject obj;
        obj.insert(QStringLiteral("headers"), headers);
        QVERIFY(!InjectedHeaders::fromJson(obj).ok());
    }
    {
        QJsonObject obj;
        obj.insert(QStringLiteral("cookies"), QJsonArray{QStringLiteral("session=abc")});
        QVERIFY(!InjectedHeaders::fromJson(obj).ok());
    }
    {
        QJsonObject cookies;
        cookies.insert(QStringLiteral("session"), QStringLiteral("a\nb"));
        QJsonObject obj;
        obj.insert(QStringLiteral("cookies"), cookies);
        QVERIFY(!InjectedHeaders::fromJson(obj).ok());
    }
}

void CopperUnitTests::injectedHeaders_overrideAndRedaction() {
    QJsonObject explicitHeaders;
    explicitHeaders.insert(QStringLiteral("user-agent"), QStringLiteral("Override/1.0"));
    explicitHeaders.insert(QStringLiteral("Authorization"), QStringLiteral("Bearer secret-token"));

    QJsonObject obj;
    obj.insert(QStringLiteral("userAgent"), QStringLiteral("Ignored/1.0"));
    obj.insert(QStringLiteral("headers"), explicitHeaders);

    const InjectedHeaders::Result r = InjectedHeaders::fromJson(obj);
    QVERIFY2(r.ok(), qPrintable(r.error));
    // Explicit names keep the caller's casing; HTTP matching is case-insensitive.
    QCOMPARE(r.headers.value("user-agent"), QByteArray("Override/1.0"));
    QCOMPARE(r.headers.value("Authorization"), QByteArray("Bearer secret-token"));

    const QString summary = InjectedHeaders::redactedSummary(r.headers);
    QVERIFY(summary.contains(QStringLiteral("user-agent")) ||
            summary.contains(QStringLiteral("User-Agent")));
    QVERIFY(summary.contains(QStringLiteral("Authorization")));
    QVERIFY(!summary.contains(QStringLiteral("secret-token")));
}

void CopperUnitTests::ytDlpArgs_passesBrowserHeaders() {
    YtDlpJobSpec spec;
    spec.url = QStringLiteral("https://member.example/watch?v=abc");
    spec.outputTemplate = QStringLiteral("%(title)s.%(ext)s");
    spec.extraHeaders.insert("Cookie", "session=abc123");
    spec.extraHeaders.insert("Referer", "https://member.example/watch?v=abc");

    const QStringList args = YtDlpArgs::build(spec, QStringLiteral("UA"), QString());
    const QString json = flagValue(args, QStringLiteral("--add-headers"));
    QVERIFY(!json.isEmpty());
    const QJsonObject parsed = QJsonDocument::fromJson(json.toUtf8()).object();
    QCOMPARE(parsed.value(QStringLiteral("Cookie")).toString(), QStringLiteral("session=abc123"));
    QCOMPARE(parsed.value(QStringLiteral("Referer")).toString(),
             QStringLiteral("https://member.example/watch?v=abc"));
}

void CopperUnitTests::capturePreflight_evaluatesSizeAndPages() {
    CapturePreflight::Settings settings;
    settings.minSizeEnabled = true;
    settings.minSizeBytes = 5 * 1024 * 1024;
    settings.skipWebPages = true;

    CapturePreflight::Probe small;
    small.complete = true;
    small.status = 200;
    small.contentType = QStringLiteral("application/octet-stream");
    small.contentLength = 1024;

    CapturePreflight::Result r = CapturePreflight::evaluate(
        QStringLiteral("https://example.com/file.bin"), small, settings);
    QVERIFY(!r.allow);
    QVERIFY(r.reason.contains(QStringLiteral("smaller")));

    CapturePreflight::Probe large = small;
    large.contentLength = 6 * 1024 * 1024;
    r = CapturePreflight::evaluate(QStringLiteral("https://example.com/file.bin"),
                                   large, settings);
    QVERIFY(r.allow);

    CapturePreflight::Probe html = small;
    html.contentType = QStringLiteral("text/html; charset=utf-8");
    r = CapturePreflight::evaluate(QStringLiteral("https://example.com/download"),
                                   html, settings);
    QVERIFY(!r.allow);
    QVERIFY(r.reason.contains(QStringLiteral("Web pages")));

    // An obvious page URL is refused from the URL alone, even if a server or
    // a stale probe claims it is binary data.
    r = CapturePreflight::evaluate(QStringLiteral("https://example.com/article.html"),
                                   large, settings);
    QVERIFY(!r.allow);
}

void CopperUnitTests::capturePreflight_allowsUnknownAndDisabled() {
    CapturePreflight::Settings settings;
    settings.minSizeEnabled = true;
    settings.minSizeBytes = 5 * 1024 * 1024;
    settings.skipWebPages = true;

    // A failed HEAD, a redirect, or missing metadata is not proof of a small
    // file or a web page: capture proceeds.
    CapturePreflight::Probe unknown;
    QVERIFY(CapturePreflight::evaluate(QStringLiteral("https://example.com/file"),
                                       unknown, settings).allow);

    CapturePreflight::Probe noMetadata = unknown;
    noMetadata.complete = true;
    noMetadata.status = 200;
    QVERIFY(CapturePreflight::evaluate(QStringLiteral("https://example.com/file"),
                                       noMetadata, settings).allow);

    CapturePreflight::Probe redirect = noMetadata;
    redirect.status = 302;
    redirect.contentLength = 1;
    QVERIFY(CapturePreflight::evaluate(QStringLiteral("https://example.com/file"),
                                       redirect, settings).allow);

    CapturePreflight::Settings disabled;
    CapturePreflight::Probe html;
    html.complete = true;
    html.status = 200;
    html.contentType = QStringLiteral("text/html");
    html.contentLength = 1;
    QVERIFY(CapturePreflight::evaluate(QStringLiteral("https://example.com/article.html"),
                                       html, disabled).allow);
}

void CopperUnitTests::capturePreflight_headReadsMetadata() {
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));

    QByteArray seen;
    QObject::connect(&server, &QTcpServer::newConnection, [&]() {
        while (server.hasPendingConnections()) {
            QTcpSocket* socket = server.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [&, socket]() {
                seen += socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\n"
                              "Content-Type: text/html; charset=utf-8\r\n"
                              "Content-Length: 10\r\n"
                              "Connection: close\r\n\r\n");
                socket->flush();
                socket->disconnectFromHost();
            });
        }
    });

    const QString url = QStringLiteral("http://127.0.0.1:%1/page")
                            .arg(server.serverPort());
    QMap<QByteArray, QByteArray> headers;
    headers.insert("Cookie", "session=abc123");
    headers.insert("Authorization", "Bearer test-token");

    const CapturePreflight::Probe probe = CapturePreflight::head(url, headers, 3000);
    QVERIFY2(probe.complete, qPrintable(QString::number(probe.status)));
    QCOMPARE(probe.status, 200);
    QVERIFY(probe.contentType.contains(QStringLiteral("text/html"),
                                       Qt::CaseInsensitive));
    QCOMPARE(probe.contentLength, 10);
    QVERIFY(seen.startsWith("HEAD /page HTTP/1.1"));
    QVERIFY(seen.contains("Cookie: session=abc123"));
    QVERIFY(seen.contains("Authorization: Bearer test-token"));

    CapturePreflight::Settings settings;
    settings.minSizeEnabled = true;
    settings.minSizeBytes = 100;
    settings.skipWebPages = true;
    const CapturePreflight::Result result = CapturePreflight::evaluate(url, probe, settings);
    QVERIFY(!result.allow);
    QVERIFY(result.reason.contains(QStringLiteral("Web pages")));
}

// Translations are compiled into the executable by the build, so every
// packaging format ships them without a separate deploy step. This pins the
// resource path (a typo here would silently fall back to English) and proves
// lrelease kept the %1 placeholder intact in a localized sentence.
void CopperUnitTests::translations_areEmbeddedAndLocalized() {
    struct Case { const char* code; const char* context; const char* source; const char* expected; };
    const Case cases[] = {
        {"fr", "MainWindow", "Cancel", "Annuler"},
        {"es", "DownloadManagerDialog", "Cancel", "Cancelar"},
        {"pt_BR", "DownloadManagerDialog", "Cancel", "Cancelar"},
        {"ar", "MainWindow", "Cancel", "\xD8\xA5\xD9\x84\xD8\xBA\xD8\xA7\xD8\xA1"}, // إلغاء
    };
    for (const Case& c : cases) {
        const QString path = QStringLiteral(":/translations/copper_%1.qm").arg(QLatin1String(c.code));
        QVERIFY2(QFile::exists(path), qPrintable(path));
        QTranslator translator;
        QVERIFY2(translator.load(path), qPrintable(path));
        const QString got = translator.translate(c.context, c.source);
        QVERIFY2(!got.isEmpty(), qPrintable(path + " has no entry for " + c.source));
        QCOMPARE(got, QString::fromUtf8(c.expected));
    }

    // A localized sentence must keep its %1 placeholder (QTranslator still
    // finds the source text when no translation exists, so also require a
    // genuine difference from the English source).
    QTranslator fr;
    QVERIFY(fr.load(":/translations/copper_fr.qm"));
    const QString localized = fr.translate("MainWindow", "Status: %1");
    QVERIFY2(localized.contains("%1"), qPrintable(localized));
    QVERIFY2(localized != QLatin1String("Status: %1"), qPrintable(localized));
}

QTEST_MAIN(CopperUnitTests)
#include "unit_tests.moc"
