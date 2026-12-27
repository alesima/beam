#pragma once

#include <QDBusConnection>
#include <QDBusContext>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include "mpriswatcher.h"

// Follows VLC and mpv on the session bus through MPRIS
// (org.mpris.MediaPlayer2): NameOwnerChanged announces a player appearing,
// and PropertiesChanged carries each new Metadata dict, whose xesam:url is
// the stream the player just switched to. Players that come and go, and the
// stream each is already on, are read the same way, so no polling is needed.
class DbusMprisWatcher : public MprisWatcher, protected QDBusContext {
    Q_OBJECT

public:
    explicit DbusMprisWatcher(QObject *parent = nullptr);

    void startWatching() override;
    QString currentUrl() const override { return m_currentUrl; }
    QString currentTitle() const override { return m_currentTitle; }

    // Pure helpers, tested without a bus. Only VLC and mpv are followed: a
    // browser or music player's stream is not the one the user opened a
    // player for. The identity is the first dotted or dashed component of
    // the service name, so "org.mpris.MediaPlayer2.mpv-4242" counts as mpv.
    static bool watchesService(const QString &serviceName);
    // The http(s) or file URL in a Metadata dict, or empty when the dict
    // carries no castable stream (idle player, unsupported scheme).
    static QString urlFromMetadata(const QVariantMap &metadata);
    static QString titleFromMetadata(const QVariantMap &metadata);

private slots:
    void onNameOwnerChanged(const QString &name, const QString &oldOwner, const QString &newOwner);
    void onPropertiesChanged(const QString &interface, const QVariantMap &changed,
                             const QStringList &invalidated);

private:
    void attach(const QString &service);
    void detach(const QString &service);
    void fetchMetadata(const QString &service);
    void noteMetadata(const QVariantMap &metadata);
    void onPlayerAppeared(const QString &service);
    void onPlayerVanished(const QString &service);

    // The session bus handle; connecting to it happens in startWatching().
    QDBusConnection m_bus = QDBusConnection::sessionBus();
    bool m_started = false;
    QSet<QString> m_attached;
    QString m_currentUrl;
    QString m_currentTitle;
};
