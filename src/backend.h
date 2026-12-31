#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariantList>
#include <functional>

#include "history.h"

class FilePicker;
class FileServer;
class LiveServer;
class MprisWatcher;
class Transcoder;
class QNetworkAccessManager;
class ScreenCapturer;
class ScreenEncoder;
class QNetworkReply;
class QUdpSocket;
class QTimer;

// Beam's one job: find a DLNA media renderer (the Samsung TV) on the local
// network and play media on it — a stream URL detected from VLC/mpv (a
// Stremio localhost URL, any other HTTP stream, or a local file, which Beam
// serves itself), a pasted direct link, a local file, a web page resolved
// to a direct stream with yt-dlp, or the screen itself, captured through
// the screencast portal and served live as MPEG-TS. The player is followed over MPRIS, so a
// new stream there replaces the source here without a click (the /proc scan
// stays as the manual fallback), and optionally goes straight to the TV.
// Localhost URLs are rewritten to this machine's LAN address so the TV can
// reach them. A .m3u/.m3u8 source (typed, picked, or detected from a player
// handed a playlist file) becomes the queue the window shows: items cast
// one after another, advancing on the transport poll when the TV reports
// the current item ended.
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
    Q_PROPERTY(int volume READ volume NOTIFY volumeChanged)
    Q_PROPERTY(bool muted READ muted NOTIFY mutedChanged)
    Q_PROPERTY(bool volumeAvailable READ volumeAvailable NOTIFY volumeAvailableChanged)
    Q_PROPERTY(int positionSeconds READ positionSeconds NOTIFY positionChanged)
    Q_PROPERTY(int durationSeconds READ durationSeconds NOTIFY positionChanged)
    Q_PROPERTY(bool seekSupported READ seekSupported NOTIFY seekSupportedChanged)
    Q_PROPERTY(bool autoCast READ autoCast WRITE setAutoCast NOTIFY autoCastChanged)
    Q_PROPERTY(QVariantList knownTvs READ knownTvs NOTIFY historyChanged)
    Q_PROPERTY(QVariantList discoveredTvs READ discoveredTvs NOTIFY discoveredTvsChanged)
    Q_PROPERTY(QVariantList recentSources READ recentSources NOTIFY historyChanged)
    Q_PROPERTY(int selectedTvIndex READ selectedTvIndex NOTIFY historyChanged)
    Q_PROPERTY(bool selectedTvUnavailable READ selectedTvUnavailable NOTIFY historyChanged)
    Q_PROPERTY(bool screenCasting READ screenCasting NOTIFY screenCastingChanged)
    Q_PROPERTY(QVariantList queue READ queue NOTIFY queueChanged)
    Q_PROPERTY(int queueIndex READ queueIndex NOTIFY queueChanged)
    Q_PROPERTY(bool convertOffered READ convertOffered NOTIFY convertOfferedChanged)
    Q_PROPERTY(bool converting READ converting NOTIFY convertingChanged)
    Q_PROPERTY(int convertProgress READ convertProgress NOTIFY convertProgressChanged)

public:
    // The history path defaults to the app data location; tests pass a temp
    // file so they never read or write the user's real history. The watcher
    // is the MPRIS follower the player streams arrive through; without one,
    // Beam follows VLC/mpv over D-Bus itself. The transcoder converts a
    // rejected stream to MP4; without one, Beam converts with ffmpeg itself.
    // Tests inject fakes for both.
    explicit Backend(FilePicker *picker = nullptr, QObject *parent = nullptr, const QString &historyPath = {});
    Backend(FilePicker *picker, MprisWatcher *watcher, QObject *parent = nullptr);
    Backend(FilePicker *picker, MprisWatcher *watcher, const QString &historyPath);
    // The screen seams, beside the file picker's and the watcher's: who asks
    // for a screen through the portal, and who encodes it. Without them Beam
    // uses the portal and GStreamer itself; tests inject fakes for both. The
    // transcoder converts a rejected stream to MP4; without one, Beam
    // converts with ffmpeg itself. Tests inject fakes for both seams.
    Backend(FilePicker *picker, MprisWatcher *watcher, ScreenCapturer *capturer, ScreenEncoder *encoder,
            const QString &historyPath);
    Backend(FilePicker *picker, MprisWatcher *watcher, Transcoder *transcoder, const QString &historyPath = {});
    ~Backend() override;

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
    // A screen cast is on its way or on the TV: the capture, the encoder and
    // the live server that feed it are all running until the cast stops.
    bool screenCasting() const { return m_screenCasting; }
    QString statusText() const { return m_statusText; }
    bool playing() const { return m_playing; }
    bool paused() const { return m_paused; }
    bool reconnecting() const { return m_reconnecting; }

    // Test seam: shrink the watchdog's retry window so a test need not wait
    // out production backoff (3 tries, 3 s doubling) against the fake TV.
    void setWatchdogForTest(int maxAttempts, int baseDelayMs);
    int volume() const { return m_volume; }
    bool muted() const { return m_muted; }
    // True once the renderer's RenderingControl has answered at least once;
    // a TV with no such service keeps the volume controls disabled.
    bool volumeAvailable() const { return m_volumeAvailable; }
    int positionSeconds() const { return m_positionSeconds; }
    int durationSeconds() const { return m_durationSeconds; }
    // True only after the renderer accepted a Seek (the probe seek to the
    // current position counts), so a TV that refuses Seek — the Samsung
    // UN43NU7100 does — shows the position but never offers dragging.
    bool seekSupported() const { return m_seekState == SeekState::Supported; }
    // Cast each new stream the player switches to, without being asked.
    // Off by default: following the player only fills the field.
    bool autoCast() const { return m_autoCast; }
    void setAutoCast(bool on);
    QString tvDescriptionUrl() const { return m_descriptionUrl; }
    QVariantList knownTvs() const;
    QVariantList discoveredTvs() const;
    QVariantList recentSources() const;
    int selectedTvIndex() const;
    bool selectedTvUnavailable() const;
    // A Set/Play failure the TV answers for an undecodable format (714/716),
    // or a stop right after Play, offers a one-click conversion of the
    // current source instead of leaving only the failure on screen.
    bool convertOffered() const { return m_convertOffered; }
    bool converting() const { return m_converting; }
    // Percent converted, 0 to 100; -1 while the fraction is unknown.
    int convertProgress() const { return m_convertProgress; }
    // The playback queue: the items of the last playlist adopted as the
    // source, in play order, each a map with url, label, kind and current.
    // Empty when the source is a single stream or file.
    QVariantList queue() const;
    // Index of the queue item cast now (or last cast), -1 with no queue.
    int queueIndex() const { return m_queueIndex; }
    bool hasQueue() const { return !m_queue.isEmpty(); }

    // Test and CLI seam: point at a known renderer description URL instead of
    // scanning. The name and model still come from the description itself
    // when available; until then the TV counts as found under a plain name.
    void setDescriptionUrl(const QString &url);
    void setSourceLabel(const QString &label);
    void fetchDescription(const QUrl &url, const std::function<void(bool)> &done);
    // Starts following VLC/mpv over MPRIS. Idempotent; start() and
    // detectStream() call it, so the GUI needs nothing more.
    void startWatching();

    Q_INVOKABLE void scan();
    Q_INVOKABLE void detectStream();
    Q_INVOKABLE void castFile();
    Q_INVOKABLE void castScreen();
    Q_INVOKABLE void cast();
    Q_INVOKABLE void pauseToggle();
    Q_INVOKABLE void stop();
    Q_INVOKABLE void setVolume(int volume);
    Q_INVOKABLE void setMuted(bool muted);
    Q_INVOKABLE void toggleMute() { setMuted(!m_muted); }
    Q_INVOKABLE void seekTo(int seconds);
    Q_INVOKABLE void setMonitoring(bool active);
    Q_INVOKABLE void refreshState();
    Q_INVOKABLE void selectKnownTv(int index);
    Q_INVOKABLE void addTv(const QString &descriptionUrl);
    Q_INVOKABLE void setTvSelected(int index, bool selected);
    Q_INVOKABLE void castRecent(int index);
    Q_INVOKABLE void clearRecents();
    // Converts the source whose cast the TV rejected to H.264/AAC MP4,
    // serves it from Beam's own file server and casts that instead.
    // Opt-in only: nothing converts until this is pressed.
    Q_INVOKABLE void convertToMp4();
    // Cancels a running conversion and drops its partial output.
    Q_INVOKABLE void cancelConvert();
    // Queue editing, from the window's queue list. Removing the item that
    // is playing or paused is refused while it plays (it stays until the
    // user stops or pauses past it); every other removal and reorder is
    // allowed at any time and keeps the current item current.
    Q_INVOKABLE void removeFromQueue(int index);
    Q_INVOKABLE void moveQueueItem(int from, int to);
    // Casts a queue item now, making it the current one.
    Q_INVOKABLE void playQueueItem(int index);

    // Pure helpers, tested without any device.
    static QString mimeForUrl(const QUrl &url);
    static QString protocolInfoFor(const QUrl &url, const QString &mimeOverride = {},
                                   const QString &features = "*");
    static QString didlMetadata(const QString &title, const QUrl &url);
    // subtitleUrl, when set, is the one external .srt offered with the item:
    // a second text/srt res for generic renderers plus Samsung's
    // sec:CaptionInfoEx, whose header twin the file server answers.
    static QString didlMetadata(const QString &title, const QUrl &url, const QString &mimeOverride,
                                const QString &features, const QString &subtitleUrl = {});
    static QByteArray soapEnvelope(const QString &action, const QString &inner,
                                   const QString &service = QStringLiteral("AVTransport"));
    static QString setUriInner(const QUrl &url, const QString &metadata);
    static QString rewriteLocalhost(const QUrl &url, const QString &lanIp);
    static QString streamUrlFromArgs(const QStringList &args);
    static QString mediaKindForPath(const QString &path);
    // The .srt companion of a local media file, if there is one: the exact
    // `<name>.srt` first, then the first `<name>.<lang>.srt` in name order
    // (DLNA metadata carries the one caption a Samsung set will fetch).
    // Empty when the media file is gone or no companion sits beside it.
    static QString subtitlePathFor(const QString &mediaPath);
    static QString localMediaFromArgs(const QStringList &args);
    static QStringList ytDlpArgs(const QString &url);
    static QString detectStreamInProc(const QString &root);
    static bool parseDescription(const QByteArray &xml, QString *name, QString *model, QString *control,
                                 QString *renderingControl = nullptr);
    static QString transportStateFromXml(const QByteArray &xml);
    static int hmsToSeconds(const QString &text);
    static QString secondsToHms(int seconds);
    static bool positionInfoFromXml(const QByteArray &xml, int *relSeconds, int *durationSeconds);
    static int volumeFromXml(const QByteArray &xml);
    static int muteFromXml(const QByteArray &xml);
    static int upnpErrorCode(const QByteArray &xml);
    static QString lanIpv4();
    // The fallback decision, pure: a Set/Play failure with one of these
    // codes is the TV rejecting the stream's format (714 illegal MIME type,
    // 716 resource not found on Samsung sets), which a conversion may fix.
    // Other errors (701 transitioning, transport problems) are not offers.
    static bool isCodecRejection(int upnpErrorCode);
    // A stop this soon after Play, having gotten nowhere in the stream, is
    // the other codec rejection: the TV accepted the URI, tried to decode,
    // and quit. A stop after real playback is the watchdog's business.
    static bool stoppedRightAfterPlay(qint64 elapsedMs, int positionSeconds);
    // Parses .m3u/.m3u8 content into queue items. `base` resolves relative
    // entries: a playlist URL for a remote playlist, the playlist file's
    // directory for a local one. #EXTINF titles name their entry; a local
    // entry pointing at another playlist file is skipped (it is not a
    // playable item).
    static QList<History::RecentSource> parsePlaylist(const QByteArray &content, const QString &base);
    static QList<History::RecentSource> playlistItemsFromFile(const QString &path);
    // True for a .m3u/.m3u8 source: a local path, a file:// URL, or an
    // http(s) URL whose path ends in one of those suffixes.
    static bool isPlaylistSource(const QString &source);
    // The end-of-item decision, pure: a stop is the item finishing (rather
    // than a drop mid-item or a format the TV cannot decode) when the
    // position reached the reported duration, or, with no usable duration,
    // when playback ran past the early-stop window.
    static bool playlistItemEnded(int positionSeconds, int durationSeconds, qint64 elapsedMs);

    // What a fresh cast does with the position saved for its source, given
    // where the TV now reports being: seek there, leave it (the TV already
    // resumed on its own), or drop it as stale — the source changed under
    // the same URL (a different duration), or the saved spot is at or past
    // the end as now reported.
    enum class ResumeAction { Seek, AlreadyThere, Discard };
    static ResumeAction resumeAction(int savedSeconds, int savedDurationSeconds, int currentSeconds,
                                     int currentDurationSeconds);

signals:
    void busyChanged();
    void scanningChanged();
    void tvChanged();
    void sourceUrlChanged();
    void sourceChanged();
    void statusChanged();
    void playbackChanged();
    void reconnectingChanged();
    void volumeChanged();
    void mutedChanged();
    void volumeAvailableChanged();
    void positionChanged();
    void seekSupportedChanged();
    void historyChanged();
    void discoveredTvsChanged();
    void screenCastingChanged();
    void scanFinished(bool found);
    void castFinished(bool ok);
    void queueChanged();
    void convertOfferedChanged();
    void convertingChanged();
    void convertProgressChanged();
    void convertFinished(bool ok);
    void actionFinished(bool ok);
    void autoCastChanged();

private:
    enum class State {
        Idle,
        Scanning,
        Ready,
        Working,
        SelectingScreen,
        Playing,
        Paused,
        Stopped,
        Reconnecting,
        Converting,
        Error
    };
    // Seek support is learned, not assumed: unknown until a probe seek to the
    // current position (or a user seek) settles it for this playback.
    enum class SeekState { Unknown, Probing, Supported, Unsupported };

    using ReplyCallback = std::function<void(bool, const QByteArray &, int)>;
    Backend(FilePicker *picker, MprisWatcher *watcher, ScreenCapturer *capturer, ScreenEncoder *encoder,
            Transcoder *transcoder, QObject *parent, const QString &historyPath);
    void setBusy(bool busy);
    void setState(State state, int errorCode = 0);
    void refreshStatus();
    void soapCall(const QString &action, const QString &inner, ReplyCallback callback, int timeoutMs = 30000);
    void soapCall(const QString &service, const QString &controlUrl, const QString &action, const QString &inner,
                  ReplyCallback callback, int timeoutMs = 30000);
    void applyVolume(int volume, bool available);
    void setVolumeAvailable(bool available);
    void applyMuted(bool muted);
    void applyPosition(int relSeconds, int durationSeconds);
    // The URL or file path a position poll saves progress under: the source
    // as asked for at cast time, so served and resolved casts still resume.
    QString playbackPositionKey() const;
    void persistPosition();
    void armResume(const QString &key);
    void clearResumePending();
    void probeSeekIfNeeded(const std::function<void()> &done);
    void setSeekState(SeekState seekState);
    void resetSeekProbe();
    void resetPlaybackDetails();
    void fetchPositionInfo(const std::function<void()> &done);
    void fetchVolumeState(const std::function<void()> &done);
    void seekInternal(int seconds, bool probe, const std::function<void(bool)> &done);
    void httpGet(const QUrl &url, ReplyCallback callback);
    void finishScan(bool found);
    void probeHosts();
    void probeMime(const QUrl &url, const std::function<void(const QString &, const QString &)> &done);
    bool serveFile(const QString &path);
    // The served companion's URL while the source on the TV is the file
    // being served and its .srt is still on disk; empty otherwise, so a
    // remote stream or a screen cast never offers a stale caption.
    QString servedSubtitleUrl() const;
    // Adopts a stream a player reported (over MPRIS, from the watcher's
    // current stream, or from the /proc fallback) as the source, serving it
    // first when it is a local file. Returns true when the source changed;
    // only a watcher-reported change may follow the auto-cast toggle.
    bool applyDetectedStream(const QString &source, const QString &title, bool allowAutoCast);
    void resolveWebPage(const QUrl &pageUrl);
    // The screen-cast seam, end to end: startLiveCast puts the encoder's
    // output on the live server and casts its URL once the encoder reports
    // started; teardownScreenCast stops encoder, server and portal session
    // without touching the reported state, and failScreenCast adds the
    // error report on top. abortCastIfScreenDead settles a cast attempt
    // (fresh or replay) whose encoder died under it.
    void startLiveCast(quint32 pipewireNodeId);
    void teardownScreenCast();
    void failScreenCast(int errorCode);
    bool abortCastIfScreenDead();
    void setScreenCasting(bool casting);
    void startCast();
    void verifySelectedTv(bool scanOnFailure);
    void adoptDescription(const QString &url, const QString &name, const QString &model, const QString &control);
    void markTvUnavailable(const QString &url);
    struct TvTarget {
        QString descriptionUrl;
        QString name;
        QString model;
        QString controlUrl;
        QString renderingControlUrl;
        QString status;
        bool selected = true;
    };
    TvTarget *findTarget(const QString &url);
    void registerDiscoveredTv(const QString &url, const QString &name, const QString &model,
                              const QString &control, const QString &renderingControl);
    void setTargetStatus(const QString &url, const QString &status);
    QString targetFailureStatus(const QByteArray &body) const;
    QList<TvTarget> selectedExtraTvs() const;
    bool primaryIsSelected() const;
    void fetchDiscoveredDescription(const QUrl &url, const std::function<void(bool)> &done);
    void castToSelectedExtras(const QString &inner);
    void castToExtraTv(TvTarget tv, const QString &inner);
    void pauseSelectedExtras(const QString &action);
    void stopSelectedExtras();
    void stopExtraTv(TvTarget tv);
    void captureCastSource();
    // The source as the user asked for it, before serving or resolving
    // rewrote the URL; for a converted cast, the pre-conversion source.
    History::RecentSource snapshotSource() const;
    // Offers converting the current source; false when there is nothing
    // convertible or the source already is the converted MP4.
    bool offerConversion();
    bool offerConversionForError(int upnpErrorCode);
    void clearConvertOffer();
    void setConvertOffered(bool offered);
    void setConverting(bool converting);
    void setConvertProgress(int percent);
    void removeConvertedFile();
    void onConversionFinished(bool ok);
    bool sourceAvailable(const History::RecentSource &source) const;
    void playTransport(int retriesLeft);
    void stopTransport(int retriesLeft);
    void updatePollTimer();
    void setReconnecting(bool reconnecting);
    void scheduleReconnect();
    void startReconnectAttempt();
    void reconnectFailed();
    // Adopts a whole playlist as the queue and makes its first item the
    // source (serving it first when it is a file). False when the playlist
    // is empty or its first item cannot be served.
    bool setQueue(const QList<History::RecentSource> &items);
    // Makes the queue item at `index` the source, serving it first when it
    // is a local file. False when the item cannot be served.
    bool adoptQueueItem(int index);
    // Advances to the next playable queue item and casts it. With no next
    // item the queue ends stopped; items that cannot be served (a local
    // file gone since the playlist was read) are skipped.
    bool advanceQueue();
    // The cast() playlist step: expands a .m3u/.m3u8 source into the queue.
    // True when cast() must stop here (a remote fetch is running, or a
    // failure already reported itself); false when a local playlist was
    // expanded synchronously and cast() should fall through to the first
    // item now showing as the source.
    bool expandPlaylistForCast();

    QNetworkAccessManager *m_net = nullptr;
    QUdpSocket *m_ssdp = nullptr;
    QTimer *m_ssdpTimer = nullptr;
    QTimer *m_poll = nullptr;
    QTimer *m_watchdogTimer = nullptr;
    QList<TvTarget> m_targets;
    bool m_scanFoundAny = false;
    QList<QNetworkReply *> m_scanReplies;
    QStringList m_scanQueue;
    int m_scanInFlight = 0;
    bool m_scanIsSsdpPhase = false;

    FilePicker *m_picker = nullptr;
    MprisWatcher *m_watcher = nullptr;
    Transcoder *m_transcoder = nullptr;
    bool m_autoCast = false;
    FileServer *m_server = nullptr;
    ScreenCapturer *m_capturer = nullptr;
    ScreenEncoder *m_encoder = nullptr;
    LiveServer *m_liveServer = nullptr;
    bool m_screenCasting = false;
    // True from the cast-screen press until Play succeeds (or the cast is
    // given up on): a failure in that window still owes a castFinished.
    bool m_screenPending = false;
    // The encoder reported started and has not failed or been stopped since.
    bool m_captureActive = false;
    QString m_liveUrl;
    History m_history;
    QMap<QString, QString> m_tvAvailability; // Description URL to "available" or "unavailable".
    QString m_servedFilePath;
    QString m_subtitlePath;
    History::RecentSource m_pendingSource;
    // The source key of the session now playing, for saving its position;
    // empty between casts and during a screen cast (nothing to resume).
    QString m_castKey;
    // A fresh cast owing the TV one best-effort Seek back to the saved
    // position the previous session of the same source reached. Settled by
    // the first position poll of the new playback.
    bool m_resumePending = false;
    QString m_resumeKey;
    int m_resumeSeconds = 0;
    int m_resumeDurationSeconds = 0;
    int m_resumeAttempts = 0;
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
    QString m_renderingControlUrl;
    int m_volume = 0;
    bool m_muted = false;
    bool m_volumeAvailable = false;
    int m_positionSeconds = 0;
    int m_durationSeconds = 0;
    SeekState m_seekState = SeekState::Unknown;
    int m_seekProbeAttempts = 0;
    bool m_refreshInFlight = false;
    bool m_refreshPending = false;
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
    // Conversion fallback: offered after a codec rejection, running only
    // while m_converting holds. m_convertSource is the source to convert and
    // to remember in history; m_convertOutput is its MP4 on disk, served
    // like any cast file until the next conversion replaces it.
    bool m_convertOffered = false;
    bool m_converting = false;
    bool m_convertCancelled = false;
    int m_convertProgress = -1;
    History::RecentSource m_convertSource;
    QString m_convertOutput;
    // When the current playback's Play succeeded; the early-stop decision
    // measures from here, never from a later confirming poll. The generation
    // counts successful Plays, so a poll chain started for the previous
    // item cannot apply its stale position to the next one.
    QElapsedTimer m_playClock;
    int m_playGeneration = 0;
    // The queue: items of the last playlist adopted as the source. A new
    // source typed, detected or picked outside the queue clears it (see
    // setSourceUrl); queue adoption sets the source under the flag below.
    QList<History::RecentSource> m_queue;
    int m_queueIndex = -1;
    bool m_adoptingQueueItem = false;
    // Nested remote playlists being expanded for one cast (a playlist whose
    // first entry is another playlist); a self-referencing pair of remote
    // playlists must end in the empty-playlist error, not a fetch loop.
    int m_playlistDepth = 0;
    State m_state = State::Idle;
    int m_errorCode = 0;
    QString m_statusText;
};
