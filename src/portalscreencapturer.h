#pragma once

#include <QDBusArgument>
#include <QVariantMap>

#include "screencapturer.h"

class QDBusPendingCallWatcher;

// One stream the screencast portal hands back at Start: the PipeWire node to
// read, plus what the backend recorded about it (position, size). Registered
// with Qt's D-Bus meta-types so a response's "streams" result demarshals
// straight into a ScreenStreams, the same way portalfilepicker registers its
// filter types.
struct ScreenStream {
    uint nodeId = 0;
    QVariantMap properties;
};
using ScreenStreams = QList<ScreenStream>;

QDBusArgument &operator<<(QDBusArgument &argument, const ScreenStream &stream);
const QDBusArgument &operator>>(const QDBusArgument &argument, ScreenStream &stream);

// The XDG desktop portal's ScreenCast interface, walked step by step
// (CreateSession, SelectSources, Start) exactly as the file picker walks
// FileChooser: subscribe to each request's Response at the path its
// handle_token predicts before calling, so no reply slips past. The picker
// the portal shows is the "selector"; cancelling it is a cancelled(), asking
// for anything else going wrong is a failed().
class PortalScreenCapturer : public ScreenCapturer {
    Q_OBJECT

public:
    explicit PortalScreenCapturer(QObject *parent = nullptr);
    ~PortalScreenCapturer() override;

    void requestScreen() override;
    void releaseScreen() override;

    // The first stream's PipeWire node, or 0 when the value carries none.
    static uint nodeIdFromStreams(const QVariant &streams);

private slots:
    void handleResponse(uint response, const QVariantMap &results);
    void handleSessionClosed();

private:
    enum class Step {
        Idle,
        Creating,
        Selecting,
        Starting,
        Active
    };

    void advanceToSelecting();
    void advanceToStarting();
    void listenForResponse(Step step, const QString &token);
    void watchCall(QDBusPendingCallWatcher *watcher, Step step, int generation, bool replyIsRequestPath);
    void clearPending();
    // Best-effort Close of the pending portal request and of the session,
    // if there are ones. Sent directly rather than through QDBusInterface,
    // whose constructor can block on Introspect while shutting down.
    void closePendingRequest();
    void closeSession();
    void fail(const QString &message);
    void cancel();

    Step m_step = Step::Idle;
    QString m_pendingPath;
    QString m_sessionPath;
    QDBusPendingCallWatcher *m_pendingWatcher = nullptr;
    // Bumped per request, so a late reply for a replaced request is ignored.
    int m_generation = 0;
};
