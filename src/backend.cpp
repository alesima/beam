#include "backend.h"

#include "dbusmpriswatcher.h"
#include "ffmpegtranscoder.h"
#include "filepicker.h"
#include "fileserver.h"
#include "gstscreenencoder.h"
#include "liveserver.h"
#include "mpriswatcher.h"
#include "portalscreencapturer.h"
#include "screencapturer.h"
#include "screenencoder.h"
#include "transcoder.h"

#include <QDir>
#include <QProcess>
#include <QStandardPaths>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QHostInfo>
#include <QNetworkAccessManager>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QTimer>
#include <QUdpSocket>
#include <QUuid>
#include <QXmlStreamReader>

namespace {

QString xmlEscape(const QString &text) {
    QString escaped = text;
    escaped.replace('&', "&amp;").replace('<', "&lt;").replace('>', "&gt;")
        .replace('"', "&quot;").replace('\'', "&apos;");
    return escaped;
}

QString tagText(const QByteArray &xml, const QString &tag) {
    // The description documents Beam reads are small and flat enough that a
    // targeted search beats a full parse, and stays forgiving of the extra
    // elements each maker adds.
    static const QRegularExpression pattern(R"(<TAG>([^<]*)</TAG>)");
    const QString expression = QString(pattern.pattern()).replace("TAG", tag);
    const auto match = QRegularExpression(expression).match(QString::fromUtf8(xml));
    return match.hasMatch() ? match.captured(1) : QString();
}

} // namespace

Backend::Backend(FilePicker *picker, QObject *parent, const QString &historyPath)
    : Backend(picker, nullptr, nullptr, nullptr, nullptr, parent, historyPath) {}

Backend::Backend(FilePicker *picker, MprisWatcher *watcher, QObject *parent)
    : Backend(picker, watcher, nullptr, nullptr, nullptr, parent, {}) {}

Backend::Backend(FilePicker *picker, MprisWatcher *watcher, const QString &historyPath)
    : Backend(picker, watcher, nullptr, nullptr, nullptr, nullptr, historyPath) {}

Backend::Backend(FilePicker *picker, MprisWatcher *watcher, ScreenCapturer *capturer, ScreenEncoder *encoder,
                 const QString &historyPath)
    : Backend(picker, watcher, capturer, encoder, nullptr, nullptr, historyPath) {}

Backend::Backend(FilePicker *picker, MprisWatcher *watcher, Transcoder *transcoder, const QString &historyPath)
    : Backend(picker, watcher, nullptr, nullptr, transcoder, nullptr, historyPath) {}

Backend::Backend(FilePicker *picker, MprisWatcher *watcher, ScreenCapturer *capturer, ScreenEncoder *encoder,
                 Transcoder *transcoder, QObject *parent, const QString &historyPath)
    : QObject(parent), m_picker(picker), m_history(historyPath) {
    // No watcher handed in means Beam follows the players itself; the
    // watcher only touches the bus from startWatching(), never here. The
    // same goes for the screen seams: no capturer or encoder handed in
    // means the portal and GStreamer, and neither touches anything until a
    // cast-screen press asks.
    m_watcher = watcher ? watcher : new DbusMprisWatcher(this);
    connect(m_watcher, &MprisWatcher::streamChanged, this,
            [this](const QString &url, const QString &title) { applyDetectedStream(url, title, true); });
    m_capturer = capturer ? capturer : new PortalScreenCapturer(this);
    m_encoder = encoder ? encoder : new GstScreenEncoder(this);
    m_liveServer = new LiveServer(this);
    connect(m_capturer, &ScreenCapturer::screenSelected, this,
            [this](quint32 nodeId) { if (m_screenPending) startLiveCast(nodeId); });
    connect(m_capturer, &ScreenCapturer::failed, this,
            [this](const QString &) { if (m_screenPending || m_screenCasting) failScreenCast(-24); });
    connect(m_capturer, &ScreenCapturer::cancelled, this,
            [this] { if (m_screenPending || m_screenCasting) failScreenCast(-21); });
    connect(m_encoder, &ScreenEncoder::started, this, [this] {
        m_captureActive = true;
        if (!m_screenPending || !m_screenCasting)
            return;
        // The encoder is running, so the live URL is worth casting: clear
        // the picker's busy so cast() takes it from here.
        setBusy(false);
        cast();
    });
    connect(m_encoder, &ScreenEncoder::dataReady, this,
            [this](const QByteArray &data) { if (m_captureActive) m_liveServer->feed(data); });
    connect(m_encoder, &ScreenEncoder::failed, this,
            [this](const QString &) { if (m_screenPending || m_screenCasting) failScreenCast(-24); });
    m_transcoder = transcoder ? transcoder : new FfmpegTranscoder(this);
    connect(m_transcoder, &Transcoder::progressChanged, this, [this](int percent) {
        if (m_converting)
            setConvertProgress(percent);
    });
    connect(m_transcoder, &Transcoder::finished, this, [this](bool ok) { onConversionFinished(ok); });
    m_server = new FileServer(this);
    if (m_picker) {
        connect(m_picker, &FilePicker::mediaSelected, this, [this](const QList<QUrl> &urls) {
            if (urls.isEmpty())
                return;
            const QString path = urls.first().toLocalFile();
            if (isPlaylistSource(path)) {
                // A picked playlist becomes the queue; cast() plays it
                // from the first item.
                const QList<History::RecentSource> items = playlistItemsFromFile(path);
                if (items.isEmpty())
                    setState(State::Error, -25);
                else if (!setQueue(items))
                    setState(State::Error, -14);
                else
                    cast();
            } else if (serveFile(path)) {
                cast();
            }
        });
        connect(m_picker, &FilePicker::failed, this, [this](const QString &) { setState(State::Error, -9); });
    }
    m_net = new QNetworkAccessManager(this);
    m_ssdp = new QUdpSocket(this);
    m_ssdpTimer = new QTimer(this);
    m_ssdpTimer->setSingleShot(true);
    m_poll = new QTimer(this);
    // The progress bar reads from this poll, so two seconds keeps it moving
    // without asking the TV often enough to matter.
    m_poll->setInterval(2000);
    connect(m_poll, &QTimer::timeout, this, [this] { refreshState(); });
    m_watchdogTimer = new QTimer(this);
    m_watchdogTimer->setInterval(100);
    connect(m_watchdogTimer, &QTimer::timeout, this, [this] {
        if (m_watchdogRemainingMs <= 100) {
            m_watchdogTimer->stop();
            startReconnectAttempt();
            return;
        }
        m_watchdogRemainingMs -= 100;
        const int secondsLeft = (m_watchdogRemainingMs + 999) / 1000;
        if (secondsLeft != m_retrySecondsLeft) {
            m_retrySecondsLeft = secondsLeft;
            refreshStatus();
        }
    });
    connect(m_ssdpTimer, &QTimer::timeout, this, [this] {
        m_scanIsSsdpPhase = false;
        if (m_scanFoundAny) {
            finishScan(true);
            return;
        }
        // No multicast answer (many routers block client-to-client multicast):
        // probe the subnet directly at the description URL Samsung TVs use.
        const QString local = lanIpv4();
        if (!local.isEmpty()) {
            const QString base = local.left(local.lastIndexOf('.') + 1);
            // Routers' ARP caches already know the regulars; they answer first.
            QFile arp(QStringLiteral("/proc/net/arp"));
            if (arp.open(QIODevice::ReadOnly)) {
                const QStringList lines = QString::fromUtf8(arp.readAll()).split('\n');
                for (const QString &line : lines.mid(1)) {
                    const QString neighbour = line.simplified().split(' ').value(0);
                    if (neighbour.startsWith(base) && neighbour != local && !m_scanQueue.contains(neighbour))
                        m_scanQueue.append(neighbour);
                }
            }
            for (int i = 1; i < 255; ++i) {
                const QString host = base + QString::number(i);
                if (host != local && !m_scanQueue.contains(host))
                    m_scanQueue.append(host);
            }
        }
        probeHosts();
    });
    connect(m_ssdp, &QUdpSocket::readyRead, this, [this] {
        if (!m_scanIsSsdpPhase)
            return;
        while (m_ssdp->hasPendingDatagrams()) {
            const QString response = QString::fromUtf8(m_ssdp->receiveDatagram().data());
            static const QRegularExpression location(R"([Ll]ocation:\s*([^\r\n]+))");
            const auto match = location.match(response);
            if (match.hasMatch()) {
                const QUrl url(match.captured(1).trimmed());
                fetchDiscoveredDescription(url, [this](bool found) { m_scanFoundAny = m_scanFoundAny || found; });
            }
        }
    });
    // A saved TV is preselected at once, before any network check, so the
    // window already names it on the first frame instead of after a scan.
    if (!m_history.tvs().isEmpty()) {
        const History::KnownTv &tv = m_history.tvs().first();
        m_descriptionUrl = tv.descriptionUrl;
        m_tvName = tv.name;
        m_tvModel = tv.model;
        m_tvFound = true;
        m_state = State::Ready;
        registerDiscoveredTv(tv.descriptionUrl, tv.name, tv.model, {}, {});
    }
    refreshStatus();
}

Backend::~Backend() {
    // A window closed mid screen cast must not leave an encoder, a server
    // or a portal session behind on the machine.
    teardownScreenCast();
    if (m_transcoder) {
        // Disconnect first: a cancelled conversion's finished() must not
        // run the completion path against a half-destroyed Backend.
        disconnect(m_transcoder, nullptr, this, nullptr);
        m_transcoder->cancel();
    }
    removeConvertedFile();
}

void Backend::start() {
    detectStream();
    if (selectedTvIndex() >= 0) {
        // Check the saved TV directly first: when it answers there is no
        // scan to wait for, and only a miss falls back to one.
        verifySelectedTv(true);
        return;
    }
    scan();
}

void Backend::startWatching() {
    if (m_watcher)
        m_watcher->startWatching();
}

void Backend::setAutoCast(bool on) {
    if (m_autoCast == on)
        return;
    m_autoCast = on;
    emit autoCastChanged();
}

void Backend::setBusy(bool busy) {
    if (m_busy == busy)
        return;
    m_busy = busy;
    emit busyChanged();
}

void Backend::setState(State state, int errorCode) {
    m_state = state;
    m_errorCode = errorCode;
    refreshStatus();
    const bool pollWanted = m_monitoring && (state == State::Playing || state == State::Paused);
    if (pollWanted && !m_poll->isActive())
        m_poll->start();
    else if (!pollWanted)
        m_poll->stop();
}

void Backend::refreshStatus() {
    QString text;
    switch (m_state) {
    case State::Idle:
        text = tr("Scan for a TV to begin.");
        break;
    case State::Scanning:
        text = tr("Scanning for TVs…");
        break;
    case State::Ready:
        if (m_tvFound && selectedTvUnavailable())
            text = tr("%1 is unavailable.").arg(m_tvName);
        else
            text = m_tvFound ? tr("Ready: %1").arg(m_tvName) : tr("No TV found on this network.");
        break;
    case State::Working:
        text = tr("Contacting the TV…");
        break;
    case State::SelectingScreen:
        text = tr("Select a screen to cast…");
        break;
    case State::Playing:
        text = tr("Playing on %1").arg(m_tvName);
        break;
    case State::Paused:
        text = tr("Paused on %1").arg(m_tvName);
        break;
    case State::Stopped:
        text = tr("Stopped.");
        break;
    case State::Reconnecting:
        text = tr("Reconnecting in %1 s… (attempt %2 of %3)")
                   .arg(m_retrySecondsLeft)
                   .arg(m_watchdogAttempts)
                   .arg(m_watchdogMaxAttempts);
        break;
    case State::Converting:
        text = m_convertProgress >= 0 ? tr("Converting to MP4… %1%").arg(m_convertProgress)
                                      : tr("Converting to MP4…");
        break;
    case State::Error:
        if (m_errorCode > 0)
            text = tr("The TV returned error %1.").arg(m_errorCode);
        else if (m_errorCode == -1)
            text = tr("No TV found yet. Scan for TVs first.");
        else if (m_errorCode == -2)
            text = tr("Enter a stream URL first.");
        else if (m_errorCode == -3)
            text = tr("No stream is playing in VLC or mpv.");
        else if (m_errorCode == -9)
            text = tr("The file picker is unavailable.");
        else if (m_errorCode == -12)
            text = tr("yt-dlp was not found. Install it to cast web pages.");
        else if (m_errorCode == -14)
            text = tr("That source is no longer available.");
        else if (m_errorCode == -20)
            text = tr("Automatic reconnect gave up.");
        else if (m_errorCode == -21)
            text = tr("Screen cast cancelled.");
        else if (m_errorCode == -22)
            text = tr("Conversion to MP4 failed.");
        else if (m_errorCode == -23)
            text = tr("ffmpeg was not found. Install it to convert this stream.");
        else if (m_errorCode == -24)
            text = tr("Screen capture is unavailable or failed.");
        else if (m_errorCode == -25)
            text = tr("That playlist is empty or could not be read.");
        else if (m_errorCode == -26)
            text = tr("No TV is selected. Check a TV first.");
        else
            text = tr("Something went wrong. Check that the TV is on and on the same network.");
        break;
    }
    if (text != m_statusText) {
        m_statusText = text;
        emit statusChanged();
    }
}

void Backend::setSourceUrl(const QString &url) {
    const QString trimmed = url.trimmed();
    if (trimmed == m_sourceUrl)
        return;
    m_sourceUrl = trimmed;
    m_streamDetected = false;
    m_sourceLabel.clear();
    // A different source than the one that was rejected makes its
    // conversion offer stale; the next rejection offers again.
    clearConvertOffer();
    if (!m_adoptingQueueItem && !m_queue.isEmpty()) {
        // A source set from outside the queue (typed, detected, picked, a
        // screen cast) replaces the queue: advancing into the old queue's
        // next item after it would never be what the user asked for.
        m_queue.clear();
        m_queueIndex = -1;
        emit queueChanged();
    }
    emit sourceUrlChanged();
    emit sourceChanged();
}

void Backend::setDescriptionUrl(const QString &url) {
    m_descriptionUrl = url;
    m_controlUrl.clear();
    m_renderingControlUrl.clear();
    applyVolume(0, false);
    applyMuted(false);
    resetPlaybackDetails();
    m_tvFound = true;
    if (m_tvName.isEmpty())
        m_tvName = url;
    emit tvChanged();
    emit historyChanged();
    registerDiscoveredTv(m_descriptionUrl, m_tvName, m_tvModel, {}, {});
}

void Backend::setSourceLabel(const QString &label) {
    if (label == m_sourceLabel)
        return;
    m_sourceLabel = label;
    emit sourceChanged();
}

QVariantList Backend::knownTvs() const {
    QVariantList list;
    for (const History::KnownTv &tv : m_history.tvs()) {
        list.append(QVariantMap{{"name", tv.name},
                                {"model", tv.model},
                                {"descriptionUrl", tv.descriptionUrl},
                                {"mdnsHost", tv.mdnsHost},
                                {"available", m_tvAvailability.value(tv.descriptionUrl) == "available"},
                                {"unavailable", m_tvAvailability.value(tv.descriptionUrl) == "unavailable"},
                                {"selected", !m_descriptionUrl.isEmpty() && tv.descriptionUrl == m_descriptionUrl}});
    }
    return list;
}

QVariantList Backend::discoveredTvs() const {
    QVariantList list;
    for (const TvTarget &tv : m_targets) {
        list.append(QVariantMap{{"name", tv.name}, {"model", tv.model}, {"descriptionUrl", tv.descriptionUrl},
                                {"selected", tv.selected}, {"status", tv.status}});
    }
    return list;
}

void Backend::addTv(const QString &descriptionUrl) {
    const QString url = descriptionUrl.trimmed();
    if (url.isEmpty())
        return;
    registerDiscoveredTv(url, {}, {}, {}, {});
    fetchDiscoveredDescription(QUrl(url), [](bool) {});
}

void Backend::setTvSelected(int index, bool selected) {
    if (index < 0 || index >= m_targets.size() || m_playing || m_paused)
        return;
    if (m_targets.at(index).selected == selected)
        return;
    m_targets[index].selected = selected;
    emit discoveredTvsChanged();
}

QVariantList Backend::recentSources() const {
    QVariantList list;
    for (const History::RecentSource &source : m_history.sources()) {
        list.append(QVariantMap{{"url", source.url},
                                {"label", source.label},
                                {"kind", source.kind},
                                {"available", sourceAvailable(source)}});
    }
    return list;
}

int Backend::selectedTvIndex() const {
    if (m_descriptionUrl.isEmpty())
        return -1;
    for (int i = 0; i < m_history.tvs().size(); ++i) {
        if (m_history.tvs().at(i).descriptionUrl == m_descriptionUrl)
            return i;
    }
    return -1;
}

bool Backend::selectedTvUnavailable() const {
    return m_tvAvailability.value(m_descriptionUrl) == "unavailable";
}

bool Backend::sourceAvailable(const History::RecentSource &source) const {
    if (source.kind == "file") {
        const QString path = source.url.startsWith("file://") ? QUrl(source.url).toLocalFile() : source.url;
        return QFileInfo::exists(path);
    }
    const QUrl url(source.url);
    return url.isValid() && (url.scheme() == "http" || url.scheme() == "https");
}

void Backend::selectKnownTv(int index) {
    if (index < 0 || index >= m_history.tvs().size() || m_playing || m_paused)
        return;
    const History::KnownTv tv = m_history.tvs().at(index);
    m_descriptionUrl = tv.descriptionUrl;
    m_controlUrl.clear();
    m_tvName = tv.name;
    m_tvModel = tv.model;
    m_tvFound = true;
    emit tvChanged();
    emit historyChanged();
    registerDiscoveredTv(m_descriptionUrl, m_tvName, m_tvModel, {}, {});
    refreshStatus();
    verifySelectedTv(false);
}

void Backend::castRecent(int index) {
    if (index < 0 || index >= m_history.sources().size())
        return;
    const History::RecentSource source = m_history.sources().at(index);
    if (!sourceAvailable(source)) {
        setState(State::Error, -14);
        emit castFinished(false);
        return;
    }
    setSourceUrl(source.url);
    setSourceLabel(source.label);
    cast();
}

void Backend::clearRecents() {
    m_history.clearSources();
    emit historyChanged();
}

QVariantList Backend::queue() const {
    QVariantList list;
    for (int i = 0; i < m_queue.size(); ++i) {
        const History::RecentSource &item = m_queue.at(i);
        list.append(QVariantMap{{"url", item.url},
                                {"label", item.label},
                                {"kind", item.kind},
                                {"current", i == m_queueIndex}});
    }
    return list;
}

bool Backend::setQueue(const QList<History::RecentSource> &items) {
    m_queue = items;
    m_queueIndex = -1;
    if (items.isEmpty()) {
        emit queueChanged();
        return false;
    }
    return adoptQueueItem(0);
}

bool Backend::adoptQueueItem(int index) {
    if (index < 0 || index >= m_queue.size())
        return false;
    const History::RecentSource item = m_queue.at(index);
    m_queueIndex = index;
    // Setting the source here must not clear the queue it belongs to.
    m_adoptingQueueItem = true;
    bool ok = false;
    if (item.kind == "file") {
        ok = serveFile(item.url);
        if (ok && !item.label.isEmpty())
            // The playlist named this item; what serveFile just set (the
            // file name) is only the fallback label.
            m_sourceLabel = item.label;
    } else {
        setSourceUrl(item.url);
        m_sourceLabel = item.label;
        ok = true;
    }
    m_adoptingQueueItem = false;
    emit queueChanged();
    emit sourceChanged();
    return ok;
}

bool Backend::advanceQueue() {
    if (m_queue.isEmpty())
        return false;
    const bool hadNext = m_queueIndex + 1 < m_queue.size();
    while (m_queueIndex + 1 < m_queue.size()) {
        // adoptQueueItem moves the index onto the item it tried, so a
        // failed serve (a local file gone since the playlist was read)
        // lands the loop on the following item.
        if (adoptQueueItem(m_queueIndex + 1)) {
            cast();
            return true;
        }
    }
    // The queue is done: no replay of the last item, and nothing revives a
    // session the user already stopped.
    m_sessionActive = false;
    m_watchdogAttempts = 0;
    setReconnecting(false);
    if (hadNext)
        setState(State::Error, -14);
    else
        setState(State::Stopped);
    emit queueChanged();
    return false;
}

void Backend::removeFromQueue(int index) {
    if (index < 0 || index >= m_queue.size())
        return;
    if (index == m_queueIndex && (m_playing || m_paused)) {
        // The item on the TV stays in the queue while it plays: removing
        // it would leave the advance with nothing honest to point at.
        // Stopping first frees it, like every other item.
        return;
    }
    m_queue.removeAt(index);
    if (m_queue.isEmpty()) {
        m_queueIndex = -1;
        emit queueChanged();
        return;
    }
    if (index < m_queueIndex) {
        --m_queueIndex;
        emit queueChanged();
    } else if (index == m_queueIndex) {
        // The following item slides into the current slot (or the new
        // last item); it becomes the source without casting anything.
        adoptQueueItem(qMin(index, m_queue.size() - 1));
    } else {
        emit queueChanged();
    }
}

void Backend::moveQueueItem(int from, int to) {
    if (from < 0 || to < 0 || from >= m_queue.size() || to >= m_queue.size() || from == to)
        return;
    const History::RecentSource item = m_queue.takeAt(from);
    m_queue.insert(to, item);
    if (m_queueIndex == from)
        m_queueIndex = to;
    else if (from < m_queueIndex && m_queueIndex <= to)
        --m_queueIndex;
    else if (to <= m_queueIndex && m_queueIndex < from)
        ++m_queueIndex;
    emit queueChanged();
}

void Backend::playQueueItem(int index) {
    if (index < 0 || index >= m_queue.size() || m_busy)
        return;
    if (!adoptQueueItem(index)) {
        setState(State::Error, -14);
        return;
    }
    cast();
}

void Backend::setMonitoring(bool active) {
    m_monitoring = active;
    updatePollTimer();
}

void Backend::updatePollTimer() {
    if (m_monitoring && (m_state == State::Playing || m_state == State::Paused)) {
        if (!m_poll->isActive())
            m_poll->start();
    } else {
        m_poll->stop();
    }
}

void Backend::setWatchdogForTest(int maxAttempts, int baseDelayMs) {
    m_watchdogMaxAttempts = qMax(1, maxAttempts);
    m_watchdogBaseDelayMs = qMax(0, baseDelayMs);
}

void Backend::setReconnecting(bool reconnecting) {
    if (m_reconnecting == reconnecting)
        return;
    m_reconnecting = reconnecting;
    emit reconnectingChanged();
}

// --- session watchdog ---------------------------------------------------------

void Backend::scheduleReconnect() {
    if (!m_sessionActive || m_manualStop || m_watchdogTimer->isActive())
        return;
    if (m_watchdogAttempts >= m_watchdogMaxAttempts) {
        m_sessionActive = false;
        m_watchdogAttempts = 0;
        setReconnecting(false);
        teardownScreenCast();
        setState(State::Error, -20);
        return;
    }
    ++m_watchdogAttempts;
    int delayMs = m_watchdogBaseDelayMs;
    for (int i = 1; i < m_watchdogAttempts && delayMs < 30000; ++i)
        delayMs *= 2;
    m_watchdogRemainingMs = qMin(delayMs, 30000);
    m_retrySecondsLeft = (m_watchdogRemainingMs + 999) / 1000;
    setReconnecting(true);
    setState(State::Reconnecting);
    m_watchdogTimer->start();
}

void Backend::startReconnectAttempt() {
    if (!m_sessionActive || m_manualStop) {
        setReconnecting(false);
        return;
    }
    m_replayInProgress = true;
    setBusy(true);
    setState(State::Working);
    startCast();
}

void Backend::reconnectFailed() {
    m_replayInProgress = false;
    setBusy(false);
    scheduleReconnect();
}

// --- pure helpers -----------------------------------------------------------

QString Backend::mimeForUrl(const QUrl &url) {
    const QString suffix = QFileInfo(url.path()).suffix().toLower();
    if (suffix == "mp4")
        return "video/mp4";
    if (suffix == "mkv")
        return "video/x-matroska";
    if (suffix == "avi")
        return "video/x-msvideo";
    if (suffix == "ts")
        return "video/vnd.dlna.mpeg-tts";
    if (suffix == "webm")
        return "video/webm";
    if (suffix == "mov")
        return "video/quicktime";
    if (suffix == "mpg" || suffix == "mpeg")
        return "video/mpeg";
    return {};
}

QString Backend::protocolInfoFor(const QUrl &url, const QString &mimeOverride, const QString &features) {
    QString mime = mimeOverride.split(';').value(0).trimmed().toLower();
    if (mime.isEmpty())
        mime = mimeForUrl(url);
    if (mime.isEmpty())
        mime = "application/octet-stream";
    // A stream with no file extension (Stremio's token URL) declares "*" here
    // and the TV answers error 714, Illegal MIME type; the caller probes the
    // real Content-Type instead and passes it as the override.
    if (mime == "video/mp4")
        // Samsung's player rejects a plain video/mp4 declaration and answers
        // "not supported"; naming the HD AVC profile it advertises is accepted.
        return "http-get:*:video/mp4:DLNA.ORG_PN=AVC_MP4_HD_720p_AAC;DLNA.ORG_CI=0";
    return "http-get:*:" + mime + ":" + (features.isEmpty() ? "*" : features);
}

QString Backend::didlMetadata(const QString &title, const QUrl &url) {
    return didlMetadata(title, url, {}, "*");
}

QString Backend::didlMetadata(const QString &title, const QUrl &url, const QString &mimeOverride,
                              const QString &features, const QString &subtitleUrl) {
    QString shown = title.trimmed();
    if (shown.isEmpty()) {
        shown = QFileInfo(url.path()).fileName();
        if (shown.isEmpty() || !shown.contains('.'))
            shown = QStringLiteral("Stremio stream");
    }
    QString mime = mimeOverride.split(';').value(0).trimmed().toLower();
    if (mime.isEmpty())
        mime = mimeForUrl(url);
    const QString upnpClass = mime.startsWith("video/") || mime.isEmpty()
                                  ? "object.item.videoItem"
                                  : "object.item";
    // The caption goes out two ways, since renderers read two: a text/srt
    // res for generic players and Samsung's sec:CaptionInfoEx (with its
    // namespace declared on the root) for Samsung sets. Both appear only
    // with a subtitle, so every other item's metadata is what it always was.
    const QString secNamespace = subtitleUrl.isEmpty() ? QString() : " xmlns:sec=\"http://sec.co.kr/\"";
    const QString caption = subtitleUrl.isEmpty()
                                ? QString()
                                : "<res protocolInfo=\"http-get:*:text/srt:*\">" + xmlEscape(subtitleUrl)
                                      + "</res><sec:CaptionInfoEx sec:type=\"srt\">" + xmlEscape(subtitleUrl)
                                      + "</sec:CaptionInfoEx>";
    return "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\" "
           "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
           "xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\"" + secNamespace + ">"
           + "<item id=\"0\" parentID=\"-1\" restricted=\"false\">"
           + "<dc:title>" + xmlEscape(shown) + "</dc:title>"
           + "<upnp:class>" + upnpClass + "</upnp:class>"
           + "<res protocolInfo=\"" + protocolInfoFor(url, mimeOverride, features) + "\">"
           + xmlEscape(url.toString()) + "</res>"
           + caption
           + "</item></DIDL-Lite>";
}

QByteArray Backend::soapEnvelope(const QString &action, const QString &inner, const QString &service) {
    const QString body = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                         "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                         "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                         "<s:Body><u:" + action + " xmlns:u=\"urn:schemas-upnp-org:service:" + service + ":1\">"
                         + inner + "</u:" + action + "></s:Body></s:Envelope>";
    return body.toUtf8();
}

QString Backend::setUriInner(const QUrl &url, const QString &metadata) {
    // CurrentURIMetaData is a string holding XML. Samsung's parser does not
    // read it back out of a CDATA section — it answers error 714, Illegal
    // MIME type — so it goes out as escaped text, the way DLNA expects.
    return "<InstanceID>0</InstanceID><CurrentURI>" + xmlEscape(url.toString())
           + "</CurrentURI><CurrentURIMetaData>" + xmlEscape(metadata) + "</CurrentURIMetaData>";
}

QString Backend::rewriteLocalhost(const QUrl &url, const QString &lanIp) {
    if (lanIp.isEmpty())
        return url.toString();
    const QString host = url.host();
    if (host == "127.0.0.1" || host == "localhost" || host == "0.0.0.0") {
        QUrl rewritten = url;
        rewritten.setHost(lanIp);
        return rewritten.toString();
    }
    return url.toString();
}

QString Backend::streamUrlFromArgs(const QStringList &args) {
    QString firstHttp;
    for (const QString &arg : args.mid(1)) {
        if (arg.startsWith("http://127.0.0.1:11470/") || arg.startsWith("http://localhost:11470/"))
            return arg;
        if (firstHttp.isEmpty() && (arg.startsWith("http://") || arg.startsWith("https://")))
            firstHttp = arg;
    }
    return firstHttp;
}

QString Backend::mediaKindForPath(const QString &path) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == "mp4" || suffix == "mkv" || suffix == "mov" || suffix == "avi" || suffix == "webm"
        || suffix == "m4v" || suffix == "mpg" || suffix == "mpeg" || suffix == "ts")
        return "video";
    if (suffix == "mp3" || suffix == "m4a" || suffix == "aac" || suffix == "wav" || suffix == "flac"
        || suffix == "ogg")
        return "audio";
    return {};
}

QString Backend::subtitlePathFor(const QString &mediaPath) {
    const QFileInfo media(mediaPath);
    if (!media.isFile())
        return {};
    const QString base = media.absolutePath() + '/' + media.completeBaseName();
    const QString exact = base + ".srt";
    if (QFileInfo::exists(exact))
        return exact;
    // Language-tagged companions (`movie.pt-br.srt`): the first name in
    // sort order wins, since only one caption can be offered.
    const QRegularExpression tagged(
        '^' + QRegularExpression::escape(media.completeBaseName()) + R"(\.[A-Za-z]{2,8}(?:-[A-Za-z]{2,8})?\.srt$)");
    const QStringList names = QDir(media.absolutePath()).entryList(QDir::Files, QDir::Name);
    for (const QString &name : names) {
        if (tagged.match(name).hasMatch())
            return media.absolutePath() + '/' + name;
    }
    return {};
}

QString Backend::localMediaFromArgs(const QStringList &args) {
    for (const QString &arg : args.mid(1)) {
        const QString candidate = arg.startsWith("file://") ? QUrl(arg).toLocalFile() : arg;
        if (!candidate.startsWith('/') || !QFileInfo(candidate).isFile())
            continue;
        const QString suffix = QFileInfo(candidate).suffix().toLower();
        if (suffix == "m3u" || suffix == "m3u8")
            return candidate;
        if (!mediaKindForPath(candidate).isEmpty())
            return candidate;
    }
    return {};
}

QStringList Backend::ytDlpArgs(const QString &url) {
    return {"-g", "--format", "best[height<=1080][ext=mp4]/best[height<=1080]/best", "--no-playlist",
            "--no-warnings", url};
}

QString Backend::detectStreamInProc(const QString &root) {
    const QDir proc(root);
    for (const QFileInfo &entry : proc.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        bool numeric = true;
        for (const QChar c : entry.fileName())
            numeric = numeric && c.isDigit();
        if (!numeric)
            continue;
        QFile cmdline(entry.filePath() + "/cmdline");
        if (!cmdline.open(QIODevice::ReadOnly))
            continue;
        QStringList args = QString::fromUtf8(cmdline.readAll()).split('\0');
        while (!args.isEmpty() && args.last().isEmpty())
            args.removeLast();
        if (args.isEmpty())
            continue;
        const QString exe = QFileInfo(args.first()).fileName().toLower();
        if (!exe.contains("vlc") && !exe.contains("mpv"))
            continue;
        const QString url = streamUrlFromArgs(args);
        if (!url.isEmpty())
            return url;
        const QString local = localMediaFromArgs(args);
        if (local.isEmpty())
            continue;
        const QString suffix = QFileInfo(local).suffix().toLower();
        if (suffix == "m3u" || suffix == "m3u8") {
            // VLC was handed a playlist file; the playlist itself is the
            // source now, and expanding it into the queue is the caller's
            // job (applyDetectedStream), not just taking its first entry.
            return local;
        }
        return local;
    }
    return {};
}

bool Backend::isPlaylistSource(const QString &source) {
    const QString trimmed = source.trimmed();
    QString path;
    if (trimmed.startsWith("file://"))
        path = QUrl(trimmed).toLocalFile();
    else if (trimmed.startsWith("http://") || trimmed.startsWith("https://"))
        path = QUrl(trimmed).path();
    else
        path = trimmed;
    const QString suffix = QFileInfo(path).suffix().toLower();
    return suffix == "m3u" || suffix == "m3u8";
}

QList<History::RecentSource> Backend::parsePlaylist(const QByteArray &content, const QString &base) {
    QList<History::RecentSource> items;
    const bool baseIsUrl = base.startsWith("http://") || base.startsWith("https://");
    QString pendingTitle;
    for (const QString &line : QString::fromUtf8(content).split('\n')) {
        // Trimming a line also drops the carriage return of a CRLF file.
        const QString entry = line.trimmed();
        if (entry.isEmpty())
            continue;
        if (entry.startsWith('#')) {
            if (entry.startsWith("#EXTINF:")) {
                const int comma = entry.indexOf(',');
                pendingTitle = comma >= 0 ? entry.mid(comma + 1).trimmed() : QString();
            }
            continue;
        }
        QString label = pendingTitle;
        pendingTitle.clear();
        QString url;
        QString kind;
        if (entry.startsWith("http://") || entry.startsWith("https://")) {
            url = entry;
            kind = QStringLiteral("url");
            if (label.isEmpty()) {
                const QString fileName = QFileInfo(QUrl(entry).path()).fileName();
                if (fileName.contains('.'))
                    label = fileName;
            }
        } else {
            QString path;
            if (entry.startsWith("file://"))
                path = QUrl(entry).toLocalFile();
            else if (entry.startsWith('/'))
                path = entry;
            else if (baseIsUrl) {
                url = QUrl(base).resolved(QUrl(entry)).toString();
                kind = QStringLiteral("url");
                if (label.isEmpty()) {
                    const QString fileName = QFileInfo(QUrl(url).path()).fileName();
                    if (fileName.contains('.'))
                        label = fileName;
                }
            } else {
                path = QDir::cleanPath(base.isEmpty() ? entry : base + "/" + entry);
            }
            if (!path.isEmpty()) {
                const QString suffix = QFileInfo(path).suffix().toLower();
                if (suffix == "m3u" || suffix == "m3u8")
                    // A local entry pointing at another playlist is not a
                    // playable item; expanding it would replace this queue.
                    continue;
                url = path;
                kind = QStringLiteral("file");
                if (label.isEmpty())
                    label = QFileInfo(path).fileName();
            }
        }
        if (!url.isEmpty())
            items.append({url, label, kind});
    }
    return items;
}

QList<History::RecentSource> Backend::playlistItemsFromFile(const QString &path) {
    QFile playlist(path);
    if (!playlist.open(QIODevice::ReadOnly))
        return {};
    return parsePlaylist(playlist.readAll(), QFileInfo(path).absolutePath());
}

bool Backend::parseDescription(const QByteArray &xml, QString *name, QString *model, QString *control,
                               QString *renderingControl) {
    const QString type = tagText(xml, "deviceType");
    if (!type.contains("MediaRenderer"))
        return false;
    if (name)
        *name = tagText(xml, "friendlyName");
    if (model)
        *model = tagText(xml, "modelName");
    if (renderingControl)
        renderingControl->clear();
    if (control || renderingControl) {
        // Each service's controlURL follows its serviceType in its block:
        // AVTransport plays media, RenderingControl carries volume and mute.
        static const QRegularExpression service(R"(<service>(.*?)</service>)",
                                                QRegularExpression::DotMatchesEverythingOption);
        static const QRegularExpression typeTag(R"(<serviceType>([^<]*)</serviceType>)");
        static const QRegularExpression controlTag(R"(<controlURL>([^<]*)</controlURL>)");
        if (control)
            control->clear();
        const QString text = QString::fromUtf8(xml);
        auto it = service.globalMatch(text);
        while (it.hasNext()) {
            const QString block = it.next().captured(1);
            const QString serviceType = typeTag.match(block).captured(1);
            const QString url = controlTag.match(block).captured(1);
            if (control && control->isEmpty() && serviceType.contains("AVTransport"))
                *control = url;
            else if (renderingControl && renderingControl->isEmpty() && serviceType.contains("RenderingControl"))
                *renderingControl = url;
        }
        if (control && control->isEmpty())
            return false;
    }
    return true;
}

QString Backend::transportStateFromXml(const QByteArray &xml) {
    return tagText(xml, "CurrentTransportState");
}

int Backend::hmsToSeconds(const QString &text) {
    // UPnP time is HHH:MM:SS[.fff]; renderers also answer NOT_IMPLEMENTED
    // for a position or duration they cannot report, and that is -1 here.
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty() || trimmed.compare(QStringLiteral("NOT_IMPLEMENTED"), Qt::CaseInsensitive) == 0)
        return -1;
    const QStringList parts = trimmed.split(':');
    if (parts.size() != 3)
        return -1;
    bool hoursOk = false, minutesOk = false;
    bool secondsOk = false;
    const int hours = parts.at(0).toInt(&hoursOk);
    const int minutes = parts.at(1).toInt(&minutesOk);
    const double seconds = parts.at(2).toDouble(&secondsOk);
    if (!hoursOk || !minutesOk || !secondsOk || hours < 0 || minutes < 0 || seconds < 0)
        return -1;
    return hours * 3600 + minutes * 60 + static_cast<int>(seconds);
}

QString Backend::secondsToHms(int seconds) {
    const int clamped = qMax(0, seconds);
    return QStringLiteral("%1:%2:%3")
        .arg(clamped / 3600, 2, 10, QChar('0'))
        .arg((clamped % 3600) / 60, 2, 10, QChar('0'))
        .arg(clamped % 60, 2, 10, QChar('0'));
}

bool Backend::positionInfoFromXml(const QByteArray &xml, int *relSeconds, int *durationSeconds) {
    const int rel = hmsToSeconds(tagText(xml, "RelTime"));
    const int duration = hmsToSeconds(tagText(xml, "TrackDuration"));
    if (relSeconds)
        *relSeconds = rel;
    if (durationSeconds)
        *durationSeconds = duration;
    return rel >= 0 || duration >= 0;
}

int Backend::volumeFromXml(const QByteArray &xml) {
    const QString text = tagText(xml, "CurrentVolume").trimmed();
    if (text.isEmpty())
        return -1;
    bool ok = false;
    const int volume = text.toInt(&ok);
    return ok ? qBound(0, volume, 100) : -1;
}

int Backend::muteFromXml(const QByteArray &xml) {
    const QString text = tagText(xml, "CurrentMute").trimmed().toLower();
    if (text == "1" || text == "true")
        return 1;
    if (text == "0" || text == "false")
        return 0;
    return -1;
}

int Backend::upnpErrorCode(const QByteArray &xml) {
    const QString code = tagText(xml, "errorCode");
    return code.isEmpty() ? 0 : code.toInt();
}

QString Backend::lanIpv4() {
    QString ifaceName;
    QFile route(QStringLiteral("/proc/net/route"));
    if (route.open(QIODevice::ReadOnly)) {
        const QStringList lines = QString::fromUtf8(route.readAll()).split('\n');
        for (const QString &line : lines.mid(1)) {
            const QStringList fields = line.simplified().split(' ');
            if (fields.size() > 2 && fields.value(1) == "00000000") {
                ifaceName = fields.value(0);
                break;
            }
        }
    }
    auto ipv4Of = [](const QNetworkInterface &iface) {
        for (const QNetworkAddressEntry &entry : iface.addressEntries()) {
            const QHostAddress address = entry.ip();
            if (address.protocol() == QAbstractSocket::IPv4Protocol && !address.isLoopback())
                return address.toString();
        }
        return QString();
    };
    if (!ifaceName.isEmpty()) {
        const QString found = ipv4Of(QNetworkInterface::interfaceFromName(ifaceName));
        if (!found.isEmpty())
            return found;
    }
    for (const QNetworkInterface &iface : QNetworkInterface::allInterfaces()) {
        if (iface.flags().testFlag(QNetworkInterface::IsUp) && !iface.flags().testFlag(QNetworkInterface::IsLoopBack)) {
            const QString found = ipv4Of(iface);
            if (!found.isEmpty())
                return found;
        }
    }
    return {};
}

bool Backend::isCodecRejection(int upnpErrorCode) {
    return upnpErrorCode == 714 || upnpErrorCode == 716;
}

bool Backend::stoppedRightAfterPlay(qint64 elapsedMs, int positionSeconds) {
    // Fifteen seconds in and still at the start: the TV took the URI, tried
    // to decode, and quit — not a network drop after real playback.
    return elapsedMs >= 0 && elapsedMs < 15000 && positionSeconds >= 0 && positionSeconds <= 5;
}

bool Backend::playlistItemEnded(int positionSeconds, int durationSeconds, qint64 elapsedMs) {
    // A position at (within a few seconds of) the reported duration is an
    // item that played through, however short it was.
    if (durationSeconds > 0 && positionSeconds > 0 && positionSeconds >= durationSeconds - 5)
        return true;
    if (stoppedRightAfterPlay(elapsedMs, positionSeconds))
        // Dead at the start: the codec-rejection path (and its conversion
        // offer), never a silent skip to the next item.
        return false;
    if (durationSeconds > 0 && positionSeconds > 0)
        // Stopped well before a known end: a drop mid-item, which the
        // watchdog reconnects instead of skipping the episode.
        return false;
    // No usable duration (live streams often report none): past the
    // early-stop window is all the evidence a poll can offer.
    return elapsedMs >= 15000 || positionSeconds > 5;
}

Backend::ResumeAction Backend::resumeAction(int savedSeconds, int savedDurationSeconds, int currentSeconds,
                                            int currentDurationSeconds) {
    if (savedSeconds <= 0)
        return ResumeAction::Discard;
    if (savedDurationSeconds > 0 && savedSeconds >= savedDurationSeconds)
        return ResumeAction::Discard;
    if (currentDurationSeconds > 0 && savedSeconds >= currentDurationSeconds)
        return ResumeAction::Discard;
    if (savedDurationSeconds > 0 && currentDurationSeconds > 0
        && savedDurationSeconds != currentDurationSeconds)
        return ResumeAction::Discard;
    if (currentSeconds >= savedSeconds)
        return ResumeAction::AlreadyThere;
    return ResumeAction::Seek;
}

// --- network primitives -------------------------------------------------------

void Backend::httpGet(const QUrl &url, ReplyCallback callback) {
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, "Beam/0.1.0");
    request.setTransferTimeout(5000);
    QNetworkReply *reply = m_net->get(request);
    connect(reply, &QNetworkReply::finished, this, [reply, callback] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = reply->readAll();
        reply->deleteLater();
        callback(reply->error() == QNetworkReply::NoError && status == 200, body, status);
    });
}

void Backend::soapCall(const QString &action, const QString &inner, ReplyCallback callback, int timeoutMs) {
    soapCall(QStringLiteral("AVTransport"), m_controlUrl, action, inner, std::move(callback), timeoutMs);
}

void Backend::soapCall(const QString &service, const QString &controlUrl, const QString &action,
                       const QString &inner, ReplyCallback callback, int timeoutMs) {
    if (controlUrl.isEmpty()) {
        callback(false, {}, 0);
        return;
    }
    QNetworkRequest request{QUrl(controlUrl)};
    request.setHeader(QNetworkRequest::ContentTypeHeader, "text/xml; charset=\"utf-8\"");
    request.setRawHeader("SOAPACTION",
                         ("\"urn:schemas-upnp-org:service:" + service + ":1#" + action + "\"").toUtf8());
    request.setTransferTimeout(timeoutMs);
    QNetworkReply *reply = m_net->post(request, soapEnvelope(action, inner, service));
    connect(reply, &QNetworkReply::finished, this, [reply, callback] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = reply->readAll();
        reply->deleteLater();
        callback(reply->error() == QNetworkReply::NoError && status == 200, body, status);
    });
}

void Backend::fetchDescription(const QUrl &url, const std::function<void(bool)> &done) {
    httpGet(url, [this, url, done](bool ok, const QByteArray &body, int) {
        QString name, model, control, renderingControl;
        if (!ok || !parseDescription(body, &name, &model, &control, &renderingControl)) {
            done(false);
            return;
        }
        if (!m_descriptionUrl.isEmpty() && m_descriptionUrl != url.toString() && name == m_tvName)
            m_targets.removeIf([this](const TvTarget &tv) { return tv.descriptionUrl == m_descriptionUrl; });
        registerDiscoveredTv(url.toString(), name, model, control, renderingControl);
        adoptDescription(url.toString(), name, model, control);
        m_renderingControlUrl = renderingControl.isEmpty() ? QString() : url.resolved(QUrl(renderingControl)).toString();
        applyVolume(0, false);
        applyMuted(false);
        resetSeekProbe();
        done(true);
        // Learn the TV's volume now, so the controls are live before a cast.
        fetchVolumeState([] {});
    });
}

void Backend::adoptDescription(const QString &url, const QString &name, const QString &model,
                               const QString &control) {
    m_descriptionUrl = url;
    m_controlUrl = QUrl(url).resolved(QUrl(control)).toString();
    m_tvName = name;
    m_tvModel = model;
    m_tvFound = true;
    m_tvAvailability[url] = "available";
    m_history.upsertTv({name, model, url, History::mdnsHostFor(name, url)});
    emit tvChanged();
    emit historyChanged();
    refreshStatus();
}

void Backend::markTvUnavailable(const QString &url) {
    if (m_tvAvailability.value(url) == "unavailable")
        return;
    m_tvAvailability[url] = "unavailable";
    emit historyChanged();
    refreshStatus();
}

Backend::TvTarget *Backend::findTarget(const QString &url) {
    for (TvTarget &tv : m_targets) {
        if (tv.descriptionUrl == url)
            return &tv;
    }
    return nullptr;
}

void Backend::registerDiscoveredTv(const QString &url, const QString &name, const QString &model,
                                   const QString &control, const QString &renderingControl) {
    const QString resolvedControl = control.isEmpty() ? QString() : QUrl(url).resolved(QUrl(control)).toString();
    const QString resolvedRendering = renderingControl.isEmpty() ? QString()
                                        : QUrl(url).resolved(QUrl(renderingControl)).toString();
    TvTarget *tv = findTarget(url);
    if (!tv) {
        m_targets.append({url, name.isEmpty() ? url : name, model, resolvedControl, resolvedRendering, {}, true});
        m_tvAvailability[url] = "available";
        emit discoveredTvsChanged();
        return;
    }
    const QString newName = name.isEmpty() ? tv->name : name;
    const QString newModel = model.isEmpty() ? tv->model : model;
    const QString newControl = resolvedControl.isEmpty() ? tv->controlUrl : resolvedControl;
    const QString newRendering = resolvedRendering.isEmpty() ? tv->renderingControlUrl : resolvedRendering;
    const bool changed = newName != tv->name || newModel != tv->model || newControl != tv->controlUrl
                         || newRendering != tv->renderingControlUrl;
    tv->name = newName;
    tv->model = newModel;
    tv->controlUrl = newControl;
    tv->renderingControlUrl = newRendering;
    m_tvAvailability[url] = "available";
    if (changed)
        emit discoveredTvsChanged();
}

void Backend::setTargetStatus(const QString &url, const QString &status) {
    TvTarget *tv = findTarget(url);
    if (!tv || tv->status == status)
        return;
    tv->status = status;
    emit discoveredTvsChanged();
}

QString Backend::targetFailureStatus(const QByteArray &body) const {
    const int error = upnpErrorCode(body);
    if (error <= 0)
        return tr("Something went wrong. Check that the TV is on and on the same network.");
    return tr("The TV returned error %1.").arg(error);
}

QList<Backend::TvTarget> Backend::selectedExtraTvs() const {
    QList<TvTarget> extras;
    for (const TvTarget &tv : m_targets) {
        if (tv.selected && !tv.descriptionUrl.isEmpty() && tv.descriptionUrl != m_descriptionUrl)
            extras.append(tv);
    }
    return extras;
}

bool Backend::primaryIsSelected() const {
    for (const TvTarget &tv : m_targets) {
        if (tv.descriptionUrl == m_descriptionUrl)
            return tv.selected;
    }
    return true;
}

void Backend::fetchDiscoveredDescription(const QUrl &url, const std::function<void(bool)> &done) {
    httpGet(url, [this, url, done](bool ok, const QByteArray &body, int) {
        QString name, model, control, renderingControl;
        if (!ok || !parseDescription(body, &name, &model, &control, &renderingControl)) {
            done(false);
            return;
        }
        registerDiscoveredTv(url.toString(), name, model, control, renderingControl);
        done(true);
    });
}

void Backend::verifySelectedTv(bool scanOnFailure) {
    const QString url = m_descriptionUrl;
    if (url.isEmpty()) {
        if (scanOnFailure)
            scan();
        return;
    }
    fetchDescription(QUrl(url), [this, url, scanOnFailure](bool found) {
        if (found) {
            if (m_state != State::Playing && m_state != State::Paused)
                setState(State::Ready);
            return;
        }
        markTvUnavailable(url);
        if (!scanOnFailure)
            return;
        // The saved address may be stale: try the TV's mDNS name before
        // paying for a full scan, and let a found TV at the new address
        // update the saved entry when it is adopted.
        QString mdnsHost;
        for (const History::KnownTv &tv : m_history.tvs()) {
            if (tv.descriptionUrl == url)
                mdnsHost = tv.mdnsHost;
        }
        if (mdnsHost.isEmpty() || mdnsHost == QUrl(url).host()) {
            scan();
            return;
        }
        QHostInfo::lookupHost(mdnsHost, this, [this, url](const QHostInfo &info) {
            if (info.error() != QHostInfo::NoError || info.addresses().isEmpty()) {
                scan();
                return;
            }
            QUrl resolved(url);
            resolved.setHost(info.addresses().first().toString());
            fetchDescription(resolved, [this](bool ok) {
                if (ok) {
                    if (m_state != State::Playing && m_state != State::Paused)
                        setState(State::Ready);
                    return;
                }
                scan();
            });
        });
    });
}

// --- scanning -------------------------------------------------------------

void Backend::scan() {
    if (m_scanning)
        return;
    m_scanning = true;
    emit scanningChanged();
    setState(State::Scanning);
    m_scanIsSsdpPhase = true;
    m_scanQueue.clear();
    m_scanFoundAny = false;
    m_targets.clear();
    if (!m_descriptionUrl.isEmpty())
        registerDiscoveredTv(m_descriptionUrl, m_tvName, m_tvModel, m_controlUrl, m_renderingControlUrl);
    const QString message = "M-SEARCH * HTTP/1.1\r\n"
                            "HOST: 239.255.255.250:1900\r\n"
                            "MAN: \"ssdp:discover\"\r\n"
                            "MX: 3\r\n"
                            "ST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n\r\n";
    m_ssdp->writeDatagram(message.toUtf8(), QHostAddress("239.255.255.250"), 1900);
    m_ssdpTimer->start(2500);
}

void Backend::finishScan(bool found) {
    if (!m_scanning)
        return;
    // Mark done before aborting, so the aborted replies' callbacks, which
    // run as they fail, cannot finish the scan a second time.
    m_scanning = false;
    m_scanIsSsdpPhase = false;
    for (QNetworkReply *reply : m_scanReplies)
        reply->abort();
    m_scanReplies.clear();
    m_scanInFlight = 0;
    m_scanQueue.clear();
    if (!found) {
        if (selectedTvIndex() >= 0) {
            // A saved TV that a scan cannot see stays selected and is marked
            // unavailable, unless this session already reached it.
            if (m_controlUrl.isEmpty())
                m_tvAvailability[m_descriptionUrl] = "unavailable";
            emit historyChanged();
        } else {
            m_tvFound = false;
            m_tvName.clear();
            m_tvModel.clear();
            m_controlUrl.clear();
            emit tvChanged();
        }
        m_renderingControlUrl.clear();
        applyVolume(0, false);
        applyMuted(false);
        resetPlaybackDetails();
    }
    if (found && m_descriptionUrl.isEmpty() && !m_targets.isEmpty()) {
        adoptDescription(m_targets.first().descriptionUrl, m_targets.first().name, m_targets.first().model, m_targets.first().controlUrl);
        m_renderingControlUrl = m_targets.first().renderingControlUrl;
        fetchVolumeState([] {});
    }
    emit scanningChanged();
    setState(State::Ready);
    emit scanFinished(found);
}

void Backend::probeHosts() {
    if (!m_scanning)
        return;
    while (m_scanInFlight < 24 && !m_scanQueue.isEmpty()) {
        const QString host = m_scanQueue.takeFirst();
        ++m_scanInFlight;
        QNetworkRequest request(QUrl("http://" + host + ":9197/dmr"));
        request.setHeader(QNetworkRequest::UserAgentHeader, "Beam/0.1.0");
        request.setTransferTimeout(1200);
        QNetworkReply *reply = m_net->get(request);
        m_scanReplies.append(reply);
        connect(reply, &QNetworkReply::finished, this, [this, reply, host] {
            m_scanReplies.removeAll(reply);
            --m_scanInFlight;
            const QByteArray body = reply->readAll();
            const bool ok = reply->error() == QNetworkReply::NoError
                            && reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() == 200;
            reply->deleteLater();
            if (m_scanning && ok) {
                QString name, model, control, renderingControl;
                if (parseDescription(body, &name, &model, &control, &renderingControl)) {
                    registerDiscoveredTv("http://" + host + ":9197/dmr", name, model, control, renderingControl);
                    m_scanFoundAny = true;
                }
            }
            if (m_scanning) {
                if (m_scanQueue.isEmpty() && m_scanInFlight == 0)
                    finishScan(m_scanFoundAny);
                else
                    probeHosts();
            }
        });
    }
    if (m_scanning && m_scanQueue.isEmpty() && m_scanInFlight == 0)
        finishScan(m_scanFoundAny);
}

// --- stream detection -------------------------------------------------------

void Backend::detectStream() {
    // Following the players from here on: what they report next lands
    // through the watcher without another press, and what they are already
    // playing is their current stream. The /proc scan is the fallback for a
    // player with no MPRIS presence on the bus.
    startWatching();
    QString source = m_watcher ? m_watcher->currentUrl() : QString();
    const QString title = m_watcher ? m_watcher->currentTitle() : QString();
    if (source.isEmpty())
        source = detectStreamInProc(QStringLiteral("/proc"));
    if (source.isEmpty()) {
        m_detectedSource.clear();
        m_streamDetected = false;
        m_sourceLabel.clear();
        emit sourceChanged();
        setState(State::Error, -3);
        return;
    }
    applyDetectedStream(source, title, false);
}

bool Backend::applyDetectedStream(const QString &rawSource, const QString &title, bool allowAutoCast) {
    QString source = rawSource.trimmed();
    if (source.startsWith(QStringLiteral("file://"))) {
        // MPRIS reports local media as a file URL; from here it is a path,
        // served like one the /proc scan found.
        source = QUrl(source).toLocalFile();
        if (source.isEmpty())
            return false;
    }
    if (source.isEmpty())
        return false;

    const bool isHttp = source.startsWith("http");
    const QString shownTitle = title.simplified();
    if (source == m_detectedSource) {
        // The player re-announcing the stream already showing changes
        // nothing beyond learning what it calls it.
        if (isHttp && !shownTitle.isEmpty() && shownTitle != m_sourceLabel) {
            m_sourceLabel = shownTitle;
            emit sourceChanged();
        }
        return false;
    }
    if (isHttp && m_streamDetected && source == m_sourceUrl) {
        // Already the source, typed in or detected: remember it as the
        // detected stream so the next switch counts as new, and leave what
        // is showing (and possibly playing) alone.
        m_detectedSource = source;
        return false;
    }

    if (!isHttp) {
        // A local file: serve it here so the TV can reach it, exactly like
        // a Stremio localhost stream. A playlist file instead becomes the
        // queue (its first item the source). On failure serveFile has set
        // the error state; m_detectedSource stays unset so the next report
        // can adopt it.
        if (isPlaylistSource(source)) {
            const QList<History::RecentSource> items = playlistItemsFromFile(source);
            if (items.isEmpty()) {
                setState(State::Error, -25);
                return false;
            }
            if (!setQueue(items)) {
                setState(State::Error, -14);
                return false;
            }
        } else if (!serveFile(source)) {
            return false;
        }
        m_detectedSource = source;
        m_streamDetected = true;
        emit sourceChanged();
    } else if (isPlaylistSource(source)) {
        // A remote playlist a player reported (the field and the picker
        // reach the same expansion through cast()): fetch it, make it the
        // queue, and let the auto-cast check below its arrival cast it.
        // m_detectedSource marks the fetch in flight, so a re-announcement
        // of the same playlist does not fetch it twice.
        m_detectedSource = source;
        httpGet(QUrl(source), [this, source, allowAutoCast](bool ok, const QByteArray &body, int) {
            const QList<History::RecentSource> items = ok ? parsePlaylist(body, source) : QList<History::RecentSource>{};
            if (items.isEmpty()) {
                m_detectedSource.clear();
                setState(State::Error, -25);
                return;
            }
            if (!setQueue(items)) {
                m_detectedSource.clear();
                setState(State::Error, -14);
                return;
            }
            m_streamDetected = true;
            emit sourceChanged();
            if (allowAutoCast && m_autoCast && m_tvFound && !m_busy && !m_scanning)
                cast();
        });
        return true;
    } else {
        setSourceUrl(source);
        const QString fileName = QFileInfo(QUrl(source).path()).fileName();
        m_sourceLabel = !shownTitle.isEmpty() ? shownTitle
                                              : (fileName.contains('.') ? fileName : QString());
        m_streamDetected = true;
        m_detectedSource = source;
        emit sourceChanged();
    }

    if (m_state == State::Error && m_errorCode == -3)
        // A stream is playing after all; the "no stream" complaint is stale.
        setState(State::Ready);

    if (allowAutoCast && m_autoCast && m_tvFound && !m_busy && !m_scanning)
        cast();
    return true;
}

bool Backend::servingFile() const {
    return m_server && m_server->isServing();
}

QString Backend::servedSubtitleUrl() const {
    if (m_subtitlePath.isEmpty() || !servingFile())
        return {};
    if (m_sourceUrl != m_server->url())
        return {};
    if (!QFileInfo::exists(m_subtitlePath))
        return {};
    return m_server->subtitleUrl();
}

bool Backend::serveFile(const QString &path) {
    if (mediaKindForPath(path).isEmpty() || !QFileInfo::exists(path)) {
        setState(State::Error, 0);
        return false;
    }
    // A file takes the stable port and the TV from a screen cast: end the
    // capture first, so nothing is left feeding a stream nobody plays.
    if (m_screenCasting)
        teardownScreenCast();
    const QString subtitlePath = subtitlePathFor(path);
    if (!m_server->start(path, lanIpv4(), subtitlePath)) {
        setState(State::Error, 0);
        return false;
    }
    m_servedFilePath = path;
    m_subtitlePath = subtitlePath;
    setSourceUrl(m_server->url());
    m_sourceLabel = QFileInfo(path).fileName();
    emit sourceChanged();
    return true;
}

void Backend::castFile() {
    if (!m_picker) {
        setState(State::Error, -9);
        return;
    }
    m_picker->openMedia();
}

// --- screen cast --------------------------------------------------------------

void Backend::castScreen() {
    if (m_busy || m_screenCasting)
        return;
    if (m_descriptionUrl.isEmpty()) {
        setState(State::Error, -1);
        return;
    }
    if (!m_capturer || !m_encoder) {
        setState(State::Error, -24);
        return;
    }
    m_screenPending = true;
    setBusy(true);
    setState(State::SelectingScreen);
    m_capturer->requestScreen();
}

void Backend::startLiveCast(quint32 pipewireNodeId) {
    // The file server gives up the stable port first; an ephemeral one
    // would still work, but the TV's firewall rule names 18081.
    m_server->stop();
    m_servedFilePath.clear();
    m_subtitlePath.clear();
    if (!m_liveServer->start(lanIpv4())) {
        failScreenCast(-24);
        return;
    }
    m_liveUrl = m_liveServer->url();
    setScreenCasting(true);
    m_captureActive = false;
    setSourceUrl(m_liveUrl);
    m_sourceLabel = tr("Screen cast");
    emit sourceChanged();
    // Last: started() casts the live URL, and a failed() settles it as an
    // error. Both can fire synchronously in tests; the members above are
    // what they read.
    m_encoder->start(pipewireNodeId);
}

void Backend::teardownScreenCast() {
    m_captureActive = false;
    m_screenPending = false;
    if (m_encoder)
        m_encoder->stop();
    if (m_liveServer)
        m_liveServer->stop();
    if (m_capturer)
        m_capturer->releaseScreen();
    setScreenCasting(false);
}

void Backend::failScreenCast(int errorCode) {
    const bool wasPending = m_screenPending;
    teardownScreenCast();
    // The stream is gone whatever the TV still believes: closing the live
    // server ends its download, and the session must not be revived by the
    // watchdog replaying a dead URL.
    m_sessionActive = false;
    m_watchdogTimer->stop();
    setReconnecting(false);
    if (m_playing || m_paused) {
        m_playing = false;
        m_paused = false;
        emit playbackChanged();
    }
    setBusy(false);
    setState(State::Error, errorCode);
    if (wasPending)
        emit castFinished(false);
}

bool Backend::abortCastIfScreenDead() {
    if (!m_screenCasting || m_captureActive)
        return false;
    if (m_replayInProgress) {
        reconnectFailed();
    } else {
        setBusy(false);
        teardownScreenCast();
        setState(State::Error, -24);
    }
    emit castFinished(false);
    return true;
}

void Backend::setScreenCasting(bool casting) {
    if (m_screenCasting == casting)
        return;
    m_screenCasting = casting;
    emit screenCastingChanged();
}

void Backend::resolveWebPage(const QUrl &pageUrl) {
    const QString ytDlp = QStandardPaths::findExecutable("yt-dlp");
    if (ytDlp.isEmpty()) {
        if (m_replayInProgress) {
            reconnectFailed();
        } else {
            setBusy(false);
            setState(State::Error, -12);
        }
        emit castFinished(false);
        return;
    }
    auto *process = new QProcess(this);
    connect(process, &QProcess::finished, this, [this, process](int code, QProcess::ExitStatus status) {
        process->deleteLater();
        const QStringList lines = QString::fromUtf8(process->readAllStandardOutput()).split('\n');
        const QString resolved = lines.value(0).trimmed();
        if (code == 0 && status == QProcess::NormalExit && resolved.startsWith("http")) {
            setSourceUrl(resolved);
            startCast();
            return;
        }
        if (m_replayInProgress) {
            reconnectFailed();
        } else {
            setBusy(false);
            setState(State::Error, 0);
        }
        emit castFinished(false);
    });
    process->setProgram(ytDlp);
    process->setArguments(ytDlpArgs(pageUrl.toString()));
    process->start();
    if (!process->waitForStarted(5000)) {
        process->disconnect();
        delete process;
        if (m_replayInProgress) {
            reconnectFailed();
        } else {
            setBusy(false);
            setState(State::Error, -12);
        }
        emit castFinished(false);
    }
}

// --- transport ----------------------------------------------------------------

History::RecentSource Backend::snapshotSource() const {
    if (m_screenCasting) {
        // A live screen URL belongs to this cast only: recents would keep a
        // link whose stream ends with the cast, and converting it cannot
        // outlive the capture either.
        return {};
    }
    // A converted cast is served from a temp MP4 Beam made; what the user
    // asked for, and what history should remember, is still the original.
    if (!m_convertOutput.isEmpty() && !m_convertSource.url.isEmpty() && m_servedFilePath == m_convertOutput
        && servingFile() && m_sourceUrl == m_server->url())
        return m_convertSource;
    if (!m_servedFilePath.isEmpty() && servingFile() && m_sourceUrl == m_server->url())
        return {m_servedFilePath, QFileInfo(m_servedFilePath).fileName(), "file"};
    if (m_sourceUrl.startsWith("file://")) {
        const QString path = QUrl(m_sourceUrl).toLocalFile();
        return {path, QFileInfo(path).fileName(), "file"};
    }
    if (m_sourceUrl.startsWith('/'))
        return {m_sourceUrl, QFileInfo(m_sourceUrl).fileName(), "file"};
    QString label = m_sourceLabel;
    if (label.isEmpty()) {
        const QString fileName = QFileInfo(QUrl(m_sourceUrl).path()).fileName();
        if (fileName.contains('.'))
            label = fileName;
    }
    return {m_sourceUrl, label, "url"};
}

void Backend::captureCastSource() {
    // Remember what the user asked to cast, before serving a file rewrites
    // the URL to Beam's own server or yt-dlp resolves a web page to a direct
    // stream. The entry only reaches the recent list when Play succeeds.
    m_pendingSource = snapshotSource();
}

// --- conversion fallback --------------------------------------------------------
//
// The TV rejected a format it cannot decode. Converting is opt-in — it
// costs real CPU — so a rejection only offers it, in the same window, and
// the click converts the original source to an MP4 Beam serves itself from
// the same file server a cast file uses, then casts that.

void Backend::setConvertOffered(bool offered) {
    if (m_convertOffered == offered)
        return;
    m_convertOffered = offered;
    emit convertOfferedChanged();
}

void Backend::clearConvertOffer() {
    setConvertOffered(false);
}

void Backend::setConverting(bool converting) {
    if (m_converting == converting)
        return;
    m_converting = converting;
    emit convertingChanged();
}

void Backend::setConvertProgress(int percent) {
    const int clamped = percent < 0 ? -1 : qBound(0, percent, 100);
    if (m_convertProgress == clamped)
        return;
    m_convertProgress = clamped;
    emit convertProgressChanged();
    if (m_state == State::Converting)
        refreshStatus();
}

void Backend::removeConvertedFile() {
    if (!m_convertOutput.isEmpty()) {
        QFile::remove(m_convertOutput);
        m_convertOutput.clear();
    }
}

bool Backend::offerConversion() {
    if (m_converting)
        return false;
    // The source already is the converted MP4: converting it again cannot
    // change the answer, so a second rejection stays a plain failure.
    if (!m_convertOutput.isEmpty() && m_servedFilePath == m_convertOutput)
        return false;
    const History::RecentSource source = snapshotSource();
    if (source.url.isEmpty())
        return false;
    if (source.kind == "file" && !QFileInfo::exists(source.url))
        return false;
    if (source.kind == "url") {
        const QUrl url(source.url);
        if (!url.isValid() || !url.scheme().startsWith("http"))
            return false;
    }
    m_convertSource = source;
    setConvertOffered(true);
    return true;
}

bool Backend::offerConversionForError(int upnpErrorCode) {
    return isCodecRejection(upnpErrorCode) && offerConversion();
}

void Backend::convertToMp4() {
    if (m_converting || m_busy)
        return;
    if (m_convertSource.url.isEmpty())
        return;
    if (m_descriptionUrl.isEmpty()) {
        setState(State::Error, -1);
        return;
    }
    if (!m_transcoder || !m_transcoder->available()) {
        // The offer stays up: installing ffmpeg makes the same click work.
        setState(State::Error, -23);
        emit convertFinished(false);
        return;
    }
    // Converting supersedes any watchdog replay counting down for the
    // rejected stream: nothing may revive the original underneath it.
    m_watchdogTimer->stop();
    m_watchdogAttempts = 0;
    m_sessionActive = false;
    m_manualStop = true;
    setReconnecting(false);
    removeConvertedFile();
    m_convertOutput = QStandardPaths::writableLocation(QStandardPaths::TempLocation) + "/beam-convert-"
                      + QUuid::createUuid().toString(QUuid::WithoutBraces) + ".mp4";
    m_convertCancelled = false;
    clearConvertOffer();
    setConvertProgress(-1);
    setConverting(true);
    setBusy(true);
    setState(State::Converting);
    // The input is the source as asked for: a local path for a file, the
    // URL as-is for a stream (ffmpeg runs here, so a localhost Stremio URL
    // needs no rewrite to the LAN address the TV would use).
    m_transcoder->start(m_convertSource.url, m_convertOutput);
}

void Backend::cancelConvert() {
    if (!m_converting)
        return;
    // The transcoder's finished(false) lands in onConversionFinished(),
    // which drops the partial output and frees the window: cancelling
    // cannot leave the app waiting on a conversion nobody is running.
    m_convertCancelled = true;
    m_transcoder->cancel();
}

void Backend::onConversionFinished(bool ok) {
    if (!m_converting)
        return;
    const bool cancelled = m_convertCancelled;
    m_convertCancelled = false;
    setConverting(false);
    setBusy(false);
    setConvertProgress(-1);
    if (cancelled) {
        removeConvertedFile();
        m_convertSource = {};
        setState(State::Ready);
        emit convertFinished(false);
        return;
    }
    if (!ok || m_convertOutput.isEmpty() || !QFileInfo::exists(m_convertOutput)
        || QFileInfo(m_convertOutput).size() == 0) {
        removeConvertedFile();
        // Keep the offer: the same click retries once the cause is fixed.
        setConvertOffered(true);
        setState(State::Error, -22);
        emit convertFinished(false);
        return;
    }
    const QString label = m_convertSource.label;
    // Serving the conversion replaces the current item's source but not
    // the queue it belongs to.
    m_adoptingQueueItem = true;
    const bool served = serveFile(m_convertOutput);
    m_adoptingQueueItem = false;
    if (!served) {
        setConvertOffered(true);
        setState(State::Error, 0);
        emit convertFinished(false);
        return;
    }
    if (!label.isEmpty())
        setSourceLabel(label);
    emit convertFinished(true);
    // cast() snapshots the pending source through snapshotSource(), which
    // maps the served temp MP4 back to the original source for history.
    cast();
}

bool Backend::expandPlaylistForCast() {
    const QString source = m_sourceUrl.trimmed();
    if (source.startsWith("http://") || source.startsWith("https://")) {
        if (m_playlistDepth >= 3) {
            m_playlistDepth = 0;
            setState(State::Error, -25);
            emit castFinished(false);
            return true;
        }
        ++m_playlistDepth;
        setBusy(true);
        setState(State::Working);
        httpGet(QUrl(source), [this, source](bool ok, const QByteArray &body, int) {
            setBusy(false);
            const QList<History::RecentSource> items = ok ? parsePlaylist(body, source) : QList<History::RecentSource>{};
            if (items.isEmpty()) {
                m_playlistDepth = 0;
                setState(State::Error, -25);
                emit castFinished(false);
                return;
            }
            if (!setQueue(items)) {
                m_playlistDepth = 0;
                setState(State::Error, -14);
                emit castFinished(false);
                return;
            }
            // The depth stays counted across the re-entry below: a first
            // item that is itself a remote playlist expands again, and
            // only cast() reaching a playable source clears it.
            cast();
        });
        return true;
    }
    const QString path = source.startsWith("file://") ? QUrl(source).toLocalFile() : source;
    const QList<History::RecentSource> items = playlistItemsFromFile(path);
    if (items.isEmpty()) {
        setState(State::Error, -25);
        emit castFinished(false);
        return true;
    }
    if (!setQueue(items)) {
        setState(State::Error, -14);
        emit castFinished(false);
        return true;
    }
    return false;
}

void Backend::cast() {
    if (m_busy)
        return;
    if (m_screenCasting && m_sourceUrl != m_liveUrl)
        // Casting something that is not the live screen takes the TV (and
        // the stable port) over: end the capture cleanly first. The cast
        // the encoder's started() drives has the live URL as its source,
        // so it never lands here.
        teardownScreenCast();
    if (m_descriptionUrl.isEmpty()) {
        setState(State::Error, -1);
        return;
    }
    // A playlist source becomes the queue first; for a local playlist the
    // expansion already made its first item the source, so the cast falls
    // through to it, and for a remote one the fetch re-enters cast().
    if (isPlaylistSource(m_sourceUrl) && expandPlaylistForCast())
        return;
    if (!primaryIsSelected()) {
        const QList<TvTarget> extras = selectedExtraTvs();
        if (extras.isEmpty()) {
            setState(State::Error, -26);
            emit castFinished(false);
            return;
        }
        adoptDescription(extras.first().descriptionUrl, extras.first().name, extras.first().model,
                         extras.first().controlUrl);
        m_renderingControlUrl = extras.first().renderingControlUrl;
        if (extras.first().controlUrl.isEmpty())
            m_controlUrl.clear();
    }
    m_playlistDepth = 0;
    // A fresh cast supersedes any conversion offered for the last failure.
    clearConvertOffer();
    // ...and any resume the previous cast still owed the TV.
    clearResumePending();
    captureCastSource();
    if (m_sourceUrl.startsWith("file://")) {
        if (!serveFile(QUrl(m_sourceUrl).toLocalFile())) {
            m_pendingSource = {};
            emit castFinished(false);
            return;
        }
    } else if (m_sourceUrl.startsWith('/') && QFileInfo::exists(m_sourceUrl)) {
        if (!serveFile(m_sourceUrl)) {
            m_pendingSource = {};
            emit castFinished(false);
            return;
        }
    }
    const QUrl source(m_sourceUrl);
    if (!source.isValid() || (!source.scheme().startsWith("http"))) {
        m_pendingSource = {};
        setState(State::Error, -2);
        return;
    }
    // A fresh cast supersedes any pending replay of the previous stream.
    m_watchdogTimer->stop();
    m_manualStop = false;
    m_sessionActive = false;
    m_replayInProgress = false;
    m_watchdogAttempts = 0;
    setReconnecting(false);
    setBusy(true);
    setState(State::Working);
    if (m_controlUrl.isEmpty()) {
        fetchDescription(QUrl(m_descriptionUrl), [this](bool found) {
            if (!found) {
                markTvUnavailable(m_descriptionUrl);
                m_pendingSource = {};
                teardownScreenCast();
                setBusy(false);
                setState(State::Error, 0);
                emit castFinished(false);
                return;
            }
            startCast();
        });
    } else {
        startCast();
    }
}

void Backend::probeMime(const QUrl &url, const std::function<void(const QString &, const QString &)> &done) {
    // Asking the server what it is about to send — Stremio answers HEAD with
    // the container's Content-Type and its DLNA content features — is what
    // keeps the TV from answering error 714 on extensionless stream URLs.
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, "Beam/0.1.0");
    request.setRawHeader("GetContentFeatures.dlna.org", "1");
    request.setTransferTimeout(5000);
    QNetworkReply *reply = m_net->head(request);
    connect(reply, &QNetworkReply::finished, this, [reply, done] {
        QString mime = reply->header(QNetworkRequest::ContentTypeHeader).toString()
                           .split(';').value(0).trimmed().toLower();
        QString features = QString::fromUtf8(reply->rawHeader("contentFeatures.dlna.org")).trimmed();
        if (features.isEmpty())
            features = "*";
        reply->deleteLater();
        done(mime, features);
    });
}

void Backend::startCast() {
    const QUrl url(rewriteLocalhost(QUrl(m_sourceUrl), lanIpv4()));
    const QString title = m_sourceLabel.isEmpty() ? QFileInfo(url.path()).fileName() : m_sourceLabel;
    probeMime(url, [this, url, title](const QString &mime, const QString &features) {
        if (abortCastIfScreenDead())
            return;
        if (mime == "text/html" && m_resolveAttemptedUrl != m_sourceUrl) {
            // A web page (YouTube and friends), not a stream: resolve it to
            // the direct media URL with yt-dlp, then cast that instead.
            m_resolveAttemptedUrl = m_sourceUrl;
            resolveWebPage(QUrl(m_sourceUrl));
            return;
        }
        const QString metadata = didlMetadata(title, url, mime, features, servedSubtitleUrl());
        const QString inner = setUriInner(url, metadata);
        castToSelectedExtras(inner);
        soapCall("SetAVTransportURI", inner, [this](bool ok, const QByteArray &body, int) {
            if (abortCastIfScreenDead())
                return;
            if (!ok) {
                if (m_replayInProgress) {
                    reconnectFailed();
                } else {
                    setBusy(false);
                    const int error = upnpErrorCode(body);
                    setTargetStatus(m_descriptionUrl, targetFailureStatus(body));
                    // Offer before teardown: snapshotSource() still sees a
                    // live screen cast and declines to convert its URL.
                    offerConversionForError(error);
                    teardownScreenCast();
                    setState(State::Error, error);
                }
                emit castFinished(false);
                return;
            }
            playTransport(3);
        });
    });
}

void Backend::playTransport(int retriesLeft) {
    soapCall("Play", "<InstanceID>0</InstanceID><Speed>1</Speed>",
             [this, retriesLeft](bool ok, const QByteArray &body, int) {
                 const int error = upnpErrorCode(body);
                 if (ok || error == 701) {
                     // 701 is how Samsung answers Play while it transitions;
                     // the state refresh right after settles what is true.
                     const bool wasReplay = m_replayInProgress;
                     // The source as asked for, before serving or resolving
                     // rewrote the URL: the key its position saves under.
                     const QString castKey = !m_pendingSource.url.isEmpty() ? m_pendingSource.url
                                                                            : snapshotSource().url;
                     m_replayInProgress = false;
                     m_screenPending = false;
                     m_sessionActive = true;
                     m_manualStop = false;
                     m_playClock.restart();
                     ++m_playGeneration;
                     if (!m_pendingSource.url.isEmpty()) {
                         m_history.addSource(m_pendingSource);
                         m_pendingSource = {};
                         emit historyChanged();
                     }
                     m_castKey = castKey;
                     // A fresh cast of a source watched before owes the TV
                     // one best-effort seek back to where it got to; a
                     // watchdog replay is the same session recovering, not
                     // a recast, and never re-seeks.
                     if (!wasReplay && !castKey.isEmpty())
                         armResume(castKey);
                     else
                         clearResumePending();
                     setBusy(false);
                     m_playing = true;
                     m_paused = false;
                     setTargetStatus(m_descriptionUrl, tr("Playing on %1").arg(m_tvName));
                     emit playbackChanged();
                     // A new playback earns a fresh seek probe.
                     resetPlaybackDetails();
                     setState(State::Playing);
                     emit castFinished(true);
                     refreshState();
                     return;
                 }
                 if (retriesLeft > 1) {
                     QTimer::singleShot(1500, this, [this, retriesLeft] { playTransport(retriesLeft - 1); });
                     return;
                 }
                 if (m_replayInProgress) {
                     reconnectFailed();
                 } else {
                     setBusy(false);
                     setTargetStatus(m_descriptionUrl, targetFailureStatus(body));
                     // Offer before teardown, as in SetAVTransportURI above.
                     offerConversionForError(error);
                     teardownScreenCast();
                     setState(State::Error, error);
                 }
                 emit castFinished(false);
             });
}

void Backend::castToSelectedExtras(const QString &inner) {
    for (const TvTarget &tv : selectedExtraTvs())
        castToExtraTv(tv, inner);
}

void Backend::castToExtraTv(TvTarget tv, const QString &inner) {
    if (tv.controlUrl.isEmpty()) {
        fetchDiscoveredDescription(QUrl(tv.descriptionUrl), [this, tv, inner](bool ok) {
            if (!ok) {
                setTargetStatus(tv.descriptionUrl, targetFailureStatus({}));
                return;
            }
            if (TvTarget *fresh = findTarget(tv.descriptionUrl))
                castToExtraTv(*fresh, inner);
        });
        return;
    }
    soapCall(QStringLiteral("AVTransport"), tv.controlUrl, QStringLiteral("SetAVTransportURI"), inner,
             [this, tv](bool ok, const QByteArray &body, int) {
                 if (!ok) {
                     setTargetStatus(tv.descriptionUrl, targetFailureStatus(body));
                     return;
                 }
                 soapCall(QStringLiteral("AVTransport"), tv.controlUrl, QStringLiteral("Play"),
                          QStringLiteral("<InstanceID>0</InstanceID><Speed>1</Speed>"),
                          [this, tv](bool playOk, const QByteArray &playBody, int) {
                              const int error = upnpErrorCode(playBody);
                              const QString status = (playOk || error == 701) ? tr("Playing on %1").arg(tv.name)
                                                                                 : targetFailureStatus(playBody);
                              setTargetStatus(tv.descriptionUrl, status);
                          });
             });
}

void Backend::pauseToggle() {
    if (m_busy || m_controlUrl.isEmpty() || (!m_playing && !m_paused))
        return;
    const QString action = m_playing ? "Pause" : "Play";
    const QString inner = m_playing ? "<InstanceID>0</InstanceID>"
                                    : "<InstanceID>0</InstanceID><Speed>1</Speed>";
    setBusy(true);
    soapCall(action, inner, [this, action](bool ok, const QByteArray &body, int) {
        setBusy(false);
        if (!ok) {
            setTargetStatus(m_descriptionUrl, targetFailureStatus(body));
            setState(State::Error, upnpErrorCode(body));
            emit actionFinished(false);
            return;
        }
        setTargetStatus(m_descriptionUrl, action == "Pause" ? tr("Paused on %1").arg(m_tvName) : tr("Playing on %1").arg(m_tvName));
        refreshState();
        emit actionFinished(true);
    });
    pauseSelectedExtras(action);
}

void Backend::pauseSelectedExtras(const QString &action) {
    const QString inner =
        action == "Pause" ? QStringLiteral("<InstanceID>0</InstanceID>")
                          : QStringLiteral("<InstanceID>0</InstanceID><Speed>1</Speed>");
    for (const TvTarget &tv : selectedExtraTvs()) {
        if (tv.controlUrl.isEmpty())
            continue;
        soapCall(QStringLiteral("AVTransport"), tv.controlUrl, action, inner,
                 [this, tv, action](bool ok, const QByteArray &body, int) {
                     const QString status = ok ? (action == "Pause" ? tr("Paused on %1").arg(tv.name)
                                                                    : tr("Playing on %1").arg(tv.name))
                                               : targetFailureStatus(body);
                     setTargetStatus(tv.descriptionUrl, status);
                 });
    }
}

void Backend::stop() {
    if (m_watchdogTimer->isActive()) {
        // A manual stop during the retry window cancels the replay: the
        // user asked for silence, so nothing may revive the session.
        m_watchdogTimer->stop();
        m_sessionActive = false;
        m_manualStop = true;
        m_replayInProgress = false;
        m_watchdogAttempts = 0;
        setReconnecting(false);
        teardownScreenCast();
        m_castKey.clear();
        clearResumePending();
        stopSelectedExtras();
        m_playing = false;
        m_paused = false;
        setTargetStatus(m_descriptionUrl, tr("Stopped."));
        emit playbackChanged();
        setState(State::Stopped);
        emit actionFinished(true);
        return;
    }
    if (m_busy || m_controlUrl.isEmpty()) {
        emit actionFinished(false);
        return;
    }
    // Mark the intent before going async, so a state poll landing while the
    // stop is in flight can never mistake it for an unexpected stop.
    m_manualStop = true;
    m_sessionActive = false;
    m_replayInProgress = false;
    m_watchdogTimer->stop();
    m_watchdogAttempts = 0;
    setReconnecting(false);
    setBusy(true);
    stopSelectedExtras();
    stopTransport(2);
}

void Backend::stopTransport(int retriesLeft) {
    // A Samsung that was told to play answers the first Stop with a pause;
    // asking again lands on STOPPED, so a stop here may take two tries.
    soapCall("Stop", "<InstanceID>0</InstanceID>",
             [this, retriesLeft](bool, const QByteArray &, int) {
                 soapCall("GetTransportInfo", "<InstanceID>0</InstanceID>",
                          [this, retriesLeft](bool ok, const QByteArray &body, int) {
                              const QString state = transportStateFromXml(body);
                              if (ok && retriesLeft > 0 && state.contains("PAUSED")) {
                                  stopTransport(retriesLeft - 1);
                                  return;
                              }
                              setBusy(false);
                              m_playing = false;
                              m_paused = false;
                              setTargetStatus(m_descriptionUrl, tr("Stopped."));
                              m_watchdogAttempts = 0;
                              setReconnecting(false);
                              teardownScreenCast();
                              m_castKey.clear();
                              clearResumePending();
                              emit playbackChanged();
                              resetPlaybackDetails();
                              setState(State::Stopped);
                              emit actionFinished(true);
                          });
             });
}

void Backend::stopSelectedExtras() {
    for (const TvTarget &tv : selectedExtraTvs()) {
        if (!tv.controlUrl.isEmpty())
            stopExtraTv(tv);
    }
}

void Backend::stopExtraTv(TvTarget tv) {
    const ReplyCallback settled = [this, tv](bool ok, const QByteArray &body, int) {
        setTargetStatus(tv.descriptionUrl, ok ? tr("Stopped.") : targetFailureStatus(body));
    };
    soapCall(QStringLiteral("AVTransport"), tv.controlUrl, QStringLiteral("Stop"),
             QStringLiteral("<InstanceID>0</InstanceID>"), [this, tv, settled](bool, const QByteArray &, int) {
                 soapCall(QStringLiteral("AVTransport"), tv.controlUrl, QStringLiteral("GetTransportInfo"),
                          QStringLiteral("<InstanceID>0</InstanceID>"),
                          [this, tv, settled](bool ok, const QByteArray &body, int) {
                              if (ok && transportStateFromXml(body).contains("PAUSED")) {
                                  soapCall(QStringLiteral("AVTransport"), tv.controlUrl, QStringLiteral("Stop"),
                                           QStringLiteral("<InstanceID>0</InstanceID>"), settled);
                                  return;
                              }
                              settled(ok, body, 0);
                          });
             });
}

void Backend::applyVolume(int volume, bool available) {
    const int clamped = qBound(0, volume, 100);
    const bool changed = clamped != m_volume || available != m_volumeAvailable;
    m_volume = clamped;
    setVolumeAvailable(available);
    if (changed)
        emit volumeChanged();
}

void Backend::setVolumeAvailable(bool available) {
    if (m_volumeAvailable == available)
        return;
    m_volumeAvailable = available;
    emit volumeAvailableChanged();
}

void Backend::applyMuted(bool muted) {
    if (m_muted == muted)
        return;
    m_muted = muted;
    emit mutedChanged();
}

void Backend::applyPosition(int relSeconds, int durationSeconds) {
    const int rel = qMax(0, relSeconds);
    const int duration = qMax(0, durationSeconds);
    if (rel == m_positionSeconds && duration == m_durationSeconds)
        return;
    m_positionSeconds = rel;
    m_durationSeconds = duration;
    persistPosition();
    emit positionChanged();
}

QString Backend::playbackPositionKey() const {
    if (m_screenCasting)
        return {};
    if (!m_castKey.isEmpty())
        return m_castKey;
    return snapshotSource().url;
}

void Backend::persistPosition() {
    // While a resume seek is still owed, the TV's opening position (the
    // start) must not overwrite the saved one it is about to be offered.
    if (m_resumePending || (!m_playing && !m_paused))
        return;
    if (m_positionSeconds <= 0)
        return;
    const QString key = playbackPositionKey();
    if (key.isEmpty())
        return;
    if (m_durationSeconds > 0 && m_positionSeconds >= m_durationSeconds) {
        // Watched to the end: nothing left to resume.
        m_history.clearPosition(key);
        return;
    }
    int duration = m_durationSeconds;
    if (duration == 0) {
        // Keep the last duration the TV reported for this source, so a poll
        // that cannot report one does not erase the stale check's baseline.
        duration = m_history.positionFor(key).durationSeconds;
    }
    m_history.savePosition({key, m_positionSeconds, duration});
}

void Backend::armResume(const QString &key) {
    const History::PlaybackPosition saved = m_history.positionFor(key);
    if (saved.url.isEmpty() || saved.positionSeconds <= 0) {
        clearResumePending();
        return;
    }
    m_resumePending = true;
    m_resumeKey = key;
    m_resumeSeconds = saved.positionSeconds;
    m_resumeDurationSeconds = saved.durationSeconds;
    m_resumeAttempts = 0;
}

void Backend::clearResumePending() {
    m_resumePending = false;
    m_resumeKey.clear();
    m_resumeSeconds = 0;
    m_resumeDurationSeconds = 0;
    m_resumeAttempts = 0;
}

void Backend::probeSeekIfNeeded(const std::function<void()> &done) {
    // Learn whether this renderer seeks by seeking to where it already is:
    // harmless when it accepts, and the error is the only way a refusing TV
    // says so before anyone drags. Probing while paused or playing only; a
    // live stream with no duration has nothing to drag to.
    if (m_seekState == SeekState::Unknown && m_durationSeconds > 0 && (m_playing || m_paused))
        seekInternal(m_positionSeconds, true, [done](bool) { done(); });
    else
        done();
}

void Backend::setSeekState(SeekState seekState) {
    const bool was = seekSupported();
    m_seekState = seekState;
    if (seekSupported() != was)
        emit seekSupportedChanged();
}

void Backend::resetSeekProbe() {
    m_seekProbeAttempts = 0;
    setSeekState(SeekState::Unknown);
}

void Backend::resetPlaybackDetails() {
    applyPosition(0, 0);
    resetSeekProbe();
}

void Backend::setVolume(int volume) {
    if (m_busy || m_renderingControlUrl.isEmpty()) {
        emit actionFinished(false);
        return;
    }
    const int clamped = qBound(0, volume, 100);
    setBusy(true);
    soapCall(QStringLiteral("RenderingControl"), m_renderingControlUrl, QStringLiteral("SetVolume"),
             "<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredVolume>" + QString::number(clamped)
                 + "</DesiredVolume>",
             [this, clamped](bool ok, const QByteArray &, int) {
                 setBusy(false);
                 if (ok) {
                     applyVolume(clamped, true);
                     emit actionFinished(true);
                 } else {
                     // Re-emit so a slider the user just dragged snaps back
                     // to the volume the TV actually has.
                     emit volumeChanged();
                     emit actionFinished(false);
                 }
             });
}

void Backend::setMuted(bool muted) {
    if (m_busy || m_renderingControlUrl.isEmpty()) {
        emit actionFinished(false);
        return;
    }
    setBusy(true);
    soapCall(QStringLiteral("RenderingControl"), m_renderingControlUrl, QStringLiteral("SetMute"),
             "<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredMute>"
                 + (muted ? QStringLiteral("1") : QStringLiteral("0")) + "</DesiredMute>",
             [this, muted](bool ok, const QByteArray &, int) {
                 setBusy(false);
                 if (ok) {
                     setVolumeAvailable(true);
                     applyMuted(muted);
                     emit actionFinished(true);
                 } else {
                     emit mutedChanged();
                     emit actionFinished(false);
                 }
             });
}

void Backend::seekTo(int seconds) {
    if (m_busy || m_controlUrl.isEmpty()) {
        emit actionFinished(false);
        return;
    }
    seekInternal(seconds, false, [this](bool ok) { emit actionFinished(ok); });
}

void Backend::seekInternal(int seconds, bool probe, const std::function<void(bool)> &done) {
    if (m_controlUrl.isEmpty()) {
        done(false);
        return;
    }
    int clamped = qMax(0, seconds);
    if (m_durationSeconds > 0)
        clamped = qMin(clamped, m_durationSeconds);
    if (probe) {
        ++m_seekProbeAttempts;
        setSeekState(SeekState::Probing);
    } else {
        setBusy(true);
    }
    const QString inner = "<InstanceID>0</InstanceID><Unit>REL_TIME</Unit><Target>" + secondsToHms(clamped)
                          + "</Target>";
    soapCall(QStringLiteral("Seek"), inner,
             [this, clamped, probe, done](bool ok, const QByteArray &body, int) {
                 if (!probe)
                     setBusy(false);
                 if (ok) {
                     setSeekState(SeekState::Supported);
                     applyPosition(clamped, m_durationSeconds);
                     if (!probe) {
                         // An explicit seek is the viewer taking over from
                         // the saved position, resume included; seeking
                         // back to the start means watching from there, so
                         // the saved spot is spent.
                         clearResumePending();
                         if (clamped == 0)
                             m_history.clearPosition(playbackPositionKey());
                     }
                 } else {
                     // A refusal settles it: the Samsung UN43NU7100 answers
                     // Seek with an error, and from here the progress bar
                     // shows the position without ever offering a drag. A
                     // 701 (transitioning) probe is retried on the next poll.
                     const int error = upnpErrorCode(body);
                     if (probe && error == 701 && m_seekProbeAttempts < 3)
                         setSeekState(SeekState::Unknown);
                     else
                         setSeekState(SeekState::Unsupported);
                     emit positionChanged();
                 }
                 done(ok);
             },
             10000);
}

void Backend::fetchPositionInfo(const std::function<void()> &done) {
    if (m_controlUrl.isEmpty()) {
        done();
        return;
    }
    const int generation = m_playGeneration;
    soapCall(QStringLiteral("AVTransport"), m_controlUrl, QStringLiteral("GetPositionInfo"),
             QStringLiteral("<InstanceID>0</InstanceID>"),
             [this, done, generation](bool ok, const QByteArray &body, int) {
                 // A Play that landed while this answer was in flight (the
                 // queue advancing on the very poll that asked) makes the
                 // position the previous item's; applying it to the new
                 // one could read as its end. A changed generation drops it.
                 if (ok && generation == m_playGeneration) {
                     int rel = -1, duration = -1;
                     if (positionInfoFromXml(body, &rel, &duration))
                         applyPosition(rel >= 0 ? rel : m_positionSeconds, duration >= 0 ? duration : 0);
                 }
                 // A Play that landed while this answer was in flight (the
                 // queue advancing on the very poll that asked) makes the
                 // rest of this poll stale: the new playback settles its own
                 // resume and seek probe on its next poll.
                 if (generation != m_playGeneration) {
                     done();
                     return;
                 }
                 // A fresh cast of a previously watched source first gets
                 // its one best-effort seek back to the saved position,
                 // settled against the duration this playback reports: a
                 // refusal (the Samsung refuses Seek outright) or a stale
                 // position drops the saved one and the cast simply plays
                 // from the start. Only a 701 answer, still transitioning,
                 // is retried on the next poll.
                 if (m_resumePending && !ok) {
                     done();
                     return;
                 }
                 if (m_resumePending && (m_playing || m_paused)) {
                     const ResumeAction action = resumeAction(m_resumeSeconds, m_resumeDurationSeconds,
                                                              m_positionSeconds, m_durationSeconds);
                     if (action != ResumeAction::Seek) {
                         const QString key = m_resumeKey;
                         clearResumePending();
                         if (action == ResumeAction::Discard)
                             m_history.clearPosition(key);
                         // This poll's save was held back while the resume
                         // was pending; settle it now that it is not, so a
                         // paused-at position still becomes the saved one.
                         persistPosition();
                         probeSeekIfNeeded(done);
                         return;
                     }
                     ++m_resumeAttempts;
                     const int target = m_durationSeconds > 0 ? qMin(m_resumeSeconds, m_durationSeconds)
                                                              : m_resumeSeconds;
                     const QString inner = "<InstanceID>0</InstanceID><Unit>REL_TIME</Unit><Target>"
                                           + secondsToHms(target) + "</Target>";
                     soapCall(QStringLiteral("Seek"), inner,
                              [this, done, target](bool seekOk, const QByteArray &seekBody, int) {
                                  if (seekOk) {
                                      setSeekState(SeekState::Supported);
                                      applyPosition(target, m_durationSeconds);
                                      clearResumePending();
                                      done();
                                      return;
                                  }
                                  if (upnpErrorCode(seekBody) == 701 && m_resumeAttempts < 3) {
                                      setSeekState(SeekState::Unknown);
                                      done();
                                      return;
                                  }
                                  const QString key = m_resumeKey;
                                  clearResumePending();
                                  m_history.clearPosition(key);
                                  setSeekState(SeekState::Unsupported);
                                  emit positionChanged();
                                  done();
                              },
                              10000);
                     return;
                 }
                 if (m_resumePending)
                     // Playback already ended again; the saved position
                     // stays for the next fresh cast to settle.
                     clearResumePending();
                 probeSeekIfNeeded(done);
             },
             5000);
}

void Backend::fetchVolumeState(const std::function<void()> &done) {
    if (m_renderingControlUrl.isEmpty()) {
        done();
        return;
    }
    soapCall(QStringLiteral("RenderingControl"), m_renderingControlUrl, QStringLiteral("GetVolume"),
             QStringLiteral("<InstanceID>0</InstanceID><Channel>Master</Channel>"),
             [this, done](bool ok, const QByteArray &body, int) {
                 const int volume = ok ? volumeFromXml(body) : -1;
                 const bool volumeOk = volume >= 0;
                 if (volumeOk)
                     applyVolume(volume, true);
                 soapCall(QStringLiteral("RenderingControl"), m_renderingControlUrl, QStringLiteral("GetMute"),
                          QStringLiteral("<InstanceID>0</InstanceID><Channel>Master</Channel>"),
                          [this, done, volumeOk](bool muteOkReply, const QByteArray &muteBody, int) {
                              const int mute = muteOkReply ? muteFromXml(muteBody) : -1;
                              if (mute >= 0) {
                                  setVolumeAvailable(true);
                                  applyMuted(mute == 1);
                              } else if (volumeOk) {
                                  setVolumeAvailable(true);
                              }
                              done();
                          },
                          5000);
             },
             5000);
}

void Backend::refreshState() {
    if (m_controlUrl.isEmpty())
        return;
    if (m_refreshInFlight) {
        // A poll landing mid-refresh used to be dropped; with position and
        // volume chained onto the refresh it would also drop the watchdog's
        // one manual poll. Queue it instead so it runs right after.
        m_refreshPending = true;
        return;
    }
    m_refreshInFlight = true;
    soapCall("GetTransportInfo", "<InstanceID>0</InstanceID>",
             [this](bool ok, const QByteArray &body, int) {
                 const bool watchdogArmed = m_sessionActive && !m_manualStop && !m_busy
                                            && !m_watchdogTimer->isActive();
                 if (!ok) {
                     // The TV stopped answering mid-session (closed player,
                     // dropped network): same unexpected-stop handling.
                     if (watchdogArmed && (m_playing || m_paused)) {
                         m_playing = false;
                         m_paused = false;
                         emit playbackChanged();
                         scheduleReconnect();
                     }
                     m_refreshInFlight = false;
                     if (m_refreshPending) {
                         m_refreshPending = false;
                         refreshState();
                     }
                     return;
                 }
                 if (m_screenCasting && !m_captureActive) {
                     // The encoder died under a poll already in flight:
                     // the TV believing PLAYING must not resurrect a cast
                     // whose stream is gone. Settle it as the failure it
                     // is and drop the queued refresh with it.
                     m_refreshInFlight = false;
                     m_refreshPending = false;
                     failScreenCast(-24);
                     return;
                 }
                 const QString state = transportStateFromXml(body);
                 if (state == "PLAYING" || state == "TRANSITIONING") {
                     // Playback confirmed again: the next drop is a new
                     // incident and gets fresh tries, and any replay still
                     // counting down is called off.
                     m_watchdogTimer->stop();
                     m_watchdogAttempts = 0;
                     setReconnecting(false);
                     // Playback is alive, so an early-stop conversion
                     // offer has been answered by the stream itself.
                     clearConvertOffer();
                     if (!m_playing || m_paused) {
                         m_playing = true;
                         m_paused = false;
                         emit playbackChanged();
                     }
                     setTargetStatus(m_descriptionUrl, tr("Playing on %1").arg(m_tvName));
                     setState(State::Playing);
                 } else if (state.startsWith("PAUSED")) {
                     m_watchdogTimer->stop();
                     m_watchdogAttempts = 0;
                     setReconnecting(false);
                     if (!m_paused) {
                         m_playing = false;
                         m_paused = true;
                         emit playbackChanged();
                     }
                     setTargetStatus(m_descriptionUrl, tr("Paused on %1").arg(m_tvName));
                     setState(State::Paused);
                 } else if (state == "STOPPED" || state == "NO_MEDIA_PRESENT") {
                     if (m_playing || m_paused) {
                         const qint64 elapsedMs = m_playClock.isValid() ? m_playClock.elapsed() : -1;
                         const bool stoppedEarly =
                             m_sessionActive && !m_manualStop
                             && stoppedRightAfterPlay(elapsedMs, m_positionSeconds);
                         // With a queue showing, a stop at the item's end is
                         // the item finishing, not a drop: advance (or end
                         // the queue) instead of offering a conversion or
                         // replaying the item that just played through.
                         // Decided before resetPlaybackDetails zeroes the
                         // position and duration it reads.
                         const bool itemEnded =
                             m_playing && m_sessionActive && !m_manualStop && !m_busy && !m_queue.isEmpty()
                             && playlistItemEnded(m_positionSeconds, m_durationSeconds, elapsedMs);
                         m_playing = false;
                         m_paused = false;
                         emit playbackChanged();
                         resetPlaybackDetails();
                         m_castKey.clear();
                         clearResumePending();
                         if (itemEnded) {
                             advanceQueue();
                         } else {
                             if (stoppedEarly)
                                 // Accepted at Play, dead within seconds at the
                                 // start: likely a codec the TV cannot decode.
                                 // Offer the conversion, but let the watchdog
                                 // replay below run anyway — a transient drop
                                 // right after Play recovers the same way, and
                                 // a confirmed PLAYING poll clears the offer.
                                 offerConversion();
                             if (watchdogArmed)
                                 scheduleReconnect();
                             else
                                 setState(State::Stopped);
                         }
                     }
                 }
                 // Position and volume ride along with the transport poll, so
                 // one refresh settles everything the window and CLI report.
                 fetchPositionInfo([this] {
                     fetchVolumeState([this] {
                         m_refreshInFlight = false;
                         emit actionFinished(true);
                         if (m_refreshPending) {
                             m_refreshPending = false;
                             refreshState();
                         }
                     });
                 });
             });
}
