#include "portalscreencapturer.h"

#include <QCoreApplication>
#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QRandomGenerator>

namespace {

void registerStreamTypes() {
    static const bool registered = [] {
        qDBusRegisterMetaType<ScreenStream>();
        qDBusRegisterMetaType<ScreenStreams>();
        return true;
    }();
    Q_UNUSED(registered);
}

QString portalToken() {
    return QStringLiteral("beam_%1").arg(QRandomGenerator::global()->generate());
}

QDBusInterface portalInterface() {
    return QDBusInterface(QStringLiteral("org.freedesktop.portal.Desktop"),
                          QStringLiteral("/org/freedesktop/portal/desktop"),
                          QStringLiteral("org.freedesktop.portal.ScreenCast"),
                          QDBusConnection::sessionBus());
}

// The request path a handle_token predicts, derived from our own unique bus
// name the way the portal derives it.
QString predictedPath(const QString &token) {
    QString sender = QDBusConnection::sessionBus().baseService().mid(1);
    sender.replace(QLatin1Char('.'), QLatin1Char('_'));
    return QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2").arg(sender, token);
}

void sendPortalCall(const QString &path, const QString &interface, const QString &method) {
    QDBusConnection::sessionBus().send(QDBusMessage::createMethodCall(
        QStringLiteral("org.freedesktop.portal.Desktop"), path, interface, method));
}

} // namespace

QDBusArgument &operator<<(QDBusArgument &argument, const ScreenStream &stream) {
    argument.beginStructure();
    argument << stream.nodeId << stream.properties;
    argument.endStructure();
    return argument;
}

const QDBusArgument &operator>>(const QDBusArgument &argument, ScreenStream &stream) {
    argument.beginStructure();
    argument >> stream.nodeId >> stream.properties;
    argument.endStructure();
    return argument;
}

PortalScreenCapturer::PortalScreenCapturer(QObject *parent) : ScreenCapturer(parent) {
    registerStreamTypes();
}

PortalScreenCapturer::~PortalScreenCapturer() {
    releaseScreen();
}

uint PortalScreenCapturer::nodeIdFromStreams(const QVariant &streams) {
    registerStreamTypes();
    if (!streams.isValid())
        return 0;
    for (const ScreenStream &stream : streams.value<ScreenStreams>()) {
        if (stream.nodeId != 0)
            return stream.nodeId;
    }
    return 0;
}

void PortalScreenCapturer::requestScreen() {
    // A request still in flight must not wedge the new one behind it: close
    // the stuck session best-effort and start over, like the file picker.
    if (m_step != Step::Idle)
        releaseScreen();

    if (!portalInterface().isValid()) {
        emit failed(tr("The XDG desktop portal screencast is not available."));
        return;
    }

    const QString sessionToken = portalToken();
    const QString handleToken = portalToken();
    QVariantMap options;
    options.insert(QStringLiteral("parent_window"), QString());
    options.insert(QStringLiteral("session_handle_token"), sessionToken);
    options.insert(QStringLiteral("handle_token"), handleToken);

    listenForResponse(Step::Creating, handleToken);
    if (m_step != Step::Creating)
        return;
    auto *watcher = new QDBusPendingCallWatcher(portalInterface().asyncCall(QStringLiteral("CreateSession"), options), this);
    watchCall(watcher, Step::Creating, m_generation, false);
}

void PortalScreenCapturer::releaseScreen() {
    ++m_generation;
    closePendingRequest();
    clearPending();
    closeSession();
    m_step = Step::Idle;
}

void PortalScreenCapturer::listenForResponse(Step step, const QString &token) {
    clearPending();
    m_pendingPath = predictedPath(token);
    const bool listening = QDBusConnection::sessionBus().connect(
        QStringLiteral("org.freedesktop.portal.Desktop"), m_pendingPath,
        QStringLiteral("org.freedesktop.portal.Request"), QStringLiteral("Response"), this,
        SLOT(handleResponse(uint, QVariantMap)));
    if (!listening) {
        clearPending();
        m_step = Step::Idle;
        emit failed(tr("Could not listen for the portal screencast response."));
        return;
    }
    m_step = step;
}

void PortalScreenCapturer::watchCall(QDBusPendingCallWatcher *watcher, Step step, int generation,
                                     bool replyIsRequestPath) {
    m_pendingWatcher = watcher;
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, watcher, step, generation, replyIsRequestPath] {
                QDBusPendingReply<QDBusObjectPath> reply = *watcher;
                watcher->deleteLater();
                if (m_pendingWatcher == watcher)
                    m_pendingWatcher = nullptr;
                // Superseded by a newer request, or a response may already
                // have been handled while the reply was in flight.
                if (generation != m_generation || m_step != step)
                    return;
                if (reply.isError()) {
                    fail(tr("The portal screencast failed: %1").arg(reply.error().message()));
                    return;
                }
                const QString actualPath = reply.value().path();
                if (replyIsRequestPath && actualPath != m_pendingPath) {
                    // Old portal versions can hand back a different request
                    // path than the handle_token predicts; move the
                    // subscription over if so.
                    QDBusConnection::sessionBus().disconnect(
                        QStringLiteral("org.freedesktop.portal.Desktop"), m_pendingPath,
                        QStringLiteral("org.freedesktop.portal.Request"), QStringLiteral("Response"), this,
                        SLOT(handleResponse(uint, QVariantMap)));
                    m_pendingPath = actualPath;
                    if (!QDBusConnection::sessionBus().connect(
                            QStringLiteral("org.freedesktop.portal.Desktop"), m_pendingPath,
                            QStringLiteral("org.freedesktop.portal.Request"), QStringLiteral("Response"), this,
                            SLOT(handleResponse(uint, QVariantMap)))) {
                        fail(tr("Could not listen for the portal screencast response."));
                        return;
                    }
                }
                if (step == Step::Creating) {
                    m_sessionPath = actualPath;
                    advanceToSelecting();
                    return;
                }
                if (step == Step::Selecting)
                    advanceToStarting();
            });
}

void PortalScreenCapturer::advanceToSelecting() {
    const QString handleToken = portalToken();
    QVariantMap options;
    // 1 (monitor) | 2 (window): the picker offers either, one at a time.
    options.insert(QStringLiteral("types"), 3u);
    options.insert(QStringLiteral("multiple"), false);
    options.insert(QStringLiteral("handle_token"), handleToken);

    listenForResponse(Step::Selecting, handleToken);
    if (m_step != Step::Selecting)
        return;
    auto *watcher = new QDBusPendingCallWatcher(
        portalInterface().asyncCall(QStringLiteral("SelectSources"), QDBusObjectPath(m_sessionPath), options), this);
    watchCall(watcher, Step::Selecting, m_generation, true);
}

void PortalScreenCapturer::advanceToStarting() {
    const QString handleToken = portalToken();
    QVariantMap options;
    options.insert(QStringLiteral("handle_token"), handleToken);

    listenForResponse(Step::Starting, handleToken);
    if (m_step != Step::Starting)
        return;
    auto *watcher = new QDBusPendingCallWatcher(
        portalInterface().asyncCall(QStringLiteral("Start"), QDBusObjectPath(m_sessionPath), QString(), options),
        this);
    watchCall(watcher, Step::Starting, m_generation, true);
}

void PortalScreenCapturer::handleResponse(uint response, const QVariantMap &results) {
    const Step step = m_step;
    clearPending();
    if (step == Step::Idle)
        return;
    if (response == 1) {
        cancel();
        return;
    }
    if (response != 0) {
        fail(tr("The portal screencast failed: %1").arg(response));
        return;
    }
    if (step != Step::Starting)
        // Creating and Selecting settle on their call replies, not here:
        // their Responses carry no streams, and the reply watcher is what
        // advances the walk. Touching the step here could clobber an
        // advance the watcher already made.
        return;
    const uint nodeId = nodeIdFromStreams(results.value(QStringLiteral("streams")));
    if (nodeId == 0) {
        fail(tr("The portal screencast returned no stream."));
        return;
    }
    m_step = Step::Active;
    QDBusConnection::sessionBus().connect(QStringLiteral("org.freedesktop.portal.Desktop"), m_sessionPath,
                                          QStringLiteral("org.freedesktop.portal.Session"), QStringLiteral("Closed"),
                                          this, SLOT(handleSessionClosed()));
    emit screenSelected(nodeId);
}

void PortalScreenCapturer::handleSessionClosed() {
    // The portal ended the share itself (the user stopped it from the
    // portal's own indicator, the backend went away). Report it like any
    // other capture failure so the cast tears down instead of hanging.
    if (m_step != Step::Active)
        return;
    m_sessionPath.clear();
    m_step = Step::Idle;
    emit failed(tr("The portal screencast session ended."));
}

void PortalScreenCapturer::fail(const QString &message) {
    clearPending();
    closeSession();
    m_step = Step::Idle;
    emit failed(message);
}

void PortalScreenCapturer::cancel() {
    clearPending();
    closeSession();
    m_step = Step::Idle;
    emit cancelled();
}

void PortalScreenCapturer::clearPending() {
    if (m_pendingWatcher) {
        m_pendingWatcher->deleteLater();
        m_pendingWatcher = nullptr;
    }
    if (!m_pendingPath.isEmpty()) {
        QDBusConnection::sessionBus().disconnect(
            QStringLiteral("org.freedesktop.portal.Desktop"), m_pendingPath,
            QStringLiteral("org.freedesktop.portal.Request"), QStringLiteral("Response"), this,
            SLOT(handleResponse(uint, QVariantMap)));
    }
    m_pendingPath.clear();
}

void PortalScreenCapturer::closePendingRequest() {
    if (!m_pendingPath.isEmpty())
        sendPortalCall(m_pendingPath, QStringLiteral("org.freedesktop.portal.Request"), QStringLiteral("Close"));
}

void PortalScreenCapturer::closeSession() {
    if (m_sessionPath.isEmpty())
        return;
    QDBusConnection::sessionBus().disconnect(QStringLiteral("org.freedesktop.portal.Desktop"), m_sessionPath,
                                             QStringLiteral("org.freedesktop.portal.Session"), QStringLiteral("Closed"),
                                             this, SLOT(handleSessionClosed()));
    sendPortalCall(m_sessionPath, QStringLiteral("org.freedesktop.portal.Session"), QStringLiteral("Close"));
    m_sessionPath.clear();
}
