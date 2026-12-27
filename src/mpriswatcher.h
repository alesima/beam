#pragma once

#include <QObject>
#include <QString>

// The media players Beam follows, narrowed to the one fact it needs: the
// stream a player is on now. The D-Bus implementation lives in
// dbusmpriswatcher.{h,cpp}; tests inject a fake that just plays streams.
class MprisWatcher : public QObject {
    Q_OBJECT

public:
    explicit MprisWatcher(QObject *parent = nullptr) : QObject(parent) {}
    ~MprisWatcher() override = default;

    // Starts following players. Idempotent, and safe to call again when a
    // session bus appears later. Nothing is fetched synchronously: a player
    // already playing reports through streamChanged() once the bus answers.
    virtual void startWatching() = 0;
    // The stream the player is on now, or empty when no watched player has
    // reported one. The title is what the player calls the stream, if known.
    virtual QString currentUrl() const = 0;
    virtual QString currentTitle() const { return {}; }

signals:
    // A watched player moved to a new stream (or first reported one).
    void streamChanged(const QString &url, const QString &title);
};
