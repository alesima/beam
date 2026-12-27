#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <functional>

class FilePicker;
class FileServer;
class QNetworkAccessManager;
class QNetworkReply;
class QUdpSocket;
class QTimer;

// Beam's one job: find a DLNA media renderer (the Samsung TV) on the local
// network and play media on it — a stream URL detected from VLC/mpv (a
// Stremio localhost URL, any other HTTP stream, or a local file, which Beam
// serves itself), a pasted direct link, a local file, or a web page resolved
// to a direct stream with yt-dlp. Localhost URLs are rewritten to this
// machine's LAN address so the TV can reach them.
class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool scanning READ scanning NOTIFY scanningChanged)
    Q_PROPERTY(bool tvFound READ tvFound NOTIFY tvChanged)
    Q_PROPERTY(QString tvName READ tvName NOTIFY tvChanged)
    Q_PROPERTY(QString tvModel READ tvModel NOTIFY tvChanged)
    Q_PROPERTY(QString sourceUrl READ sourceUrl WRITE setSourceUrl NOTIFY sourceUrlChanged)
    Q_PROPERTY(QString sourceLabel READ sourceLabel NOTIFY sourceChanged)
    Q_PROPERTY(bool streamDetected READ streamDetected NOTIFY sourceChanged)
    Q_PROPERTY(QString statusText READ statusText NOTIFY statusChanged)
    Q_PROPERTY(bool playing READ playing NOTIFY playbackChanged)
    Q_PROPERTY(bool paused READ paused NOTIFY playbackChanged)
    Q_PROPERTY(bool reconnecting READ reconnecting NOTIFY reconnectingChanged)

public:
    explicit Backend(FilePicker *picker = nullptr, QObject *parent = nullptr);

    // Called by main() for the GUI only; tests and the CLI drive the actions
    // directly, so constructing a Backend never touches the network.
    void start();
    void retranslate() { refreshStatus(); }

    bool busy() const { return m_busy; }
    bool scanning() const { return m_scanning; }
    bool tvFound() const { return m_tvFound; }
    QString tvName() const { return m_tvName; }
    QString tvModel() const { return m_tvModel; }
    QString sourceUrl() const { return m_sourceUrl; }
    void setSourceUrl(const QString &url);
    QString sourceLabel() const { return m_sourceLabel; }
    bool streamDetected() const { return m_streamDetected; }
    QString detectedSource() const { return m_detectedSource; }
    bool servingFile() const;
    QString statusText() const { return m_statusText; }
    bool playing() const { return m_playing; }
    bool paused() const { return m_paused; }
    bool reconnecting() const { return m_reconnecting; }

    // Test seam: shrink the watchdog's retry window so a test need not wait
    // out production backoff (3 tries, 3 s doubling) against the fake TV.
    void setWatchdogForTest(int maxAttempts, int baseDelayMs);

    // Test and CLI seam: point at a known renderer description URL instead of
    // scanning. The name and model still come from the description itself
    // when available; until then the TV counts as found under a plain name.
    void setDescriptionUrl(const QString &url);
    void setSourceLabel(const QString &label);
    void fetchDescription(const QUrl &url, const std::function<void(bool)> &done);

    Q_INVOKABLE void scan();
    Q_INVOKABLE void detectStream();
    Q_INVOKABLE void castFile();
    Q_INVOKABLE void cast();
    Q_INVOKABLE void pauseToggle();
    Q_INVOKABLE void stop();
    Q_INVOKABLE void setMonitoring(bool active);
    Q_INVOKABLE void refreshState();

    // Pure helpers, tested without any device.
    static QString mimeForUrl(const QUrl &url);
    static QString protocolInfoFor(const QUrl &url, const QString &mimeOverride = {},
                                   const QString &features = "*");
    static QString didlMetadata(const QString &title, const QUrl &url);
    static QString didlMetadata(const QString &title, const QUrl &url, const QString &mimeOverride,
                                const QString &features);
    static QByteArray soapEnvelope(const QString &action, const QString &inner);
    static QString setUriInner(const QUrl &url, const QString &metadata);
    static QString rewriteLocalhost(const QUrl &url, const QString &lanIp);
    static QString streamUrlFromArgs(const QStringList &args);
    static QString mediaKindForPath(const QString &path);
    static QString localMediaFromArgs(const QStringList &args);
    static QStringList ytDlpArgs(const QString &url);
    static QString detectStreamInProc(const QString &root);
    static bool parseDescription(const QByteArray &xml, QString *name, QString *model, QString *control);
    static QString transportStateFromXml(const QByteArray &xml);
    static int upnpErrorCode(const QByteArray &xml);
    static QString lanIpv4();

signals:
    void busyChanged();
    void scanningChanged();
    void tvChanged();
    void sourceUrlChanged();
    void sourceChanged();
    void statusChanged();
    void playbackChanged();
    void reconnectingChanged();
    void scanFinished();
    void castFinished(bool ok);
    void actionFinished(bool ok);

private:
    enum class State { Idle, Scanning, Ready, Working, Playing, Paused, Stopped, Reconnecting, Error };

    using ReplyCallback = std::function<void(bool, const QByteArray &, int)>;
    void setBusy(bool busy);
    void setState(State state, int errorCode = 0);
    void refreshStatus();
    void soapCall(const QString &action, const QString &inner, ReplyCallback callback);
    void httpGet(const QUrl &url, ReplyCallback callback);
    void finishScan(bool found);
    void probeHosts();
    void probeMime(const QUrl &url, const std::function<void(const QString &, const QString &)> &done);
    bool serveFile(const QString &path);
    void resolveWebPage(const QUrl &pageUrl);
    void startCast();
    void playTransport(int retriesLeft);
    void stopTransport(int retriesLeft);
    void updatePollTimer();
    void setReconnecting(bool reconnecting);
    void scheduleReconnect();
    void startReconnectAttempt();
    void reconnectFailed();

    QNetworkAccessManager *m_net = nullptr;
    QUdpSocket *m_ssdp = nullptr;
    QTimer *m_ssdpTimer = nullptr;
    QTimer *m_poll = nullptr;
    QTimer *m_watchdogTimer = nullptr;
    QList<QNetworkReply *> m_scanReplies;
    QStringList m_scanQueue;
    int m_scanInFlight = 0;
    bool m_scanIsSsdpPhase = false;

    FilePicker *m_picker = nullptr;
    FileServer *m_server = nullptr;
    QString m_detectedSource;
    QString m_resolveAttemptedUrl;
    bool m_busy = false;
    bool m_scanning = false;
    bool m_monitoring = true;
    bool m_tvFound = false;
    QString m_tvName;
    QString m_tvModel;
    QString m_descriptionUrl;
    QString m_controlUrl;
    QString m_sourceUrl;
    QString m_sourceLabel;
    bool m_streamDetected = false;
    bool m_playing = false;
    bool m_paused = false;
    // Session watchdog: a cast the user started and did not stop. While it
    // holds, an unexpected STOPPED (or failing state poll) replays the same
    // stream a bounded number of times; a manual stop clears it for good.
    bool m_sessionActive = false;
    bool m_manualStop = false;
    bool m_reconnecting = false;
    bool m_replayInProgress = false;
    int m_watchdogAttempts = 0;
    int m_watchdogMaxAttempts = 3;
    int m_watchdogBaseDelayMs = 3000;
    int m_watchdogRemainingMs = 0;
    int m_retrySecondsLeft = 0;
    State m_state = State::Idle;
    int m_errorCode = 0;
    QString m_statusText;
};
