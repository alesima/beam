#include <QDBusAbstractAdaptor>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QtTest>

#include "backend.h"
#include "dbusmpriswatcher.h"
#include "ffmpegtranscoder.h"
#include "fileserver.h"
#include "gstscreenencoder.h"
#include "liveserver.h"
#include "mpriswatcher.h"
#include "transcoder.h"
#include "history.h"
#include "portalscreencapturer.h"
#include "screencapturer.h"
#include "screenencoder.h"
#include "theme.h"
#include "translator.h"

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

// The window's item with this objectName. What a Repeater, ListView or Loader
// makes isn't a QObject child of the window, so findChild never finds it; walk
// the items instead. Popups aren't items: find those with findChild.
QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

// A hyprctl that answers with response.json beside it and counts its calls.
QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8()
                       + "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

// A DLNA renderer just enough for Beam: serves a Samsung-shaped description
// and answers AVTransport and RenderingControl actions, keeping the state
// the test set. seekAccepted flips Seek from success to a 716 fault, the way
// the Samsung UN43NU7100 refuses it.
struct FakeTv {
    QTcpServer server;
    QStringList actions;
    QStringList requestLines;
    QString lastSetBody;
    QString lastSeekBody;
    QString lastVolumeBody;
    QString lastMuteBody;
    QString transportState = "PLAYING";
    // When true, Play is accepted but the transport stays STOPPED (a TV that
    // drops every replay); transportInfoFailures makes that many
    // GetTransportInfo answers fail outright (TV closed or unreachable).
    bool stayStopped = false;
    int transportInfoFailures = 0;
    int volume = 42;
    bool muted = false;
    int positionSeconds = 754;
    int durationSeconds = 5400;
    bool seekAccepted = true;
    // The next N Seek requests fail with this code anyway (701 while the
    // TV is still transitioning, ahead of accepting seeks again).
    int seekRejectionCode = 716;
    int seekRejectionsRemaining = 0;
    // The next N SetAVTransportURI (or Play) requests fail with this UPnP
    // error instead of succeeding: a TV rejecting the stream's format.
    int setRejectionsRemaining = 0;
    int setRejectionCode = 716;
    QString friendlyName = "[TV] Samsung 7 Series (43)";
    int playRejectionsRemaining = 0;
    int playRejectionCode = 716;
    QMap<QTcpSocket *, QByteArray> buffers;

    bool start() {
        QObject::connect(&server, &QTcpServer::newConnection, [this] {
            while (server.hasPendingConnections()) {
                auto *socket = server.nextPendingConnection();
                QObject::connect(socket, &QTcpSocket::readyRead, &server, [this, socket] { onReady(socket); });
            }
        });
        return server.listen(QHostAddress::LocalHost, 0);
    }
    QString descriptionUrl() const {
        return "http://127.0.0.1:" + QString::number(server.serverPort()) + "/dmr";
    }
    void onReady(QTcpSocket *socket) {
        QByteArray &buffer = buffers[socket];
        buffer += socket->readAll();
        const int headerEnd = buffer.indexOf("\r\n\r\n");
        if (headerEnd < 0)
            return;
        const QString headers = QString::fromUtf8(buffer.left(headerEnd));
        static const QRegularExpression lengthPattern(R"((?i)Content-Length: (\d+))");
        const int length = lengthPattern.match(headers).captured(1).toInt();
        if (buffer.size() < headerEnd + 4 + length)
            return;
        const QString request = QString::fromUtf8(buffer.left(headerEnd + 4 + length));
        buffers.remove(socket);
        respond(socket, headers, request);
    }
    static QString envelope(const QString &action, const QString &inner,
                            const QString &service = "AVTransport") {
        return "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
               "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
               "<s:Body><u:" + action + "Response xmlns:u=\"urn:schemas-upnp-org:service:" + service + ":1\">"
               + inner + "</u:" + action + "Response></s:Body></s:Envelope>";
    }
    static QString faultBody(int code) {
        return "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
               "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
               "<s:Body><s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail>"
               "<UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>"
               + QString::number(code)
               + "</errorCode><errorDescription>Resource not found</errorDescription></UPnPError>"
                 "</detail></s:Fault></s:Body></s:Envelope>";
    }
    static QString tagValue(const QString &xml, const QString &tag) {
        static const QRegularExpression pattern(R"(<TAG>([^<]*)</TAG>)");
        return QRegularExpression(QString(pattern.pattern()).replace("TAG", tag)).match(xml).captured(1);
    }
    void respond(QTcpSocket *socket, const QString &headers, const QString &request) {
        QString body;
        int status = 200;
        requestLines << headers.section('\n', 0, 0).trimmed();
        if (headers.startsWith("GET")) {
            body = "<?xml version=\"1.0\"?><root xmlns=\"urn:schemas-upnp-org:device-1-0\"><device>"
                   "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>"
                   "<friendlyName>" + friendlyName + "</friendlyName>"
                   "<manufacturer>Samsung Electronics</manufacturer>"
                   "<modelName>UN43NU7100</modelName>"
                   "<serviceList><service>"
                   "<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>"
                   "<controlURL>/upnp/control/AVTransport1</controlURL>"
                   "</service><service>"
                   "<serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>"
                   "<controlURL>/upnp/control/RenderingControl1</controlURL>"
                   "</service></serviceList></device></root>";
        } else {
            QString action;
            for (const char *candidate :
                 {"SetAVTransportURI", "GetTransportInfo", "GetPositionInfo", "Seek", "Play", "Pause", "Stop",
                  "GetVolume", "SetVolume", "GetMute", "SetMute"}) {
                if (headers.contains('#' + QString(candidate)))
                    action = candidate;
            }
            actions << action;
            const bool rendering = action == "GetVolume" || action == "SetVolume" || action == "GetMute"
                                   || action == "SetMute";
            const QString service = rendering ? "RenderingControl" : "AVTransport";
            bool rejected = false;
            int rejectionCode = 0;
            if (action == "SetAVTransportURI" && setRejectionsRemaining > 0) {
                --setRejectionsRemaining;
                rejected = true;
                rejectionCode = setRejectionCode;
            } else if (action == "Play" && playRejectionsRemaining > 0) {
                --playRejectionsRemaining;
                rejected = true;
                rejectionCode = playRejectionCode;
            }
            if (rejected) {
                status = 500;
                body = faultBody(rejectionCode);
            }
            if (action == "SetAVTransportURI")
                lastSetBody = request;
            else if (action == "Play" && !stayStopped && !rejected)
                transportState = "PLAYING";
            else if (action == "Pause")
                transportState = "PAUSED_PLAYBACK";
            else if (action == "Stop")
                transportState = "STOPPED";
            else if (action == "SetVolume") {
                lastVolumeBody = request;
                volume = tagValue(request, "DesiredVolume").toInt();
            } else if (action == "SetMute") {
                lastMuteBody = request;
                const QString desired = tagValue(request, "DesiredMute").toLower();
                muted = desired == "1" || desired == "true";
            } else if (action == "Seek") {
                lastSeekBody = request;
                if (seekRejectionsRemaining > 0) {
                    --seekRejectionsRemaining;
                    status = 500;
                    body = faultBody(seekRejectionCode);
                } else if (seekAccepted)
                    positionSeconds = Backend::hmsToSeconds(tagValue(request, "Target"));
                else {
                    status = 500;
                    body = faultBody(716);
                }
            }
            QString inner;
            if (action == "GetTransportInfo" && transportInfoFailures > 0) {
                --transportInfoFailures;
                status = 500;
                inner = "<errorCode>503</errorCode>";
                body = envelope(action, inner, service);
            }
            if (status == 200) {
                if (action == "GetTransportInfo")
                    inner = "<CurrentTransportState>" + transportState + "</CurrentTransportState>"
                            "<CurrentTransportStatus>OK</CurrentTransportStatus><CurrentSpeed>1</CurrentSpeed>";
                else if (action == "GetPositionInfo")
                    inner = "<Track>1</Track><TrackDuration>" + Backend::secondsToHms(durationSeconds)
                            + "</TrackDuration><TrackMetaData></TrackMetaData><TrackURI></TrackURI>"
                              "<RelSoundPosition>00:00:00</RelSoundPosition><RelTime>"
                            + Backend::secondsToHms(positionSeconds)
                            + "</RelTime><AbsTime>NOT_IMPLEMENTED</AbsTime><AbsCount>NOT_IMPLEMENTED</AbsCount>";
                else if (action == "GetVolume")
                    inner = "<CurrentVolume>" + QString::number(volume) + "</CurrentVolume>";
                else if (action == "GetMute")
                    inner = QStringLiteral("<CurrentMute>%1</CurrentMute>").arg(muted ? 1 : 0);
                body = envelope(action, inner, service);
            }
        }
        const QByteArray payload = body.toUtf8();
        socket->write("HTTP/1.1 " + QByteArray::number(status) + (status == 200 ? " OK" : " Server Error")
                      + "\r\nContent-Type: text/xml; charset=utf-8\r\nContent-Length: "
                      + QByteArray::number(payload.size()) + "\r\nConnection: close\r\n\r\n" + payload);
        // Deleting the socket now would take the not-yet-flushed response
        // with it; let the close finish first.
        QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
        socket->disconnectFromHost();
    }
};

// A player Beam follows without a bus: play() is it switching streams.
struct FakeMprisWatcher : MprisWatcher {
    QString url;
    QString title;
    bool watching = false;

    void startWatching() override { watching = true; }
    QString currentUrl() const override { return url; }
    QString currentTitle() const override { return title; }
    void play(const QString &stream, const QString &name = {}) {
        url = stream;
        title = name;
        emit streamChanged(stream, name);
    }
};

// A screen picked without a portal: select() is it being chosen in the
// dialog, fail() and cancel() the other two ways the dialog can end.
struct FakeScreenCapturer : ScreenCapturer {
    enum class Mode {
        Select,
        Fail,
        Cancel
    };
    Mode mode = Mode::Select;
    uint nodeId = 42;
    bool requested = false;
    bool released = false;

    void requestScreen() override {
        requested = true;
        if (mode == Mode::Select)
            emit screenSelected(nodeId);
        else if (mode == Mode::Fail)
            emit failed(QStringLiteral("no portal"));
        else
            emit cancelled();
    }
    void releaseScreen() override { released = true; }
};

// An encoder that starts on command and hands over bytes when the test
// says so; fail() is it dying mid-cast, failOnStart it dying on launch.
struct FakeScreenEncoder : ScreenEncoder {
    bool failOnStart = false;
    bool startedFlag = false;
    bool stopped = false;
    uint nodeId = 0;

    void start(uint id) override {
        nodeId = id;
        if (failOnStart) {
            emit failed(QStringLiteral("encoder died"));
            return;
        }
        startedFlag = true;
        emit started();
    }
    void stop() override { stopped = true; }
    void emitBytes(const QByteArray &bytes) {
        if (startedFlag)
            emit dataReady(bytes);
    }
    void fail() { emit failed(QStringLiteral("encoder died")); }
};

// A transcoder that never runs ffmpeg: Succeed writes plain bytes to the
// output and finishes, Fail writes a partial file and fails, Hang stays
// running (at 42%) until cancelled, like a conversion still going.
struct FakeTranscoder : Transcoder {
    enum class Mode { Succeed, Fail, Hang };
    Mode mode = Mode::Succeed;
    bool availableFlag = true;
    QString lastInput;
    QString lastOutput;
    bool running = false;
    int cancelCalls = 0;

    bool available() const override { return availableFlag; }
    bool isRunning() const override { return running; }
    void start(const QString &input, const QString &output) override {
        lastInput = input;
        lastOutput = output;
        running = true;
        if (mode == Mode::Hang) {
            write(output, "partial");
            emit progressChanged(42);
            return;
        }
        QTimer::singleShot(10, this, [this, output] {
            if (!running)
                return;
            write(output, mode == Mode::Succeed ? "converted-mp4" : "partial");
            running = false;
            if (mode == Mode::Succeed)
                emit progressChanged(100);
            emit finished(mode == Mode::Succeed);
        });
    }
    void cancel() override {
        ++cancelCalls;
        if (running) {
            running = false;
            emit finished(false);
        }
    }
};

// A VLC-shaped MPRIS player on the real session bus, for the watcher test:
// the adaptor is what puts the Player interface (and its Metadata property)
// on the object, the way a real player's D-Bus module does.
class FakeMprisPlayerAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.mpris.MediaPlayer2.Player")
    Q_PROPERTY(QVariantMap Metadata READ metadata WRITE setMetadata)

public:
    explicit FakeMprisPlayerAdaptor(QObject *parent) : QDBusAbstractAdaptor(parent) {}
    QVariantMap metadata() const { return m_metadata; }
    void setMetadata(const QVariantMap &metadata) { m_metadata = metadata; }

private:
    QVariantMap m_metadata;
};

QString tvStatusOf(const QVariantList &tvs, const QString &name) {
    for (const QVariant &entry : tvs) {
        if (entry.toMap().value("name").toString() == name)
            return entry.toMap().value("status").toString();
    }
    return {};
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count. It walks the code a token at a time, so a string never hides a
// comment or the other way round, C++'s adjacent literals join, and QML's
// single quotes count. A text that isn't a literal can't be in a catalog.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                // The arguments after the text, to the call's closing parenthesis.
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

} // namespace

class BeamTests : public QObject {
    Q_OBJECT

    // A cast's confirming refresh settles position and volume after the
    // transport poll and only then clears its in-flight flag, so a poll
    // hand-driven from a test before that chain lands would be dropped as
    // a duplicate. The fake TV's position (754 s) is fetched inside that
    // chain, just before its last volume request; waiting for it plus a
    // beat lets the chain finish.
    // (Hand-driven refreshState polls in the watchdog tests call this first.)
    static void waitForCastRefreshToSettle(Backend &backend) {
        QTRY_VERIFY_WITH_TIMEOUT(backend.positionSeconds() == 754, 8000);
        QTest::qWait(100);
    }

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void streamUrlsRewriteLocalhostForTheTv() {
        QCOMPARE(Backend::rewriteLocalhost(QUrl("http://127.0.0.1:11470/token/0?"), "192.168.1.14"),
                 QString("http://192.168.1.14:11470/token/0?"));
        QCOMPARE(Backend::rewriteLocalhost(QUrl("http://example.com/movie.mp4"), "192.168.1.14"),
                 QString("http://example.com/movie.mp4"));
        QCOMPARE(Backend::streamUrlFromArgs({"vlc", "--start-time=0", "http://127.0.0.1:11470/t/0?"}),
                 QString("http://127.0.0.1:11470/t/0?"));
        QCOMPARE(Backend::streamUrlFromArgs({"mpv"}), QString());
    }

    void streamDetectionReadsProcCmdlines() {
        QTemporaryDir proc;
        QVERIFY(QDir(proc.path()).mkpath("4242"));
        const QString arguments = QString("vlc") + QChar('\0') + "--no-video-title-show" + QChar('\0')
                                  + "http://127.0.0.1:11470/token/0?" + QChar('\0');
        QVERIFY(write(proc.filePath("4242/cmdline"), arguments.toUtf8()));
        QVERIFY(QDir(proc.path()).mkpath("9999"));
        QVERIFY(write(proc.filePath("9999/cmdline"), QByteArray("firefox\0http://example.com/\0")));
        QCOMPARE(Backend::detectStreamInProc(proc.path()), QString("http://127.0.0.1:11470/token/0?"));
    }

    void streamDetectionFindsLocalFilesAndPlaylists() {
        QTemporaryDir dir;
        const QString movie = dir.filePath("movie.mp4");
        QVERIFY(write(movie, "fake-movie"));
        const QString playlist = dir.filePath("list.m3u");
        QVERIFY(write(playlist, "#EXTM3U\n#EXTINF:-1,A stream\nhttp://example.com/live/a.mp4\n"));

        auto fakeProc = [&](const QString &name, const QString &vlcArg) {
            Q_UNUSED(name)
            QTemporaryDir proc;
            QDir(proc.path()).mkpath("4242");
            const QString arguments = QString("vlc") + QChar('\0') + vlcArg + QChar('\0');
            if (!write(proc.filePath("4242/cmdline"), arguments.toUtf8()))
                return QString();
            return Backend::detectStreamInProc(proc.path());
        };
        QCOMPARE(fakeProc("file", movie), movie);
        // A playlist handed to VLC is detected as the playlist itself, so
        // the caller can expand it into the queue instead of one entry.
        QCOMPARE(fakeProc("playlist", playlist), playlist);
        QCOMPARE(Backend::localMediaFromArgs({"vlc", dir.filePath("notes.txt")}), QString());
        QCOMPARE(Backend::mediaKindForPath(movie), QString("video"));
        QVERIFY(Backend::ytDlpArgs("https://www.youtube.com/watch?v=x").contains("--format"));
        QCOMPARE(Backend::ytDlpArgs("https://www.youtube.com/watch?v=x").last(),
                 QString("https://www.youtube.com/watch?v=x"));
    }

    void playlistParsingResolvesEntriesAndTitles() {
        const QString content = "#EXTM3U\n"
                                "#EXTINF:-1,First episode\nhttp://example.com/a/one.mp4\n"
                                "\n# a comment\n"
                                "#EXTINF:-1,Second\nrelative/two.mkv\n"
                                "http://example.com/three\n"
                                "#EXTINF:-1,Nested\nnested.m3u\n";
        const auto fromDir = Backend::parsePlaylist(content.toUtf8(), "/shows");
        QCOMPARE(fromDir.size(), 3);
        QCOMPARE(fromDir.at(0).url, QString("http://example.com/a/one.mp4"));
        QCOMPARE(fromDir.at(0).label, QString("First episode"));
        QCOMPARE(fromDir.at(0).kind, QString("url"));
        QCOMPARE(fromDir.at(1).url, QString("/shows/relative/two.mkv"));
        QCOMPARE(fromDir.at(1).label, QString("Second"));
        QCOMPARE(fromDir.at(1).kind, QString("file"));
        // No title and no dotted file name: no label, like a bare stream.
        QCOMPARE(fromDir.at(2).url, QString("http://example.com/three"));
        QCOMPARE(fromDir.at(2).label, QString());
        // The nested local playlist entry above was skipped, not queued.

        const auto fromRemote = Backend::parsePlaylist(content.toUtf8(), "http://example.com/lists/list.m3u");
        QCOMPARE(fromRemote.size(), 4);
        QCOMPARE(fromRemote.at(1).url, QString("http://example.com/lists/relative/two.mkv"));
        QCOMPARE(fromRemote.at(1).kind, QString("url"));
        QCOMPARE(fromRemote.at(3).url, QString("http://example.com/lists/nested.m3u"));

        QVERIFY(Backend::parsePlaylist("", "/shows").isEmpty());
        QVERIFY(Backend::parsePlaylist("#EXTM3U\n# only comments\n", "/shows").isEmpty());
        QVERIFY(Backend::isPlaylistSource("/shows/list.m3u"));
        QVERIFY(Backend::isPlaylistSource("file:///shows/list.m3u8"));
        QVERIFY(Backend::isPlaylistSource("http://example.com/list.m3u?token=1"));
        QVERIFY(!Backend::isPlaylistSource("http://example.com/movie.mp4"));
        QVERIFY(!Backend::isPlaylistSource("/shows/movie.mp4"));
    }

    void queueItemEndDecisions() {
        // Reached the end of a known duration: finished, however it got there.
        QVERIFY(Backend::playlistItemEnded(5400, 5400, 60000));
        QVERIFY(Backend::playlistItemEnded(5396, 5400, 1000));
        // Stopped well before a known end: a drop, not the end.
        QVERIFY(!Backend::playlistItemEnded(754, 5400, 60000));
        QVERIFY(!Backend::playlistItemEnded(754, 5400, 1000));
        // Dead at the start with no duration: the early codec stop.
        QVERIFY(!Backend::playlistItemEnded(0, 0, 1000));
        QVERIFY(!Backend::playlistItemEnded(5, 0, 1000));
        // No duration, but past the early-stop window: played through.
        QVERIFY(Backend::playlistItemEnded(0, 0, 20000));
        QVERIFY(Backend::playlistItemEnded(754, 0, 20000));
        QVERIFY(Backend::playlistItemEnded(754, 0, 1000));
    }

    void fileServerServesRangesAndDlnaHeaders() {
        QTemporaryDir dir;
        const QString path = dir.filePath("clip.mkv");
        QVERIFY(write(path, "0123456789abcdef"));
        FileServer server;
        QVERIFY(server.start(path, "127.0.0.1"));
        const QUrl url(server.url());
        QVERIFY(url.path() == "/file");
        auto exchange = [&](const QByteArray &request) {
            QTcpSocket socket;
            socket.connectToHost(url.host(), quint16(url.port()));
            if (!socket.waitForConnected(3000))
                return QByteArray();
            QEventLoop loop;
            QTimer::singleShot(8000, &loop, &QEventLoop::quit);
            QObject::connect(&socket, &QTcpSocket::disconnected, &loop, &QEventLoop::quit);
            socket.write(request);
            loop.exec();
            return socket.readAll();
        };
        const QByteArray ranged = exchange("GET /file HTTP/1.1\r\nHost: x\r\nRange: bytes=4-9\r\n\r\n");
        QVERIFY(ranged.startsWith("HTTP/1.1 206"));
        QVERIFY(ranged.endsWith("456789"));
        const QByteArray head = exchange("HEAD /file HTTP/1.1\r\nHost: x\r\n\r\n");
        QVERIFY(head.contains("Content-Type: video/x-matroska"));
        QVERIFY(head.contains("contentFeatures.dlna.org: DLNA.ORG_OP=01"));
    }

    void metadataNamesTheMp4ProfileTheTvAccepts() {
        QCOMPARE(Backend::mimeForUrl(QUrl("http://x/movie.mp4")), QString("video/mp4"));
        const QString metadata = Backend::didlMetadata("A & B <C>", QUrl("http://127.0.0.1:11470/t/movie.mp4?x=1&y=2"));
        QVERIFY(metadata.contains("A &amp; B &lt;C&gt;"));
        QVERIFY(metadata.contains("DLNA.ORG_PN=AVC_MP4_HD_720p_AAC"));
        QVERIFY(metadata.contains("x=1&amp;y=2"));
        QVERIFY(Backend::didlMetadata("T", QUrl("http://x/token/0"), "video/x-matroska", "DLNA.ORG_OP=01")
                    .contains("http-get:*:video/x-matroska:DLNA.ORG_OP=01"));
        const QString inner = Backend::setUriInner(QUrl("http://192.168.1.14:11470/t/0?"), metadata);
        QVERIFY(inner.contains("&lt;DIDL-Lite"));
        QVERIFY(!inner.contains("<![CDATA["));
        const QByteArray envelope = Backend::soapEnvelope("Play", "<InstanceID>0</InstanceID>");
        QVERIFY(envelope.contains("<u:Play "));
        QVERIFY(envelope.contains("<InstanceID>0</InstanceID>"));
        // No subtitle offered: the metadata is exactly the shape above, with
        // no Samsung namespace leaking into ordinary casts.
        QVERIFY(!metadata.contains("sec:"));
        QVERIFY(!metadata.contains("CaptionInfo"));
    }

    void metadataOffersExternalSubtitleForSamsung() {
        const QString sub = "http://192.168.1.14:18081/subtitle.srt";
        const QString metadata = Backend::didlMetadata("T", QUrl("http://192.168.1.14:18081/file"), "video/mp4",
                                                       "*", sub);
        QVERIFY(metadata.contains("xmlns:sec=\"http://sec.co.kr/\""));
        QVERIFY(metadata.contains("<res protocolInfo=\"http-get:*:text/srt:*\">" + sub + "</res>"));
        QVERIFY(metadata.contains("<sec:CaptionInfoEx sec:type=\"srt\">" + sub + "</sec:CaptionInfoEx>"));
        // The video res the TV accepts is unchanged by adding the caption.
        QVERIFY(metadata.contains("DLNA.ORG_PN=AVC_MP4_HD_720p_AAC"));
    }

    void subtitleCompanionDiscovery() {
        QTemporaryDir dir;
        const QString movie = dir.filePath("movie.mp4");
        QVERIFY(write(movie, "fake-movie"));
        QCOMPARE(Backend::subtitlePathFor(movie), QString());
        QCOMPARE(Backend::subtitlePathFor(dir.filePath("gone.mp4")), QString());

        // Another movie's companion and non-.srt files do not count.
        QVERIFY(write(dir.filePath("other.en.srt"), "1"));
        QVERIFY(write(dir.filePath("movie.ass"), "1"));
        QCOMPARE(Backend::subtitlePathFor(movie), QString());

        // Language-tagged variants match; the first in name order wins.
        QVERIFY(write(dir.filePath("movie.pt-br.srt"), "1"));
        QVERIFY(write(dir.filePath("movie.en.srt"), "1"));
        QCOMPARE(Backend::subtitlePathFor(movie), dir.filePath("movie.en.srt"));

        // The exact-name companion beats every tagged variant.
        QVERIFY(write(dir.filePath("movie.srt"), "1"));
        QCOMPARE(Backend::subtitlePathFor(movie), dir.filePath("movie.srt"));
    }

    void fileServerServesCompanionSubtitleAndCaptionHeader() {
        QTemporaryDir dir;
        const QString movie = dir.filePath("clip.mkv");
        const QString subs = dir.filePath("clip.srt");
        QVERIFY(write(movie, "0123456789abcdef"));
        QVERIFY(write(subs, "1\n00:00:01,000 --> 00:00:02,000\nHello\n"));
        FileServer server;
        QVERIFY(server.start(movie, "127.0.0.1", subs));
        const QUrl url(server.url());
        QCOMPARE(QUrl(server.subtitleUrl()).path(), QString("/subtitle.srt"));
        auto exchange = [&](const QByteArray &request) {
            QTcpSocket socket;
            socket.connectToHost(url.host(), quint16(url.port()));
            if (!socket.waitForConnected(3000))
                return QByteArray();
            QEventLoop loop;
            QTimer::singleShot(8000, &loop, &QEventLoop::quit);
            QObject::connect(&socket, &QTcpSocket::disconnected, &loop, &QEventLoop::quit);
            socket.write(request);
            loop.exec();
            return socket.readAll();
        };
        const QByteArray sub = exchange("GET /subtitle.srt HTTP/1.1\r\nHost: x\r\n\r\n");
        QVERIFY(sub.startsWith("HTTP/1.1 200"));
        QVERIFY(sub.contains("Content-Type: text/srt"));
        QVERIFY(sub.endsWith("Hello\n"));

        // The Samsung ask: getCaptionInfo.sec on the video request is
        // answered with the caption URL; without the ask, no header.
        const QByteArray asked = exchange("HEAD /file HTTP/1.1\r\nHost: x\r\ngetCaptionInfo.sec: 1\r\n\r\n");
        QVERIFY(asked.contains("CaptionInfo.sec: " + server.subtitleUrl().toUtf8()));
        const QByteArray unasked = exchange("HEAD /file HTTP/1.1\r\nHost: x\r\n\r\n");
        QVERIFY(!unasked.contains("CaptionInfo.sec:"));
        // No companion configured: nothing to serve, nothing to answer.
        FileServer bare;
        QVERIFY(bare.start(movie, "127.0.0.1"));
        QVERIFY(bare.subtitleUrl().isEmpty());
    }

    void descriptionParsingNeedsAMediaRenderer() {
        const QByteArray xml = "<root><device>"
                               "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>"
                               "<friendlyName>[TV] Samsung 7 Series (43)</friendlyName>"
                               "<modelName>UN43NU7100</modelName>"
                               "<serviceList>\n<service>\n"
                               "<serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>\n"
                               "<controlURL>/upnp/control/AVTransport1</controlURL>\n"
                               "</service>\n<service>\n"
                               "<serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>\n"
                               "<controlURL>/upnp/control/RenderingControl1</controlURL>\n"
                               "</service>\n</serviceList></device></root>";
        QString name, model, control, renderingControl;
        QVERIFY(Backend::parseDescription(xml, &name, &model, &control, &renderingControl));
        QCOMPARE(name, QString("[TV] Samsung 7 Series (43)"));
        QCOMPARE(model, QString("UN43NU7100"));
        QCOMPARE(control, QString("/upnp/control/AVTransport1"));
        QCOMPARE(renderingControl, QString("/upnp/control/RenderingControl1"));
        QVERIFY(!Backend::parseDescription("<root><device><deviceType>urn:other</deviceType></device></root>",
                                           &name, &model, &control));
        QCOMPARE(Backend::transportStateFromXml("<x><CurrentTransportState>PAUSED_PLAYBACK</CurrentTransportState></x>"),
                 QString("PAUSED_PLAYBACK"));
        QCOMPARE(Backend::upnpErrorCode("<errorCode>716</errorCode>"), 716);
        QCOMPARE(Backend::upnpErrorCode("<ok/>"), 0);
    }

    void positionVolumeAndTimeParse() {
        QCOMPARE(Backend::hmsToSeconds("00:12:34"), 754);
        QCOMPARE(Backend::hmsToSeconds("1:02:03.9"), 3723);
        QCOMPARE(Backend::hmsToSeconds("NOT_IMPLEMENTED"), -1);
        QCOMPARE(Backend::hmsToSeconds(""), -1);
        QCOMPARE(Backend::hmsToSeconds("12:34"), -1);
        QCOMPARE(Backend::secondsToHms(754), QString("00:12:34"));
        QCOMPARE(Backend::secondsToHms(0), QString("00:00:00"));
        QCOMPARE(Backend::secondsToHms(-5), QString("00:00:00"));

        int rel = -2, duration = -2;
        QVERIFY(Backend::positionInfoFromXml(
            "<RelTime>00:12:34</RelTime><TrackDuration>01:30:00</TrackDuration>", &rel, &duration));
        QCOMPARE(rel, 754);
        QCOMPARE(duration, 5400);
        QVERIFY(Backend::positionInfoFromXml(
            "<RelTime>00:00:07</RelTime><TrackDuration>NOT_IMPLEMENTED</TrackDuration>", &rel, &duration));
        QCOMPARE(rel, 7);
        QCOMPARE(duration, -1);

        QCOMPARE(Backend::volumeFromXml("<CurrentVolume>42</CurrentVolume>"), 42);
        QCOMPARE(Backend::volumeFromXml("<CurrentVolume>250</CurrentVolume>"), 100);
        QCOMPARE(Backend::volumeFromXml("<ok/>"), -1);
        QCOMPARE(Backend::muteFromXml("<CurrentMute>1</CurrentMute>"), 1);
        QCOMPARE(Backend::muteFromXml("<CurrentMute>true</CurrentMute>"), 1);
        QCOMPARE(Backend::muteFromXml("<CurrentMute>0</CurrentMute>"), 0);
        QCOMPARE(Backend::muteFromXml("<ok/>"), -1);

        const QByteArray envelope = Backend::soapEnvelope("SetVolume", "<InstanceID>0</InstanceID>",
                                                          "RenderingControl");
        QVERIFY(envelope.contains("service:RenderingControl:1"));
        QVERIFY(envelope.contains("<u:SetVolume "));
    }

    void castPlaysPausesAndStopsOnTheTv() {
        QTemporaryDir historyDir;
        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend(nullptr, static_cast<QObject *>(nullptr), historyDir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());
        QVERIFY(backend.tvFound());
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?");
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Play"), 8000);
        QVERIFY(tv.actions.indexOf("SetAVTransportURI") >= 0);
        QVERIFY(tv.actions.indexOf("SetAVTransportURI") < tv.actions.indexOf("Play"));
        QVERIFY(!tv.lastSetBody.contains("127.0.0.1:11470"));
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);

        backend.pauseToggle();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Pause"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.paused(), 8000);

        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Stop"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
    }

    void castPauseStopApplyToEveryCheckedTv() {
        QTemporaryDir dir;
        FakeTv livingRoom;
        livingRoom.friendlyName = "Living Room TV";
        QVERIFY(livingRoom.start());
        FakeTv bedroom;
        bedroom.friendlyName = "Bedroom TV";
        QVERIFY(bedroom.start());
        Backend backend(nullptr, static_cast<QObject *>(nullptr), dir.filePath("history.json"));
        backend.setDescriptionUrl(livingRoom.descriptionUrl());
        backend.addTv(bedroom.descriptionUrl());
        QTRY_COMPARE_WITH_TIMEOUT(backend.discoveredTvs().size(), 2, 8000);
        QVERIFY(backend.discoveredTvs().at(1).toMap().value("selected").toBool());
        QTRY_COMPARE_WITH_TIMEOUT(backend.discoveredTvs().at(1).toMap().value("name").toString(), QString("Bedroom TV"), 8000);
        auto tvStatus = [&backend](const QString &name) { return tvStatusOf(backend.discoveredTvs(), name); };
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(livingRoom.server.serverPort()) + "/token/0?");
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(livingRoom.actions.contains("Play") && bedroom.actions.contains("Play"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(tvStatus("Living Room TV") == "Playing on Living Room TV", 8000);
        QTRY_VERIFY_WITH_TIMEOUT(tvStatus("Bedroom TV") == "Playing on Bedroom TV", 8000);
        backend.pauseToggle();
        QTRY_VERIFY_WITH_TIMEOUT(livingRoom.actions.contains("Pause") && bedroom.actions.contains("Pause"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.paused(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(tvStatus("Bedroom TV") == "Paused on Bedroom TV", 8000);
        backend.pauseToggle();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing() && bedroom.actions.count("Play") == 2, 8000);
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(livingRoom.actions.contains("Stop") && bedroom.actions.contains("Stop"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(tvStatus("Bedroom TV") == "Stopped.", 8000);
    }

    void oneTvFailureDoesNotBlockTheOtherAndUncheckedTvIsSkipped() {
        QTemporaryDir dir;
        FakeTv livingRoom;
        livingRoom.friendlyName = "Living Room TV";
        QVERIFY(livingRoom.start());
        FakeTv bedroom;
        bedroom.friendlyName = "Bedroom TV";
        bedroom.setRejectionsRemaining = 99;
        QVERIFY(bedroom.start());
        Backend backend(nullptr, static_cast<QObject *>(nullptr), dir.filePath("history.json"));
        backend.setDescriptionUrl(livingRoom.descriptionUrl());
        backend.addTv(bedroom.descriptionUrl());
        QTRY_COMPARE_WITH_TIMEOUT(backend.discoveredTvs().size(), 2, 8000);
        auto tvStatus = [&backend](const QString &name) { return tvStatusOf(backend.discoveredTvs(), name); };
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(livingRoom.server.serverPort()) + "/token/0?");
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(livingRoom.actions.contains("Play") && backend.playing(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(tvStatus("Bedroom TV") == "The TV returned error 716.", 8000);
        QTRY_VERIFY_WITH_TIMEOUT(tvStatus("Living Room TV") == "Playing on Living Room TV", 8000);
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
        const int bedroomSets = bedroom.actions.count("SetAVTransportURI");
        backend.setTvSelected(1, false);
        QVERIFY(!backend.discoveredTvs().at(1).toMap().value("selected").toBool());
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(livingRoom.actions.count("Play") == 2, 8000);
        QTest::qWait(300);
        QCOMPARE(bedroom.actions.count("SetAVTransportURI"), bedroomSets);
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
    }

    void volumeMutePositionAndSeekOnTheTv() {
        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend;
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?");
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        // A refresh settles everything (transport, position with its probe
        // seek, then volume) before it answers, so wait for its word rather
        // than racing the refresh the cast itself started.
        {
            QSignalSpy refreshed(&backend, &Backend::actionFinished);
            backend.refreshState();
            QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
        }
        QVERIFY(backend.volumeAvailable());
        QCOMPARE(backend.volume(), 42);
        QVERIFY(!backend.muted());
        QCOMPARE(backend.positionSeconds(), 754);
        QCOMPARE(backend.durationSeconds(), 5400);
        QVERIFY(backend.seekSupported());
        QVERIFY(tv.actions.contains("Seek"));
        QVERIFY(tv.lastSeekBody.contains("<Target>00:12:34</Target>"));

        backend.setVolume(17);
        QTRY_VERIFY_WITH_TIMEOUT(tv.volume == 17 && backend.volume() == 17, 8000);
        QVERIFY(tv.lastVolumeBody.contains("<DesiredVolume>17</DesiredVolume>"));
        QVERIFY(tv.requestLines.join('\n').contains("POST /upnp/control/RenderingControl1"));

        backend.setMuted(true);
        QTRY_VERIFY_WITH_TIMEOUT(tv.muted && backend.muted(), 8000);
        QVERIFY(tv.lastMuteBody.contains("<DesiredMute>1</DesiredMute>"));
        backend.setMuted(false);
        QTRY_VERIFY_WITH_TIMEOUT(!tv.muted && !backend.muted(), 8000);

        backend.seekTo(600);
        QTRY_VERIFY_WITH_TIMEOUT(tv.positionSeconds == 600 && backend.positionSeconds() == 600, 8000);
        QVERIFY(tv.lastSeekBody.contains("<Unit>REL_TIME</Unit>"));
        QVERIFY(tv.lastSeekBody.contains("<Target>00:10:00</Target>"));
        QVERIFY(backend.seekSupported());
    }

    void seekRefusedKeepsThePositionAndDisablesDragging() {
        // The Samsung UN43NU7100 in the issue: Seek is refused, but the
        // position and volume must still read.
        FakeTv tv;
        tv.seekAccepted = false;
        QVERIFY(tv.start());
        Backend backend;
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?");
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        {
            QSignalSpy refreshed(&backend, &Backend::actionFinished);
            backend.refreshState();
            QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
        }
        QVERIFY(backend.volumeAvailable());
        QVERIFY(tv.actions.contains("Seek"));
        QVERIFY(!backend.seekSupported());
        QCOMPARE(backend.positionSeconds(), 754);
        QCOMPARE(backend.durationSeconds(), 5400);
        QCOMPARE(backend.volume(), 42);

        // An explicit seek is still attempted once and refused the same way.
        {
            QSignalSpy sought(&backend, &Backend::actionFinished);
            backend.seekTo(600);
            QTRY_VERIFY_WITH_TIMEOUT(sought.count() > 0, 8000);
            QVERIFY(!sought.at(0).at(0).toBool());
        }
        QCOMPARE(tv.positionSeconds, 754);
        QCOMPARE(backend.positionSeconds(), 754);
        QVERIFY(!backend.seekSupported());
        QVERIFY(backend.playing());
    }

    void resumeDecisionsHandleStaleAndArrivedPositions() {
        using ResumeAction = Backend::ResumeAction;
        QVERIFY(Backend::resumeAction(754, 5400, 0, 5400) == ResumeAction::Seek);
        QVERIFY(Backend::resumeAction(754, 5400, 754, 5400) == ResumeAction::AlreadyThere);
        QVERIFY(Backend::resumeAction(754, 5400, 800, 5400) == ResumeAction::AlreadyThere);
        QVERIFY(Backend::resumeAction(0, 5400, 0, 5400) == ResumeAction::Discard);
        // Saved at (or past) the end, under either reported duration.
        QVERIFY(Backend::resumeAction(5400, 5400, 0, 5400) == ResumeAction::Discard);
        QVERIFY(Backend::resumeAction(754, 5400, 0, 700) == ResumeAction::Discard);
        // The source changed under the same URL: the duration gives it away.
        QVERIFY(Backend::resumeAction(5000, 5400, 0, 3600) == ResumeAction::Discard);
        // An unreported duration cannot stale a position: still try the seek.
        QVERIFY(Backend::resumeAction(754, 0, 0, 0) == ResumeAction::Seek);
        QVERIFY(Backend::resumeAction(754, 5400, 0, 0) == ResumeAction::Seek);
    }

    void recastResumesAtTheSavedPosition() {
        QTemporaryDir dir;
        const QString path = dir.filePath("history.json");
        FakeTv tv;
        QVERIFY(tv.start());
        const QString stream = "http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?";
        {
            Backend backend(nullptr, static_cast<QObject *>(nullptr), path);
            backend.setDescriptionUrl(tv.descriptionUrl());
            backend.setSourceUrl(stream);
            backend.cast();
            QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
            {
                QSignalSpy refreshed(&backend, &Backend::actionFinished);
                backend.refreshState();
                QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
            }
            QCOMPARE(backend.positionSeconds(), 754);
            QCOMPARE(backend.durationSeconds(), 5400);
        }
        // The position poll saved where playback got to, per URL, with its
        // duration, in the same atomic history file.
        const History saved(path);
        QCOMPARE(saved.positionFor(stream).positionSeconds, 754);
        QCOMPARE(saved.positionFor(stream).durationSeconds, 5400);
        QVERIFY(saved.positionFor("http://127.0.0.1:11470/other").url.isEmpty());

        // A later cast of the same stream (a new run, the TV at the start
        // again) seeks back to the saved position instead of from zero.
        tv.positionSeconds = 0;
        tv.actions.clear();
        tv.lastSeekBody.clear();
        {
            Backend backend(nullptr, static_cast<QObject *>(nullptr), path);
            backend.setDescriptionUrl(tv.descriptionUrl());
            backend.setSourceUrl(stream);
            backend.cast();
            QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
            {
                QSignalSpy refreshed(&backend, &Backend::actionFinished);
                backend.refreshState();
                QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
            }
            QVERIFY(backend.playing());
            QCOMPARE(tv.actions.count("Seek"), 1);
            QVERIFY(tv.lastSeekBody.contains("<Unit>REL_TIME</Unit>"));
            QVERIFY(tv.lastSeekBody.contains("<Target>00:12:34</Target>"));
            QCOMPARE(tv.positionSeconds, 754);
            QCOMPARE(backend.positionSeconds(), 754);
            QVERIFY(backend.seekSupported());
            backend.stop();
            QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
        }
    }

    void recastResumeRefusedByTvPlaysFromTheStartAndDropsThePosition() {
        // The Samsung UN43NU7100: Seek refused, so the recast just plays
        // from the beginning and the saved position is discarded.
        QTemporaryDir dir;
        const QString path = dir.filePath("history.json");
        FakeTv tv;
        tv.seekAccepted = false;
        QVERIFY(tv.start());
        const QString stream = "http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?";
        {
            Backend backend(nullptr, static_cast<QObject *>(nullptr), path);
            backend.setDescriptionUrl(tv.descriptionUrl());
            backend.setSourceUrl(stream);
            backend.cast();
            QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
            {
                QSignalSpy refreshed(&backend, &Backend::actionFinished);
                backend.refreshState();
                QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
            }
            // Reporting the position still works: it was saved on the way.
            QCOMPARE(backend.positionSeconds(), 754);
            QVERIFY(!backend.seekSupported());
        }
        QCOMPARE(History(path).positionFor(stream).positionSeconds, 754);

        tv.positionSeconds = 0;
        tv.actions.clear();
        tv.lastSeekBody.clear();
        {
            Backend backend(nullptr, static_cast<QObject *>(nullptr), path);
            backend.setDescriptionUrl(tv.descriptionUrl());
            backend.setSourceUrl(stream);
            backend.cast();
            QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
            {
                QSignalSpy refreshed(&backend, &Backend::actionFinished);
                backend.refreshState();
                QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
            }
            QVERIFY(backend.playing());
            // The resume was attempted, refused, and the cast went on from
            // the start without breaking.
            QVERIFY(tv.lastSeekBody.contains("<Target>00:12:34</Target>"));
            QCOMPARE(tv.positionSeconds, 0);
            QCOMPARE(backend.positionSeconds(), 0);
            QVERIFY(!backend.seekSupported());
        }
        QVERIFY(History(path).positionFor(stream).url.isEmpty());
    }

    void recastDropsPositionWhenTheDurationChanged() {
        QTemporaryDir dir;
        const QString path = dir.filePath("history.json");
        FakeTv tv;
        QVERIFY(tv.start());
        const QString stream = "http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?";
        {
            Backend backend(nullptr, static_cast<QObject *>(nullptr), path);
            backend.setDescriptionUrl(tv.descriptionUrl());
            backend.setSourceUrl(stream);
            backend.cast();
            QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
            {
                QSignalSpy refreshed(&backend, &Backend::actionFinished);
                backend.refreshState();
                QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
            }
            QCOMPARE(backend.positionSeconds(), 754);
        }
        QCOMPARE(History(path).positionFor(stream).durationSeconds, 5400);

        // The same URL now serves a different cut: its duration is the
        // stale position's giveaway, so no resume seek is attempted (the
        // only Seek left is the harmless probe to where it already is).
        tv.positionSeconds = 0;
        tv.durationSeconds = 3600;
        tv.actions.clear();
        tv.lastSeekBody.clear();
        {
            Backend backend(nullptr, static_cast<QObject *>(nullptr), path);
            backend.setDescriptionUrl(tv.descriptionUrl());
            backend.setSourceUrl(stream);
            backend.cast();
            QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
            {
                QSignalSpy refreshed(&backend, &Backend::actionFinished);
                backend.refreshState();
                QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
            }
            QVERIFY(backend.playing());
            QCOMPARE(backend.durationSeconds(), 3600);
            QCOMPARE(tv.positionSeconds, 0);
            QCOMPARE(backend.positionSeconds(), 0);
            QVERIFY(!tv.lastSeekBody.contains("00:12:34"));
            QVERIFY(tv.lastSeekBody.contains("<Target>00:00:00</Target>"));
        }
        QVERIFY(History(path).positionFor(stream).url.isEmpty());
    }

    void recastResumeRetriesWhileTheTvIsTransitioning() {
        // 701 is how the Samsung answers while it transitions: the resume
        // seek is retried on the next polls instead of being given up on,
        // and lands once the TV settles.
        QTemporaryDir dir;
        const QString path = dir.filePath("history.json");
        FakeTv tv;
        QVERIFY(tv.start());
        const QString stream = "http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?";
        {
            Backend backend(nullptr, static_cast<QObject *>(nullptr), path);
            backend.setDescriptionUrl(tv.descriptionUrl());
            backend.setSourceUrl(stream);
            backend.cast();
            QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
            {
                QSignalSpy refreshed(&backend, &Backend::actionFinished);
                backend.refreshState();
                QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
            }
            QCOMPARE(backend.positionSeconds(), 754);
        }
        QCOMPARE(History(path).positionFor(stream).positionSeconds, 754);

        tv.positionSeconds = 0;
        tv.seekRejectionCode = 701;
        tv.seekRejectionsRemaining = 2;
        tv.actions.clear();
        tv.lastSeekBody.clear();
        {
            Backend backend(nullptr, static_cast<QObject *>(nullptr), path);
            backend.setDescriptionUrl(tv.descriptionUrl());
            backend.setSourceUrl(stream);
            backend.cast();
            QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
            // The cast's own confirming poll is the first attempt; drive a
            // few more polls by hand until the third attempt lands.
            for (int poll = 0; poll < 4; ++poll) {
                QSignalSpy refreshed(&backend, &Backend::actionFinished);
                backend.refreshState();
                QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
            }
            QVERIFY(backend.playing());
            QCOMPARE(tv.actions.count("Seek"), 3);
            QCOMPARE(tv.positionSeconds, 754);
            QCOMPARE(backend.positionSeconds(), 754);
            QVERIFY(backend.seekSupported());
        }
        QCOMPARE(History(path).positionFor(stream).positionSeconds, 754);
    }

    void recastAlreadyThereDoesNotSeekBackwards() {
        // A TV that kept its own place past the saved position needs no
        // resume seek: playback simply continues from where it is, and
        // saving moves on from there.
        QTemporaryDir dir;
        const QString path = dir.filePath("history.json");
        FakeTv tv;
        QVERIFY(tv.start());
        const QString stream = "http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?";
        {
            Backend backend(nullptr, static_cast<QObject *>(nullptr), path);
            backend.setDescriptionUrl(tv.descriptionUrl());
            backend.setSourceUrl(stream);
            backend.cast();
            QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
            {
                QSignalSpy refreshed(&backend, &Backend::actionFinished);
                backend.refreshState();
                QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
            }
            QCOMPARE(backend.positionSeconds(), 754);
        }

        tv.positionSeconds = 800;
        tv.actions.clear();
        tv.lastSeekBody.clear();
        {
            Backend backend(nullptr, static_cast<QObject *>(nullptr), path);
            backend.setDescriptionUrl(tv.descriptionUrl());
            backend.setSourceUrl(stream);
            backend.cast();
            QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
            {
                QSignalSpy refreshed(&backend, &Backend::actionFinished);
                backend.refreshState();
                QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
            }
            QVERIFY(backend.playing());
            QCOMPARE(tv.positionSeconds, 800);
            QCOMPARE(backend.positionSeconds(), 800);
            // The only Seek was the probe to where the TV already is.
            QVERIFY(tv.lastSeekBody.contains("<Target>00:13:20</Target>"));
            QVERIFY(!tv.lastSeekBody.contains("00:12:34"));
        }
        QCOMPARE(History(path).positionFor(stream).positionSeconds, 800);
    }

    void castLocalFileServesItAndPlays() {
        QTemporaryDir dir;
        const QString movie = dir.filePath("movie.mp4");
        QVERIFY(write(movie, "fake-movie-bytes"));
        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend(nullptr, static_cast<QObject *>(nullptr), dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("file://" + movie);
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Play"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        QCOMPARE(backend.recentSources().size(), 1);
        QCOMPARE(backend.recentSources().first().toMap().value("kind").toString(), QString("file"));
        QCOMPARE(backend.recentSources().first().toMap().value("url").toString(), movie);
        QVERIFY(tv.lastSetBody.contains("/file"));
        QVERIFY(!tv.lastSetBody.contains("file://"));
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Stop"), 8000);
    }

    void localFileCastOffersCompanionSubtitle() {
        QTemporaryDir dir;
        const QString movie = dir.filePath("movie.mp4");
        QVERIFY(write(movie, "fake-movie-bytes"));
        QVERIFY(write(dir.filePath("movie.srt"), "1\n00:00:01,000 --> 00:00:02,000\nHello\n"));
        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend(nullptr, static_cast<QObject *>(nullptr), dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("file://" + movie);
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Play"), 8000);
        // The SetAVTransportURI metadata offers the served companion both
        // ways a renderer may read it: a text/srt res and sec:CaptionInfoEx.
        QVERIFY(tv.lastSetBody.contains("/subtitle.srt"));
        QVERIFY(tv.lastSetBody.contains("text/srt"));
        QVERIFY(tv.lastSetBody.contains("CaptionInfoEx"));
        // Let the cast's confirming refresh finish, or stop() lands while
        // the cast is still busy and is dropped without reaching the TV.
        waitForCastRefreshToSettle(backend);
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Stop"), 8000);
        // The stop's confirming poll outlives the Stop itself; a cast
        // started while it is in flight would be dropped as busy.
        QTRY_VERIFY_WITH_TIMEOUT(!backend.busy(), 8000);

        // Without a companion beside the file, the cast offers none.
        const QString bare = dir.filePath("bare.mp4");
        QVERIFY(write(bare, "fake-movie-bytes"));
        tv.lastSetBody.clear();
        tv.actions.clear();
        backend.setSourceUrl("file://" + bare);
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Play"), 8000);
        QVERIFY(!tv.lastSetBody.contains("CaptionInfoEx"));
        QVERIFY(!tv.lastSetBody.contains("/subtitle.srt"));
        waitForCastRefreshToSettle(backend);
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Stop"), 8000);
    }

    void watchdogReplaysAfterUnexpectedStop() {
        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend;
        // A window long enough to read the countdown status in.
        backend.setWatchdogForTest(3, 1500);
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?");
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        // Drive the state poll by hand from here, not by the 4 s timer.
        waitForCastRefreshToSettle(backend);
        backend.setMonitoring(false);
        QCOMPARE(tv.actions.count("SetAVTransportURI"), 1);

        // The TV's player closes mid-session: STOPPED with no one asking.
        tv.transportState = "STOPPED";
        backend.refreshState();
        QTRY_VERIFY_WITH_TIMEOUT(backend.reconnecting(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.statusText().contains("Reconnecting in"), 8000);

        // The watchdog re-issues Set+Play for the same stream and recovers.
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.count("SetAVTransportURI") == 2 && backend.playing(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.reconnecting(), 8000);
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
    }

    void watchdogIgnoresAManualStop() {
        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend;
        backend.setWatchdogForTest(3, 300);
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?");
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        waitForCastRefreshToSettle(backend);
        backend.setMonitoring(false);

        // The user stops on purpose; a later STOPPED report is the tail of
        // that stop, never something to "fix" by replaying.
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
        const int sets = tv.actions.count("SetAVTransportURI");
        tv.transportState = "STOPPED";
        backend.refreshState();
        QTest::qWait(1200);
        QCOMPARE(tv.actions.count("SetAVTransportURI"), sets);
        QVERIFY(!backend.reconnecting());
        QCOMPARE(backend.statusText(), QString("Stopped."));
    }

    void watchdogStopDuringTheRetryWindowCancelsTheReplay() {
        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend;
        backend.setWatchdogForTest(3, 1500);
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?");
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        waitForCastRefreshToSettle(backend);
        backend.setMonitoring(false);

        tv.transportState = "STOPPED";
        backend.refreshState();
        QTRY_VERIFY_WITH_TIMEOUT(backend.reconnecting(), 8000);

        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.reconnecting(), 8000);
        QTest::qWait(2000);
        QCOMPARE(tv.actions.count("SetAVTransportURI"), 1);
        QCOMPARE(backend.statusText(), QString("Stopped."));
    }

    void watchdogReplaysWhenTheStatePollFails() {
        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend;
        backend.setWatchdogForTest(3, 300);
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?");
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        // The cast's own confirming refresh must land before the injected
        // failure, or it would be the one to consume it.
        waitForCastRefreshToSettle(backend);
        backend.setMonitoring(false);

        // One poll goes unanswered (player closed, network blip) and the
        // next one answers again: the replay lands on a live TV.
        tv.transportInfoFailures = 1;
        backend.refreshState();
        QTRY_VERIFY_WITH_TIMEOUT(backend.reconnecting(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.count("SetAVTransportURI") == 2 && backend.playing(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.reconnecting(), 8000);
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
    }

    void watchdogGivesUpAtTheAttemptCeiling() {
        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend;
        backend.setWatchdogForTest(3, 100);
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?");
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        waitForCastRefreshToSettle(backend);
        backend.setMonitoring(false);
        QCOMPARE(tv.actions.count("SetAVTransportURI"), 1);

        // Every replay is dropped again at once: three tries, then stop.
        tv.stayStopped = true;
        tv.transportState = "STOPPED";
        backend.refreshState();
        QTRY_VERIFY_WITH_TIMEOUT(backend.statusText().contains("gave up"), 8000);
        QCOMPARE(tv.actions.count("SetAVTransportURI"), 4);
        QVERIFY(!backend.reconnecting());
        QVERIFY(!backend.playing() && !backend.paused());
    }
    void queueCastsItemByItemAndEndsStopped() {
        QTemporaryDir dir;
        FakeTv tv;
        QVERIFY(tv.start());
        const QString port = QString::number(tv.server.serverPort());
        const QString playlist = dir.filePath("list.m3u");
        QVERIFY(write(playlist, ("#EXTM3U\n#EXTINF:-1,First episode\nhttp://127.0.0.1:" + port
                                    + "/one.mp4\n#EXTINF:-1,Second episode\nhttp://127.0.0.1:"
                                    + port + "/two.mp4\n")
                                   .toUtf8()));
        Backend backend(nullptr, static_cast<QObject *>(nullptr), dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl(playlist);
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        QCOMPARE(backend.queue().size(), 2);
        QCOMPARE(backend.queueIndex(), 0);
        QCOMPARE(backend.queue().at(0).toMap().value("label").toString(), QString("First episode"));
        QVERIFY(backend.queue().at(0).toMap().value("current").toBool());
        QVERIFY(tv.lastSetBody.contains("/one.mp4"));

        // The playing item cannot be removed from under the TV.
        backend.removeFromQueue(0);
        QCOMPARE(backend.queue().size(), 2);

        waitForCastRefreshToSettle(backend);
        backend.setMonitoring(false);

        // The item plays through to its end (a poll while still PLAYING
        // learns the near-end position the advance decision reads), then
        // the TV stops: the queue advances with a fresh SetAVTransportURI
        // for the second item.
        tv.positionSeconds = tv.durationSeconds;
        {
            QSignalSpy refreshed(&backend, &Backend::actionFinished);
            backend.refreshState();
            QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
        }
        QCOMPARE(backend.positionSeconds(), tv.durationSeconds);
        tv.transportState = "STOPPED";
        backend.refreshState();
        QTRY_VERIFY_WITH_TIMEOUT(backend.queueIndex() == 1 && backend.playing(), 8000);
        QCOMPARE(tv.actions.count("Play"), 2);
        QVERIFY(tv.lastSetBody.contains("/two.mp4"));
        QVERIFY(backend.queue().at(1).toMap().value("current").toBool());
        QVERIFY(!backend.queue().at(0).toMap().value("current").toBool());

        // Pause and resume still act on the current item alone.
        backend.pauseToggle();
        QTRY_VERIFY_WITH_TIMEOUT(backend.paused() && backend.queueIndex() == 1, 8000);
        backend.pauseToggle();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing() && backend.queueIndex() == 1, 8000);

        // The last item ends: the queue stops instead of replaying it.
        tv.transportState = "STOPPED";
        backend.refreshState();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
        QCOMPARE(backend.statusText(), QString("Stopped."));
        QCOMPARE(backend.queueIndex(), 1);
        QTest::qWait(800);
        QCOMPARE(tv.actions.count("Play"), 3); // cast, advance, resume
        QCOMPARE(tv.actions.count("SetAVTransportURI"), 2);
    }

    void queueStopStopsTheQueue() {
        QTemporaryDir dir;
        FakeTv tv;
        QVERIFY(tv.start());
        const QString port = QString::number(tv.server.serverPort());
        const QString playlist = dir.filePath("list.m3u");
        QVERIFY(write(playlist,
                      ("#EXTM3U\nhttp://127.0.0.1:" + port + "/one.mp4\nhttp://127.0.0.1:" + port + "/two.mp4\n")
                          .toUtf8()));
        Backend backend(nullptr, static_cast<QObject *>(nullptr), dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl(playlist);
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        waitForCastRefreshToSettle(backend);
        backend.setMonitoring(false);

        // A manual stop stops the queue: a later STOPPED report (the tail
        // of that stop) advances nothing and replays nothing.
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
        tv.transportState = "STOPPED";
        backend.refreshState();
        QTest::qWait(600);
        QCOMPARE(backend.queueIndex(), 0);
        QCOMPARE(tv.actions.count("Play"), 1);
        QCOMPARE(backend.statusText(), QString("Stopped."));
    }

    void queueReconnectsSameItemAfterMidItemDrop() {
        QTemporaryDir dir;
        FakeTv tv;
        QVERIFY(tv.start());
        const QString port = QString::number(tv.server.serverPort());
        const QString playlist = dir.filePath("list.m3u");
        QVERIFY(write(playlist,
                      ("#EXTM3U\nhttp://127.0.0.1:" + port + "/one.mp4\nhttp://127.0.0.1:" + port + "/two.mp4\n")
                          .toUtf8()));
        Backend backend(nullptr, static_cast<QObject *>(nullptr), dir.filePath("history.json"));
        backend.setWatchdogForTest(3, 300);
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl(playlist);
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        waitForCastRefreshToSettle(backend);
        backend.setMonitoring(false);

        // Stopped well before the item's end (the fake TV sits at 754 of
        // 5400 s): a drop, so the watchdog replays this item rather than
        // the queue skipping the episode.
        tv.transportState = "STOPPED";
        backend.refreshState();
        QTRY_VERIFY_WITH_TIMEOUT(backend.reconnecting(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing() && tv.actions.count("SetAVTransportURI") == 2, 8000);
        QCOMPARE(backend.queueIndex(), 0);
        QVERIFY(tv.lastSetBody.contains("/one.mp4"));
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
    }

    void remotePlaylistFetchesIntoAQueue() {
        QTemporaryDir dir;
        FakeTv tv;
        QVERIFY(tv.start());
        const QString tvPort = QString::number(tv.server.serverPort());
        const QByteArray content = ("#EXTM3U\n#EXTINF:-1,Remote one\nhttp://127.0.0.1:" + tvPort
                                    + "/one.mp4\n#EXTINF:-1,Remote two\nhttp://127.0.0.1:" + tvPort + "/two.mp4\n")
                                       .toUtf8();
        // A stand-in playlist host: whatever arrives gets the playlist.
        QTcpServer playlistServer;
        QVERIFY(playlistServer.listen(QHostAddress::LocalHost, 0));
        connect(&playlistServer, &QTcpServer::newConnection, [&playlistServer, content] {
            while (auto *socket = playlistServer.nextPendingConnection()) {
                connect(socket, &QTcpSocket::readyRead, &playlistServer, [socket, content] {
                    socket->readAll();
                    socket->write("HTTP/1.1 200 OK\r\nContent-Type: audio/x-mpegurl\r\nContent-Length: "
                                  + QByteArray::number(content.size()) + "\r\nConnection: close\r\n\r\n" + content);
                    connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
                    socket->disconnectFromHost();
                });
            }
        });

        Backend backend(nullptr, static_cast<QObject *>(nullptr), dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(playlistServer.serverPort()) + "/list.m3u");
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        QCOMPARE(backend.queue().size(), 2);
        QCOMPARE(backend.queue().at(0).toMap().value("label").toString(), QString("Remote one"));
        QVERIFY(tv.lastSetBody.contains("/one.mp4"));
        waitForCastRefreshToSettle(backend);
        backend.setMonitoring(false);

        // And it advances like a local queue when the item ends.
        tv.positionSeconds = tv.durationSeconds;
        {
            QSignalSpy refreshed(&backend, &Backend::actionFinished);
            backend.refreshState();
            QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
        }
        tv.transportState = "STOPPED";
        backend.refreshState();
        QTRY_VERIFY_WITH_TIMEOUT(backend.queueIndex() == 1 && backend.playing(), 8000);
        QVERIFY(tv.lastSetBody.contains("/two.mp4"));
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
    }

    void emptyPlaylistReportsAnError() {
        QTemporaryDir dir;
        FakeTv tv;
        QVERIFY(tv.start());
        const QString playlist = dir.filePath("empty.m3u");
        QVERIFY(write(playlist, "#EXTM3U\n# nothing playable in here\n"));
        Backend backend(nullptr, static_cast<QObject *>(nullptr), dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl(playlist);
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.statusText() == "That playlist is empty or could not be read.", 8000);
        QVERIFY(!backend.busy());
        QVERIFY(backend.queue().isEmpty());
        QVERIFY(!tv.actions.contains("Play"));
    }

    void queueRemoveReorderAndPlay() {
        QTemporaryDir dir;
        FakeTv tv;
        QVERIFY(tv.start());
        const QString port = QString::number(tv.server.serverPort());
        const QString playlist = dir.filePath("list.m3u");
        QVERIFY(write(playlist, ("#EXTM3U\n#EXTINF:-1,Alpha\nhttp://127.0.0.1:" + port
                                    + "/a.mp4\n#EXTINF:-1,Beta\nhttp://127.0.0.1:"
                                    + port + "/b.mp4\n#EXTINF:-1,Gamma\nhttp://127.0.0.1:" + port + "/c.mp4\n")
                                   .toUtf8()));
        FakeMprisWatcher watcher;
        Backend backend(nullptr, &watcher, dir.filePath("history.json"));
        watcher.play("file://" + playlist);
        QCOMPARE(backend.queue().size(), 3);
        QCOMPARE(backend.queueIndex(), 0);
        QVERIFY(backend.streamDetected());
        auto labels = [&backend] {
            QStringList names;
            for (const QVariant &item : backend.queue())
                names << item.toMap().value("label").toString();
            return names;
        };
        QCOMPARE(labels(), (QStringList{"Alpha", "Beta", "Gamma"}));

        // Reordering keeps the current item current, wherever it lands.
        backend.moveQueueItem(2, 0);
        QCOMPARE(labels(), (QStringList{"Gamma", "Alpha", "Beta"}));
        QCOMPARE(backend.queueIndex(), 1);
        backend.moveQueueItem(1, 2);
        QCOMPARE(labels(), (QStringList{"Gamma", "Beta", "Alpha"}));
        QCOMPARE(backend.queueIndex(), 2);
        backend.moveQueueItem(-1, 0);
        backend.moveQueueItem(0, 99);
        QCOMPARE(labels(), (QStringList{"Gamma", "Beta", "Alpha"}));

        // Playing an item casts it now and makes it current.
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.playQueueItem(0);
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing() && backend.queueIndex() == 0, 8000);
        QVERIFY(tv.lastSetBody.contains("/c.mp4"));
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);

        // Removing before the current item shifts the index with it;
        // removing the current while stopped adopts the item that takes
        // its place as the source, without casting.
        backend.moveQueueItem(0, 2);
        QCOMPARE(labels(), (QStringList{"Beta", "Alpha", "Gamma"}));
        QCOMPARE(backend.queueIndex(), 2);
        backend.removeFromQueue(0);
        QCOMPARE(labels(), (QStringList{"Alpha", "Gamma"}));
        QCOMPARE(backend.queueIndex(), 1);
        backend.removeFromQueue(1);
        QCOMPARE(labels(), (QStringList{"Alpha"}));
        QCOMPARE(backend.queueIndex(), 0);
        QVERIFY(backend.sourceUrl().contains("/a.mp4"));
        backend.removeFromQueue(99);
        QCOMPARE(backend.queue().size(), 1);
        backend.removeFromQueue(0);
        QVERIFY(backend.queue().isEmpty());
        QCOMPARE(backend.queueIndex(), -1);
    }

    void codecRejectionAndEarlyStopDecisions() {
        // 714/716 on Set or Play is the TV rejecting the format; other
        // errors are transitions and transport trouble, never an offer.
        QVERIFY(Backend::isCodecRejection(714));
        QVERIFY(Backend::isCodecRejection(716));
        QVERIFY(!Backend::isCodecRejection(701));
        QVERIFY(!Backend::isCodecRejection(718));
        QVERIFY(!Backend::isCodecRejection(0));
        QVERIFY(!Backend::isCodecRejection(-1));

        QVERIFY(Backend::stoppedRightAfterPlay(0, 0));
        QVERIFY(Backend::stoppedRightAfterPlay(14999, 5));
        QVERIFY(!Backend::stoppedRightAfterPlay(15000, 0));
        QVERIFY(!Backend::stoppedRightAfterPlay(5000, 6));
        QVERIFY(!Backend::stoppedRightAfterPlay(5000, 754));
        QVERIFY(!Backend::stoppedRightAfterPlay(-1, 0));
    }

    void ffmpegArgumentsAndProgressParsing() {
        const QStringList args = FfmpegTranscoder::arguments("in.mkv", "out.mp4");
        QCOMPARE(args.last(), QString("out.mp4"));
        QCOMPARE(args.at(args.indexOf("-i") + 1), QString("in.mkv"));
        QCOMPARE(args.at(args.indexOf("-profile:v") + 1), QString("main"));
        QVERIFY(args.contains("libx264"));
        QVERIFY(args.contains("aac"));
        QVERIFY(args.contains("0:a:0?"));
        QVERIFY(args.contains("+faststart"));

        QCOMPARE(FfmpegTranscoder::probeArguments("in.mkv").last(), QString("in.mkv"));
        QVERIFY(FfmpegTranscoder::probeArguments("in.mkv").contains("format=duration"));

        QCOMPARE(FfmpegTranscoder::positionMsFromProgressLine("out_time_us=1500000"), qint64(1500));
        QCOMPARE(FfmpegTranscoder::positionMsFromProgressLine("out_time=00:01:30.500000"), qint64(90500));
        QCOMPARE(FfmpegTranscoder::positionMsFromProgressLine("frame=42"), qint64(-1));

        QCOMPARE(FfmpegTranscoder::percentFor(50000, 100000), 50);
        QCOMPARE(FfmpegTranscoder::percentFor(150000, 100000), 100);
        QCOMPARE(FfmpegTranscoder::percentFor(-1, 100000), -1);
        QCOMPARE(FfmpegTranscoder::percentFor(10, 0), -1);

        QCOMPARE(FfmpegTranscoder::durationMsFromProbeOutput("12.5\n"), qint64(12500));
        QCOMPARE(FfmpegTranscoder::durationMsFromProbeOutput("N/A"), qint64(-1));
        QCOMPARE(FfmpegTranscoder::durationMsFromProbeOutput(""), qint64(-1));
    }

    void codecFailureOffersConvertWhichCastsTheMp4() {
        QTemporaryDir dir;
        const QString movie = dir.filePath("movie.mkv");
        QVERIFY(write(movie, "fake-mkv-bytes"));
        FakeTv tv;
        tv.setRejectionsRemaining = 1;
        tv.setRejectionCode = 716;
        QVERIFY(tv.start());
        FakeTranscoder transcoder;
        Backend backend(nullptr, nullptr, &transcoder, dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("file://" + movie);
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.convertOffered(), 8000);
        QVERIFY(!backend.playing());
        QCOMPARE(backend.statusText(), QString("The TV returned error 716."));

        // One click converts the original file, serves the MP4 from Beam's
        // own file server and casts that; history keeps the original file.
        backend.convertToMp4();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        QCOMPARE(transcoder.lastInput, movie);
        QVERIFY(transcoder.lastOutput.endsWith(".mp4"));
        QVERIFY(QFileInfo::exists(transcoder.lastOutput));
        QVERIFY(backend.servingFile());
        QCOMPARE(tv.actions.count("SetAVTransportURI"), 2);
        QVERIFY(tv.lastSetBody.contains("/file"));
        QVERIFY(!backend.convertOffered());
        QCOMPARE(backend.recentSources().size(), 1);
        QCOMPARE(backend.recentSources().first().toMap().value("url").toString(), movie);
        QCOMPARE(backend.recentSources().first().toMap().value("kind").toString(), QString("file"));

        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
    }

    void codecFailureFromPlayOffersConvert() {
        QTemporaryDir dir;
        FakeTv tv;
        tv.playRejectionsRemaining = 3;
        tv.playRejectionCode = 714;
        QVERIFY(tv.start());
        Backend backend(nullptr, static_cast<QObject *>(nullptr), dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?");
        backend.cast();
        // Play is retried twice before its failure is final.
        QTRY_VERIFY_WITH_TIMEOUT(backend.convertOffered(), 15000);
        QCOMPARE(tv.actions.count("Play"), 3);
        QCOMPARE(backend.statusText(), QString("The TV returned error 714."));
        QVERIFY(!backend.playing());
    }

    void conversionFailureReoffersAndCancelFreesTheApp() {
        QTemporaryDir dir;
        const QString movie = dir.filePath("movie.mkv");
        QVERIFY(write(movie, "fake-mkv-bytes"));
        FakeTv tv;
        tv.setRejectionsRemaining = 1;
        QVERIFY(tv.start());
        FakeTranscoder transcoder;
        Backend backend(nullptr, nullptr, &transcoder, dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("file://" + movie);
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.convertOffered(), 8000);

        // No ffmpeg: the click explains, keeps the offer, and blocks nothing.
        transcoder.availableFlag = false;
        backend.convertToMp4();
        QVERIFY(!backend.converting());
        QVERIFY(!backend.busy());
        QVERIFY(backend.convertOffered());
        QCOMPARE(backend.statusText(), QString("ffmpeg was not found. Install it to convert this stream."));

        // A failed conversion drops its partial output and offers again.
        transcoder.availableFlag = true;
        transcoder.mode = FakeTranscoder::Mode::Fail;
        backend.convertToMp4();
        QTRY_VERIFY_WITH_TIMEOUT(backend.converting(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.convertOffered() && !backend.busy(), 8000);
        QVERIFY(!QFileInfo::exists(transcoder.lastOutput));
        QCOMPARE(backend.statusText(), QString("Conversion to MP4 failed."));

        // Cancelling a running conversion frees the window at once.
        transcoder.mode = FakeTranscoder::Mode::Hang;
        backend.convertToMp4();
        QTRY_VERIFY_WITH_TIMEOUT(backend.converting() && backend.convertProgress() == 42, 8000);
        QVERIFY(backend.busy());
        backend.cancelConvert();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.converting() && !backend.busy(), 8000);
        QVERIFY(transcoder.cancelCalls >= 1);
        QVERIFY(!backend.convertOffered());
        QVERIFY(!QFileInfo::exists(transcoder.lastOutput));
        QTRY_COMPARE_WITH_TIMEOUT(backend.statusText(), QString("Ready: [TV] Samsung 7 Series (43)"), 8000);
    }

    void earlyStopOffersConvert() {
        FakeTv tv;
        tv.positionSeconds = 0;
        tv.durationSeconds = 0;
        QVERIFY(tv.start());
        QTemporaryDir dir;
        Backend backend(nullptr, static_cast<QObject *>(nullptr), dir.filePath("history.json"));
        // A long watchdog window: the replay countdown must not fire before
        // the offer can be read, and must not replay within this test.
        backend.setWatchdogForTest(3, 30000);
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?");
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        {
            QSignalSpy refreshed(&backend, &Backend::actionFinished);
            backend.refreshState();
            QTRY_VERIFY_WITH_TIMEOUT(refreshed.count() > 0, 8000);
        }
        backend.setMonitoring(false);
        QCOMPARE(tv.actions.count("SetAVTransportURI"), 1);

        // The TV accepts Play, then stops at the start: conversion offered,
        // while the watchdog countdown runs alongside it as before.
        tv.transportState = "STOPPED";
        backend.refreshState();
        QTRY_VERIFY_WITH_TIMEOUT(backend.convertOffered(), 8000);
        QVERIFY(backend.reconnecting());
        QTest::qWait(400);
        QCOMPARE(tv.actions.count("SetAVTransportURI"), 1);

        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.reconnecting(), 8000);
        QCOMPARE(tv.actions.count("SetAVTransportURI"), 1);
    }

    void mprisNamesAndMetadataAreUnderstood() {
        QVERIFY(DbusMprisWatcher::watchesService("org.mpris.MediaPlayer2.vlc"));
        QVERIFY(DbusMprisWatcher::watchesService("org.mpris.MediaPlayer2.mpv"));
        QVERIFY(DbusMprisWatcher::watchesService("org.mpris.MediaPlayer2.mpv-4242"));
        QVERIFY(DbusMprisWatcher::watchesService("org.mpris.MediaPlayer2.vlc-915"));
        QVERIFY(!DbusMprisWatcher::watchesService("org.mpris.MediaPlayer2.firefox"));
        QVERIFY(!DbusMprisWatcher::watchesService("org.mpris.MediaPlayer2.vlcsomething"));
        QVERIFY(!DbusMprisWatcher::watchesService("org.mpris.MediaPlayer2"));
        QVERIFY(!DbusMprisWatcher::watchesService("org.other.vlc"));

        const QVariantMap metadata{{"xesam:url", "http://127.0.0.1:11470/t/0?"},
                                   {"xesam:title", "An episode"}};
        QCOMPARE(DbusMprisWatcher::urlFromMetadata(metadata), QString("http://127.0.0.1:11470/t/0?"));
        QCOMPARE(DbusMprisWatcher::titleFromMetadata(metadata), QString("An episode"));
        QCOMPARE(DbusMprisWatcher::urlFromMetadata({{"xesam:url", "file:///home/x/movie.mkv"}}),
                 QString("file:///home/x/movie.mkv"));
        QCOMPARE(DbusMprisWatcher::urlFromMetadata({{"xesam:url", "about:blank"}}), QString());
        QCOMPARE(DbusMprisWatcher::urlFromMetadata({}), QString());
        QCOMPARE(DbusMprisWatcher::titleFromMetadata({}), QString());
    }

    void playerChangesFollowWithoutAClick() {
        FakeTv tv;
        QVERIFY(tv.start());
        FakeMprisWatcher watcher;
        Backend backend(nullptr, &watcher);
        backend.setDescriptionUrl(tv.descriptionUrl());
        QVERIFY(!backend.autoCast());

        watcher.play("http://127.0.0.1:11470/a/0?", "First episode");
        QCOMPARE(backend.sourceUrl(), QString("http://127.0.0.1:11470/a/0?"));
        QVERIFY(backend.streamDetected());
        QCOMPARE(backend.sourceLabel(), QString("First episode"));

        watcher.play("http://127.0.0.1:11470/b/0?");
        QCOMPARE(backend.sourceUrl(), QString("http://127.0.0.1:11470/b/0?"));
        QCOMPARE(backend.sourceLabel(), QString());

        // The same stream announced again casts nothing twice.
        watcher.play("http://127.0.0.1:11470/b/0?");
        QTest::qWait(300);
        QVERIFY(tv.actions.isEmpty());
        QVERIFY(!backend.playing());
    }

    void autoCastCastsEachNewStreamFromThePlayer() {
        FakeTv tv;
        QVERIFY(tv.start());
        FakeMprisWatcher watcher;
        Backend backend(nullptr, &watcher);
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setAutoCast(true);

        const QString first = "http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/first.mp4";
        const QString second = "http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/second.mp4";
        watcher.play(first);
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.count("Play") == 1, 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        QVERIFY(tv.lastSetBody.contains("first.mp4"));

        watcher.play(second);
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.count("Play") == 2, 8000);
        QVERIFY(tv.lastSetBody.contains("second.mp4"));
    }

    void autoCastWithoutATvOnlyFillsTheField() {
        QTemporaryDir dir;
        FakeMprisWatcher watcher;
        Backend backend(nullptr, &watcher, dir.filePath("history.json"));
        backend.setAutoCast(true);

        watcher.play("http://127.0.0.1:11470/a/0?");
        // The field follows the player, but with no TV there is nothing to
        // cast to: no playback, and none of cast()'s complaints either.
        QCOMPARE(backend.sourceUrl(), QString("http://127.0.0.1:11470/a/0?"));
        QVERIFY(backend.streamDetected());
        QVERIFY(!backend.playing());
        QVERIFY(!backend.busy());
        QCOMPARE(backend.statusText(), QString("Scan for a TV to begin."));
    }

    void detectReadsTheFollowedPlayerBeforeProc() {
        FakeMprisWatcher watcher;
        watcher.url = "http://127.0.0.1:11470/live/0?";
        watcher.title = "Live episode";
        Backend backend(nullptr, &watcher);

        backend.detectStream();
        QVERIFY(watcher.watching);
        QCOMPARE(backend.sourceUrl(), watcher.url);
        QCOMPARE(backend.sourceLabel(), QString("Live episode"));
        QVERIFY(backend.streamDetected());
    }

    void watchedLocalFileIsServedForTheTv() {
        QTemporaryDir dir;
        const QString movie = dir.filePath("movie.mp4");
        QVERIFY(write(movie, "fake-movie-bytes"));
        FakeMprisWatcher watcher;
        Backend backend(nullptr, &watcher);

        watcher.play("file://" + movie);
        QTRY_VERIFY(backend.sourceUrl().contains("/file"));
        QVERIFY(backend.streamDetected());
        QCOMPARE(backend.sourceLabel(), QString("movie.mp4"));
    }

    void realDbusPlayerSwitchesTheSource() {
        QDBusConnection bus = QDBusConnection::sessionBus();
        if (!bus.isConnected())
            QSKIP("no session bus; run under dbus-run-session");
        QObject player;
        auto *adaptor = new FakeMprisPlayerAdaptor(&player);
        adaptor->setMetadata({{"xesam:url", "http://127.0.0.1:11470/one/0?"}, {"xesam:title", "One"}});
        const QString service = "org.mpris.MediaPlayer2.vlc.beamtest";
        if (!bus.registerService(service))
            QSKIP("the fake player's name is taken on this bus");
        QVERIFY(bus.registerObject("/org/mpris/MediaPlayer2", &player,
                                   QDBusConnection::ExportAllProperties | QDBusConnection::ExportAllSlots
                                       | QDBusConnection::ExportAllSignals | QDBusConnection::ExportAdaptors));

        Backend backend;
        backend.startWatching();
        // Already playing when Beam opens: the initial read brings its stream.
        QTRY_COMPARE_WITH_TIMEOUT(backend.sourceUrl(), QString("http://127.0.0.1:11470/one/0?"), 5000);

        // Switching streams in the player announces the new Metadata.
        const QVariantMap changed{{"Metadata",
                                   QVariantMap{{"xesam:url", "http://127.0.0.1:11470/two/0?"}}}};
        QDBusMessage message = QDBusMessage::createSignal("/org/mpris/MediaPlayer2",
                                                          "org.freedesktop.DBus.Properties", "PropertiesChanged");
        message << QString("org.mpris.MediaPlayer2.Player") << changed << QStringList{};
        QVERIFY(bus.send(message));
        QTRY_COMPARE_WITH_TIMEOUT(backend.sourceUrl(), QString("http://127.0.0.1:11470/two/0?"), 5000);

        bus.unregisterObject("/org/mpris/MediaPlayer2");
        bus.unregisterService(service);
    }

    void historyRoundTripsAndPreselectsTv() {
        QTemporaryDir dir;
        const QString path = dir.filePath("history.json");
        FakeTv tv;
        QVERIFY(tv.start());
        const QString stream = "http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?";
        {
            Backend backend(nullptr, static_cast<QObject *>(nullptr), path);
            QVERIFY(!backend.tvFound());
            backend.setDescriptionUrl(tv.descriptionUrl());
            backend.setSourceUrl(stream);
            backend.cast();
            QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
            backend.stop();
            QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
            QCOMPARE(backend.knownTvs().size(), 1);
            QCOMPARE(backend.knownTvs().first().toMap().value("name").toString(),
                     QString("[TV] Samsung 7 Series (43)"));
            QCOMPARE(backend.recentSources().size(), 1);
            QCOMPARE(backend.recentSources().first().toMap().value("url").toString(), stream);
            QVERIFY(backend.recentSources().first().toMap().value("available").toBool());
        }
        // The atomic save leaves the history file itself and no temp files.
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files), QStringList{"history.json"});
        const QJsonObject saved = readCatalog(path);
        QCOMPARE(saved.value("tvs").toArray().size(), 1);
        QCOMPARE(saved.value("sources").toArray().size(), 1);
        {
            Backend reloaded(nullptr, static_cast<QObject *>(nullptr), path);
            QVERIFY(reloaded.tvFound());
            QCOMPARE(reloaded.tvName(), QString("[TV] Samsung 7 Series (43)"));
            QCOMPARE(reloaded.selectedTvIndex(), 0);
            QCOMPARE(reloaded.tvDescriptionUrl(), tv.descriptionUrl());
            QCOMPARE(reloaded.recentSources().size(), 1);
            QCOMPARE(reloaded.recentSources().first().toMap().value("url").toString(), stream);
        }
    }

    void unavailableTvAndSourceStayListed() {
        QTemporaryDir dir;
        const QString path = dir.filePath("history.json");
        QVERIFY(write(path, "{\"tvs\":[{\"name\":\"Gone TV\",\"model\":\"UN00\","
                            "\"descriptionUrl\":\"http://127.0.0.1:1/dmr\",\"mdnsHost\":\"\"}],"
                            "\"sources\":[{\"url\":\"/no/such/movie.mp4\",\"label\":\"movie.mp4\",\"kind\":\"file\"},"
                            "{\"url\":\"http://example.com/movie.mp4\",\"label\":\"movie.mp4\",\"kind\":\"url\"}]}"));
        Backend backend(nullptr, static_cast<QObject *>(nullptr), path);
        // The saved TV is preselected before any network check happens.
        QVERIFY(backend.tvFound());
        QCOMPARE(backend.tvName(), QString("Gone TV"));
        QCOMPARE(backend.knownTvs().size(), 1);
        QCOMPARE(backend.recentSources().size(), 2);
        QVERIFY(!backend.recentSources().at(0).toMap().value("available").toBool());
        QVERIFY(backend.recentSources().at(1).toMap().value("available").toBool());

        backend.selectKnownTv(0);
        QTRY_VERIFY_WITH_TIMEOUT(backend.selectedTvUnavailable(), 8000);
        QVERIFY(backend.knownTvs().first().toMap().value("unavailable").toBool());
        QCOMPARE(backend.knownTvs().size(), 1);
        QCOMPARE(backend.tvName(), QString("Gone TV"));
        QCOMPARE(backend.statusText(), QString("Gone TV is unavailable."));

        backend.castRecent(0);
        QCOMPARE(backend.statusText(), QString("That source is no longer available."));
        QCOMPARE(backend.recentSources().size(), 2);
    }

    void savedTvUpdatesWhenFoundAtNewAddress() {
        QTemporaryDir dir;
        const QString path = dir.filePath("history.json");
        QVERIFY(write(path, "{\"tvs\":[{\"name\":\"[TV] Samsung 7 Series (43)\",\"model\":\"UN43NU7100\","
                            "\"descriptionUrl\":\"http://127.0.0.1:1/dmr\",\"mdnsHost\":\"tidied-up.local\"}],"
                            "\"sources\":[]}"));
        FakeTv tv;
        QVERIFY(tv.start());
        {
            Backend backend(nullptr, static_cast<QObject *>(nullptr), path);
            QCOMPARE(backend.tvDescriptionUrl(), QString("http://127.0.0.1:1/dmr"));
            bool done = false;
            bool found = false;
            backend.fetchDescription(QUrl(tv.descriptionUrl()), [&](bool ok) {
                found = ok;
                done = true;
            });
            QTRY_VERIFY(done);
            QVERIFY(found);
            // Same TV at a new address: one entry, updated, not a duplicate.
            QCOMPARE(backend.knownTvs().size(), 1);
            QCOMPARE(backend.knownTvs().first().toMap().value("descriptionUrl").toString(), tv.descriptionUrl());
            QVERIFY(backend.knownTvs().first().toMap().value("available").toBool());
            QCOMPARE(backend.selectedTvIndex(), 0);
        }
        Backend reloaded(nullptr, static_cast<QObject *>(nullptr), path);
        QCOMPARE(reloaded.knownTvs().size(), 1);
        QCOMPARE(reloaded.tvDescriptionUrl(), tv.descriptionUrl());
    }

    void historyCapsDedupesAndClearsRecents() {
        QTemporaryDir dir;
        const QString path = dir.filePath("history.json");
        History history(path);
        for (int i = 0; i < 12; ++i)
            history.addSource({QString("http://example.com/%1.mp4").arg(i), QString("%1.mp4").arg(i), "url"});
        QCOMPARE(history.sources().size(), History::kLimit);
        QCOMPARE(history.sources().first().url, QString("http://example.com/11.mp4"));
        QCOMPARE(history.sources().last().url, QString("http://example.com/2.mp4"));

        history.addSource({"http://example.com/5.mp4", "5.mp4", "url"});
        QCOMPARE(history.sources().size(), History::kLimit);
        QCOMPARE(history.sources().first().url, QString("http://example.com/5.mp4"));
        int copies = 0;
        for (const History::RecentSource &source : history.sources())
            copies += source.url == "http://example.com/5.mp4";
        QCOMPARE(copies, 1);

        history.clearSources();
        QCOMPARE(history.sources().size(), 0);
        History reloaded(path);
        QCOMPARE(reloaded.sources().size(), 0);

        // A corrupt history file reads as empty instead of breaking startup.
        QVERIFY(write(path, "not json"));
        History corrupt(path);
        QVERIFY(corrupt.tvs().isEmpty());
        QVERIFY(corrupt.sources().isEmpty());
        QVERIFY(corrupt.positions().isEmpty());
    }

    void historyStoresPositionsPerUrl() {
        QTemporaryDir dir;
        const QString path = dir.filePath("history.json");
        const QString first = "http://example.com/first.mp4";
        const QString second = "http://example.com/second.mp4";
        {
            History history(path);
            history.savePosition({first, 754, 5400});
            history.savePosition({second, 10, 0});
            // The newest save for a URL replaces the older one.
            history.savePosition({first, 800, 5400});
            QCOMPARE(history.positions().size(), 2);
            QCOMPARE(history.positionFor(first).positionSeconds, 800);
            QCOMPARE(history.positionFor(first).durationSeconds, 5400);
            // The start and an empty URL are not progress worth saving.
            history.savePosition({first, 0, 5400});
            history.savePosition({"", 5, 5});
            QCOMPARE(history.positions().size(), 2);
            QCOMPARE(history.positionFor(first).positionSeconds, 800);

            history.clearPosition(first);
            QVERIFY(history.positionFor(first).url.isEmpty());
            QCOMPARE(history.positionFor(second).positionSeconds, 10);
        }
        // Round-trip through the file, like the TVs and sources beside it.
        {
            const History reloaded(path);
            QCOMPARE(reloaded.positions().size(), 1);
            QCOMPARE(reloaded.positionFor(second).positionSeconds, 10);
            QCOMPARE(reloaded.positionFor(second).durationSeconds, 0);
        }
        // Positions are capped like everything else the file remembers.
        {
            History history(path);
            for (int i = 0; i < History::kPositionLimit + 5; ++i)
                history.savePosition({QString("http://example.com/%1.mp4").arg(i), 60 + i, 5400});
            QCOMPARE(history.positions().size(), History::kPositionLimit);
            QVERIFY(history.positionFor("http://example.com/0.mp4").url.isEmpty());
            QCOMPARE(history.positions().first().positionSeconds, 60 + History::kPositionLimit + 4);
        }
        // Bad rows in a hand-edited file are skipped, good ones survive.
        QVERIFY(write(path, "{\"positions\":[{\"url\":\"\",\"positionSeconds\":5,\"durationSeconds\":9},"
                            "{\"url\":\"http://example.com/a.mp4\",\"positionSeconds\":0,\"durationSeconds\":9},"
                            "{\"url\":\"http://example.com/b.mp4\",\"positionSeconds\":30,\"durationSeconds\":-4}]}"));
        const History salvaged(path);
        QCOMPARE(salvaged.positions().size(), 1);
        QCOMPARE(salvaged.positionFor("http://example.com/b.mp4").positionSeconds, 30);
        QCOMPARE(salvaged.positionFor("http://example.com/b.mp4").durationSeconds, 0);
    }

    void mdnsHostComesFromNameOrUrl() {
        QCOMPARE(History::mdnsHostFor("[TV] Samsung 7 Series (43)", "http://192.168.1.11:9197/dmr"),
                 QString("tv-samsung-7-series-43.local"));
        QCOMPARE(History::mdnsHostFor("Whatever", "http://samsungtv.local:9197/dmr"),
                 QString("samsungtv.local"));
        QCOMPARE(History::mdnsHostFor("", "http://192.168.1.11:9197/dmr"), QString());

        // A hostname-derived mDNS hint survives the TV moving to an IP URL.
        QTemporaryDir dir;
        History history(dir.filePath("history.json"));
        history.upsertTv({"TV One", "M1", "http://tvone.local:9197/dmr", "tvone.local"});
        history.upsertTv({"TV One", "M1", "http://192.168.1.20:9197/dmr",
                          History::mdnsHostFor("TV One", "http://192.168.1.20:9197/dmr")});
        QCOMPARE(history.tvs().size(), 1);
        QCOMPARE(history.tvs().first().descriptionUrl, QString("http://192.168.1.20:9197/dmr"));
        QCOMPARE(history.tvs().first().mdnsHost, QString("tvone.local"));
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        // The fake Hyprland lives outside the theme directory, whose changes
        // the Theme also follows.
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        // Once on start, and once more when the event socket connects.
        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        // Events arrive in pieces; only a whole configreloaded line counts.
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    void screenPipelineIsLowLatencyH264Ts() {
        const QString pipeline = GstScreenEncoder::gstArgs(42).join(' ');
        QVERIFY(pipeline.contains("pipewiresrc"));
        QVERIFY(pipeline.contains("path=42"));
        QVERIFY(pipeline.contains("x264enc"));
        QVERIFY(pipeline.contains("tune=zerolatency"));
        QVERIFY(pipeline.contains("key-int-max=30"));
        QVERIFY(pipeline.contains("mpegtsmux"));
        QVERIFY(pipeline.contains("fdsink"));
        QCOMPARE(Backend::mimeForUrl(QUrl("http://127.0.0.1:18081/live.ts")), QString("video/vnd.dlna.mpeg-tts"));
        QVERIFY(Backend::protocolInfoFor(QUrl("http://127.0.0.1:18081/live.ts")).contains("video/vnd.dlna.mpeg-tts"));
    }

    void portalStreamsYieldTheFirstNode() {
        QCOMPARE(PortalScreenCapturer::nodeIdFromStreams(QVariant::fromValue(ScreenStreams{{42, {}}, {7, {}}})),
                 42u);
        QCOMPARE(PortalScreenCapturer::nodeIdFromStreams(QVariant::fromValue(ScreenStreams{})), 0u);
        QCOMPARE(PortalScreenCapturer::nodeIdFromStreams(QVariant()), 0u);
    }

    void liveServerStreamsFedBytes() {
        LiveServer server;
        QVERIFY(server.start("127.0.0.1"));
        const QUrl url(server.url());
        QVERIFY(url.path() == "/live.ts");
        QVERIFY(url.port() > 0);

        // HEAD answers the TS type with DLNA features and no body, and
        // consumes nothing: the GET after it still gets the stream.
        {
            QTcpSocket head;
            QByteArray seen;
            connect(&head, &QTcpSocket::readyRead, [&] { seen += head.readAll(); });
            head.connectToHost(url.host(), quint16(url.port()));
            QVERIFY(head.waitForConnected(3000));
            head.write("HEAD /live.ts HTTP/1.1\r\nHost: x\r\n\r\n");
            QTRY_VERIFY_WITH_TIMEOUT(seen.contains("video/vnd.dlna.mpeg-tts"), 8000);
            QVERIFY(seen.contains("contentFeatures.dlna.org"));
        }

        QTcpSocket socket;
        QByteArray received;
        connect(&socket, &QTcpSocket::readyRead, [&] { received += socket.readAll(); });
        socket.connectToHost(url.host(), quint16(url.port()));
        QVERIFY(socket.waitForConnected(3000));
        socket.write("GET /live.ts HTTP/1.1\r\nHost: x\r\n\r\n");
        QTRY_VERIFY_WITH_TIMEOUT(received.contains("video/vnd.dlna.mpeg-tts"), 8000);
        QVERIFY(!received.contains("Content-Length"));
        server.feed("first-chunk");
        QTRY_VERIFY_WITH_TIMEOUT(received.contains("first-chunk"), 8000);
        server.feed("second-chunk");
        QTRY_VERIFY_WITH_TIMEOUT(received.contains("second-chunk"), 8000);
        server.stop();
        QTRY_VERIFY_WITH_TIMEOUT(socket.state() == QAbstractSocket::UnconnectedState, 8000);
    }

    void screenCastPlaysOnTvAndStopsCleanly() {
        QTemporaryDir dir;
        FakeTv tv;
        QVERIFY(tv.start());
        FakeMprisWatcher watcher;
        FakeScreenCapturer capturer;
        FakeScreenEncoder encoder;
        Backend backend(nullptr, &watcher, &capturer, &encoder, dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());

        backend.castScreen();
        QVERIFY(capturer.requested);
        QCOMPARE(encoder.nodeId, 42u);
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Play"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        QVERIFY(backend.screenCasting());
        QVERIFY(tv.lastSetBody.contains("/live.ts"));
        QVERIFY(tv.lastSetBody.contains("video/vnd.dlna.mpeg-tts"));
        // A live URL is never remembered as a recent source.
        QVERIFY(backend.recentSources().isEmpty());
        waitForCastRefreshToSettle(backend);

        // The TV downloads from the live server: connect as it would, and
        // what the encoder hands over is what arrives.
        static const QRegularExpression liveUrlPattern(R"(http://\S+/live\.ts)");
        const QUrl liveUrl(liveUrlPattern.match(tv.lastSetBody).captured());
        QVERIFY(liveUrl.isValid());
        QTcpSocket socket;
        QByteArray received;
        connect(&socket, &QTcpSocket::readyRead, [&] { received += socket.readAll(); });
        socket.connectToHost(liveUrl.host(), quint16(liveUrl.port()));
        QVERIFY(socket.waitForConnected(3000));
        socket.write("GET /live.ts HTTP/1.1\r\nHost: x\r\n\r\n");
        QTRY_VERIFY_WITH_TIMEOUT(received.contains("video/vnd.dlna.mpeg-tts"), 8000);
        encoder.emitBytes("screen-bytes");
        QTRY_VERIFY_WITH_TIMEOUT(received.contains("screen-bytes"), 8000);

        // Stop ends the TV playback and tears the capture down with it.
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
        QVERIFY(tv.actions.contains("Stop"));
        QVERIFY(encoder.stopped);
        QVERIFY(capturer.released);
        QVERIFY(!backend.screenCasting());
        QTRY_VERIFY_WITH_TIMEOUT(socket.state() == QAbstractSocket::UnconnectedState, 8000);
    }

    void screenCastReportsPortalFailure() {
        QTemporaryDir dir;
        FakeTv tv;
        QVERIFY(tv.start());
        FakeMprisWatcher watcher;
        FakeScreenCapturer capturer;
        capturer.mode = FakeScreenCapturer::Mode::Fail;
        FakeScreenEncoder encoder;
        Backend backend(nullptr, &watcher, &capturer, &encoder, dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());

        backend.castScreen();
        QTRY_VERIFY_WITH_TIMEOUT(backend.statusText() == "Screen capture is unavailable or failed.", 8000);
        QVERIFY(!backend.screenCasting());
        QVERIFY(!backend.busy());
        QCOMPARE(encoder.nodeId, 0u);
        QVERIFY(!tv.actions.contains("SetAVTransportURI"));
        QVERIFY(!tv.actions.contains("Play"));
    }

    void screenCastReportsCancel() {
        QTemporaryDir dir;
        FakeTv tv;
        QVERIFY(tv.start());
        FakeMprisWatcher watcher;
        FakeScreenCapturer capturer;
        capturer.mode = FakeScreenCapturer::Mode::Cancel;
        FakeScreenEncoder encoder;
        Backend backend(nullptr, &watcher, &capturer, &encoder, dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());

        backend.castScreen();
        QTRY_VERIFY_WITH_TIMEOUT(backend.statusText() == "Screen cast cancelled.", 8000);
        QVERIFY(!backend.screenCasting());
        QVERIFY(!backend.busy());
        QCOMPARE(encoder.nodeId, 0u);
        QVERIFY(!tv.actions.contains("Play"));
    }

    void screenCastReportsEncoderStartFailure() {
        QTemporaryDir dir;
        FakeTv tv;
        QVERIFY(tv.start());
        FakeMprisWatcher watcher;
        FakeScreenCapturer capturer;
        FakeScreenEncoder encoder;
        encoder.failOnStart = true;
        Backend backend(nullptr, &watcher, &capturer, &encoder, dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());

        backend.castScreen();
        QTRY_VERIFY_WITH_TIMEOUT(backend.statusText() == "Screen capture is unavailable or failed.", 8000);
        QVERIFY(!backend.screenCasting());
        QVERIFY(capturer.released);
        QVERIFY(!tv.actions.contains("SetAVTransportURI"));
        QVERIFY(!tv.actions.contains("Play"));
    }

    void screenCastReportsEncoderFailureMidCast() {
        QTemporaryDir dir;
        FakeTv tv;
        QVERIFY(tv.start());
        FakeMprisWatcher watcher;
        FakeScreenCapturer capturer;
        FakeScreenEncoder encoder;
        Backend backend(nullptr, &watcher, &capturer, &encoder, dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());

        backend.castScreen();
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        waitForCastRefreshToSettle(backend);

        encoder.fail();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.screenCasting(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.statusText() == "Screen capture is unavailable or failed.", 8000);
        QVERIFY(capturer.released);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        // Before the first pick there is no ~/.config/omarchy to watch.
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        // An untranslated counted string falls back to English, with English rules.
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        // en.json is what translators work from: every text the sources
        // translate is in it, as itself or, when counted, as its English
        // plural forms, and nothing else is.
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        // A catalog may lack a string (it shows in English meanwhile), but what
        // it has translates something in en.json, with the same placeholders,
        // and a counted string has every form its language uses.
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            // Some languages reach a form only at a million ("many" in French).
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    // A form other than "other" may say its number in words.
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void windowLoadsAndAnswersTheKeyboard() {
        // A temp language and theme, so the test never depends on the desktop's.
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        FakeTv tv;
        QVERIFY(tv.start());
        Backend backend(nullptr, static_cast<QObject *>(nullptr), dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/token/0?");

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        // Space casts while nothing plays, then pauses, like the Cast button.
        auto *castButton = item(window->contentItem(), "castButton");
        QVERIFY(castButton);
        QTRY_VERIFY(castButton->property("enabled").toBool());
        // The caption reads on the accent: black on the fallback yellow.
        QCOMPARE(castButton->property("contentItem").value<QQuickItem *>()->property("color").value<QColor>(),
                 theme.accentForeground());
        // With a TV known and nothing casting, Cast screen… is offered too.
        auto *screenButton = item(window->contentItem(), "screenButton");
        QVERIFY(screenButton);
        QVERIFY(screenButton->property("enabled").toBool());
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.contains("Play"), 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        QTest::keyClick(window, Qt::Key_Space);
        QTRY_VERIFY_WITH_TIMEOUT(backend.paused(), 8000);

        // The progress bar shows the fake TV's position and duration, and
        // dragging is enabled because this TV accepted the probe seek.
        auto *positionSlider = item(window->contentItem(), "positionSlider");
        QVERIFY(positionSlider);
        QTRY_VERIFY(positionSlider->property("enabled").toBool());
        QTRY_COMPARE(positionSlider->property("value").toInt(), 754);
        auto *positionLabel = item(window->contentItem(), "positionLabel");
        auto *durationLabel = item(window->contentItem(), "durationLabel");
        QVERIFY(positionLabel && durationLabel);
        QTRY_COMPARE(positionLabel->property("text").toString(), QString("12:34"));
        QTRY_COMPARE(durationLabel->property("text").toString(), QString("1:30:00"));

        // Clicking the bar near 600 of 5400 seconds seeks there.
        const QPointF seekPoint = positionSlider->mapToScene(
            QPointF(positionSlider->width() * 600.0 / 5400.0, positionSlider->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, seekPoint.toPoint());
        QTRY_VERIFY_WITH_TIMEOUT(tv.positionSeconds > 400 && tv.positionSeconds < 700, 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.positionSeconds() > 400 && backend.positionSeconds() < 700, 8000);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.busy(), 8000);

        auto *volumeSlider = item(window->contentItem(), "volumeSlider");
        QVERIFY(volumeSlider);
        QTRY_VERIFY(volumeSlider->property("enabled").toBool());
        QTRY_COMPARE(volumeSlider->property("value").toInt(), 42);
        const QPointF volumePoint = volumeSlider->mapToScene(
            QPointF(volumeSlider->width() * 0.17, volumeSlider->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, volumePoint.toPoint());
        QTRY_VERIFY_WITH_TIMEOUT(tv.volume >= 8 && tv.volume <= 28, 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.volume() == tv.volume, 8000);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.busy(), 8000);

        auto *muteButton = item(window->contentItem(), "muteButton");
        QVERIFY(muteButton);
        const QPointF muteCenter =
            muteButton->mapToScene(QPointF(muteButton->width() / 2, muteButton->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, muteCenter.toPoint());
        QTRY_VERIFY_WITH_TIMEOUT(tv.muted && backend.muted(), 8000);
        QTRY_COMPARE(muteButton->property("text").toString(), QString("Unmute"));
        QTest::keyClick(window, Qt::Key_M);
        QTRY_VERIFY_WITH_TIMEOUT(!tv.muted && !backend.muted(), 8000);

        auto *stopButton = item(window->contentItem(), "stopButton");
        QVERIFY(stopButton);
        const QPointF stopCenter = stopButton->mapToScene(QPointF(stopButton->width() / 2, stopButton->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, stopCenter.toPoint());
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);

        // Auto-cast starts off; A and the checkbox both flip it, live.
        auto *autoCastToggle = item(window->contentItem(), "autoCastToggle");
        QVERIFY(autoCastToggle);
        QVERIFY(!autoCastToggle->property("checked").toBool());
        QVERIFY(!backend.autoCast());
        QTest::keyClick(window, Qt::Key_A);
        QVERIFY(backend.autoCast());
        QTRY_VERIFY(autoCastToggle->property("checked").toBool());
        const QPointF toggleCenter =
            autoCastToggle->mapToScene(QPointF(autoCastToggle->width() / 2, autoCastToggle->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, toggleCenter.toPoint());
        QVERIFY(!backend.autoCast());
        // The cast was remembered: the saved TV is in the selector, and the
        // recent entry recasts with one click on its Cast button.
        QTRY_VERIFY_WITH_TIMEOUT(backend.recentSources().size() == 1, 8000);
        auto *tvCombo = item(window->contentItem(), "tvCombo");
        QVERIFY(tvCombo);
        QCOMPARE(tvCombo->property("count").toInt(), 1);
        QCOMPARE(tvCombo->property("currentIndex").toInt(), 0);
        auto *tvSelectBox = item(window->contentItem(), "tvSelectBox");
        QVERIFY(tvSelectBox);
        QVERIFY(tvSelectBox->property("checked").toBool());
        auto *recentCastButton = item(window->contentItem(), "recentCastButton");
        QVERIFY(recentCastButton);
        const int plays = tv.actions.count("Play");
        const QPointF recentCenter = recentCastButton->mapToScene(
            QPointF(recentCastButton->width() / 2, recentCastButton->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, recentCenter.toPoint());
        QTRY_VERIFY_WITH_TIMEOUT(tv.actions.count("Play") > plays, 8000);
        QTRY_VERIFY_WITH_TIMEOUT(backend.playing(), 8000);
        backend.stop();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.playing() && !backend.paused(), 8000);

        // Clear empties the recents without touching the saved TV.
        auto *clearButton = item(window->contentItem(), "clearRecentsButton");
        QVERIFY(clearButton);
        const QPointF clearCenter = clearButton->mapToScene(QPointF(clearButton->width() / 2, clearButton->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, clearCenter.toPoint());
        QTRY_VERIFY(backend.recentSources().isEmpty());
        QCOMPARE(backend.knownTvs().size(), 1);

        auto *help = window->findChild<QObject *>("help");
        QTest::keyClick(window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        // A Material popup animates out: `opened` drops at once, `visible` after.
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void windowOffersConvertAndCancelConversion() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        FakeTv tv;
        tv.setRejectionsRemaining = 1;
        QVERIFY(tv.start());
        FakeTranscoder transcoder;
        transcoder.mode = FakeTranscoder::Mode::Hang;
        Backend backend(nullptr, nullptr, &transcoder, dir.filePath("history.json"));
        backend.setDescriptionUrl(tv.descriptionUrl());
        backend.setSourceUrl("http://127.0.0.1:" + QString::number(tv.server.serverPort()) + "/movie.mkv");

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));

        // The rejection offers Convert to MP4 in the window itself.
        backend.cast();
        QTRY_VERIFY_WITH_TIMEOUT(backend.convertOffered(), 8000);
        auto *convertButton = item(window->contentItem(), "convertButton");
        QVERIFY(convertButton);
        QTRY_VERIFY(convertButton->property("visible").toBool());
        QTRY_VERIFY(convertButton->property("enabled").toBool());
        QCOMPARE(convertButton->property("text").toString(), QString("Convert to MP4"));

        // Clicking it starts the conversion: progress shows, Cancel waits.
        const QPointF convertCenter =
            convertButton->mapToScene(QPointF(convertButton->width() / 2, convertButton->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, convertCenter.toPoint());
        QTRY_VERIFY_WITH_TIMEOUT(backend.converting(), 8000);
        auto *progress = item(window->contentItem(), "convertProgress");
        QVERIFY(progress);
        QTRY_VERIFY(progress->property("visible").toBool());
        QTRY_COMPARE(progress->property("value").toInt(), 42);
        auto *cancelButton = item(window->contentItem(), "cancelConvertButton");
        QVERIFY(cancelButton);
        QTRY_VERIFY(cancelButton->property("visible").toBool());

        // Cancel frees the window: nothing converting, nothing busy.
        const QPointF cancelCenter =
            cancelButton->mapToScene(QPointF(cancelButton->width() / 2, cancelButton->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, cancelCenter.toPoint());
        QTRY_VERIFY_WITH_TIMEOUT(!backend.converting() && !backend.busy(), 8000);
        QTRY_VERIFY(!convertButton->property("visible").toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    void windowShowsQueueAndEditsIt() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        const QString playlist = dir.filePath("list.m3u");
        QVERIFY(write(playlist, "#EXTM3U\n#EXTINF:-1,Alpha\nhttp://example.com/a.mp4\n"
                                "#EXTINF:-1,Beta\nhttp://example.com/b.mp4\n"
                                "#EXTINF:-1,Gamma\nhttp://example.com/c.mp4\n"));
        FakeMprisWatcher watcher;
        Backend backend(nullptr, &watcher, dir.filePath("history.json"));
        watcher.play("file://" + playlist);
        QCOMPARE(backend.queue().size(), 3);

        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        // The detected playlist shows as the queue, three items in it.
        auto *queueList = item(window->contentItem(), "queueList");
        QVERIFY(queueList);
        QTRY_VERIFY(queueList->property("visible").toBool());
        QTRY_COMPARE(queueList->property("count").toInt(), 3);

        // The first row's Up is disabled (nothing above it); its Remove
        // works while stopped and drops the row.
        auto *upButton = item(window->contentItem(), "queueUpButton");
        QVERIFY(upButton);
        QTRY_VERIFY(!upButton->property("enabled").toBool());
        auto *removeButton = item(window->contentItem(), "queueRemoveButton");
        QVERIFY(removeButton);
        QTRY_VERIFY(removeButton->property("enabled").toBool());
        const QPointF removeCenter =
            removeButton->mapToScene(QPointF(removeButton->width() / 2, removeButton->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, removeCenter.toPoint());
        QTRY_COMPARE(queueList->property("count").toInt(), 2);
        QCOMPARE(backend.queue().size(), 2);
        QCOMPARE(backend.queue().at(0).toMap().value("label").toString(), QString("Beta"));

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }
};

QTEST_MAIN(BeamTests)
#include "beam_tests.moc"
