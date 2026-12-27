#include "dbusmpriswatcher.h"

#include <QDBusArgument>
#include <QDBusInterface>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusReply>
#include <QRegularExpression>

namespace {

// The MPRIS object every player registers its Player interface on.
const char kPlayerPath[] = "/org/mpris/MediaPlayer2";
const char kPlayerInterface[] = "org.mpris.MediaPlayer2.Player";
const char kPropertiesInterface[] = "org.freedesktop.DBus.Properties";
const char kBusName[] = "org.freedesktop.DBus";
const char kBusPath[] = "/org/freedesktop/DBus";
const char kBusInterface[] = "org.freedesktop.DBus";

// A Metadata dict arrives as a QVariantMap or wrapped in a QDBusArgument,
// depending on how the player hands it over and how Qt demarshals a generic
// reply or signal; unwrap either form.
QVariantMap metadataFrom(const QVariant &value) {
    QVariantMap metadata = value.value<QVariantMap>();
    if (!metadata.isEmpty())
        return metadata;
    const QDBusArgument argument = value.value<QDBusArgument>();
    argument >> metadata;
    return metadata;
}

} // namespace

DbusMprisWatcher::DbusMprisWatcher(QObject *parent) : MprisWatcher(parent) {}

bool DbusMprisWatcher::watchesService(const QString &serviceName) {
    const QString prefix = "org.mpris.MediaPlayer2.";
    if (!serviceName.startsWith(prefix))
        return false;
    const QString identity = serviceName.mid(prefix.size()).split(QRegularExpression("[.-]")).first().toLower();
    return identity == "vlc" || identity == "mpv";
}

QString DbusMprisWatcher::urlFromMetadata(const QVariantMap &metadata) {
    const QString url = metadata.value("xesam:url").toString();
    if (url.startsWith("http://") || url.startsWith("https://") || url.startsWith("file://"))
        return url;
    return {};
}

QString DbusMprisWatcher::titleFromMetadata(const QVariantMap &metadata) {
    return metadata.value("xesam:title").toString().simplified();
}

void DbusMprisWatcher::startWatching() {
    if (m_started)
        return;
    if (!m_bus.isConnected())
        // No session bus: stay unstarted so a later call can retry, and the
        // /proc scan remains the way to find a stream.
        return;
    m_started = true;

    // Whoever owns a watched name is a player worth following, whenever it
    // appears; ListNames below settles the ones already here.
    m_bus.connect(kBusName, kBusPath, kBusInterface, "NameOwnerChanged", this,
                  SLOT(onNameOwnerChanged(QString, QString, QString)));

    QDBusInterface bus(kBusName, kBusPath, kBusInterface, m_bus, this);
    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall("ListNames"), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *call) {
        call->deleteLater();
        const QDBusPendingReply<QStringList> reply = *call;
        if (reply.isError())
            return;
        for (const QString &name : reply.value())
            if (watchesService(name))
                onPlayerAppeared(name);
    });
}

void DbusMprisWatcher::onPlayerAppeared(const QString &service) {
    attach(service);
    // A player that was already playing when Beam opened has its stream in
    // Metadata, not in a future PropertiesChanged.
    fetchMetadata(service);
}

void DbusMprisWatcher::onPlayerVanished(const QString &service) {
    detach(service);
}

void DbusMprisWatcher::onNameOwnerChanged(const QString &name, const QString &, const QString &newOwner) {
    if (!watchesService(name))
        return;
    if (newOwner.isEmpty())
        onPlayerVanished(name);
    else
        onPlayerAppeared(name);
}

void DbusMprisWatcher::onPropertiesChanged(const QString &interface, const QVariantMap &changed,
                                           const QStringList &invalidated) {
    if (interface != kPlayerInterface)
        return;
    if (changed.contains("Metadata")) {
        noteMetadata(metadataFrom(changed.value("Metadata")));
        return;
    }
    if (invalidated.contains("Metadata")) {
        // The sender is the player by its unique name; Get works addressed
        // to it just as well as to the well-known name.
        const QString service = message().service();
        if (!service.isEmpty())
            fetchMetadata(service);
    }
}

void DbusMprisWatcher::attach(const QString &service) {
    if (m_attached.contains(service))
        return;
    if (!m_bus.connect(service, kPlayerPath, kPropertiesInterface, "PropertiesChanged", this,
                       SLOT(onPropertiesChanged(QString, QVariantMap, QStringList))))
        return;
    m_attached.insert(service);
}

void DbusMprisWatcher::detach(const QString &service) {
    if (m_attached.remove(service))
        m_bus.disconnect(service, kPlayerPath, kPropertiesInterface, "PropertiesChanged", this,
                         SLOT(onPropertiesChanged(QString, QVariantMap, QStringList)));
    // The last URL stays current: closing the player does not uncast what it
    // was playing, and the field keeps showing a stream worth casting.
}

void DbusMprisWatcher::fetchMetadata(const QString &service) {
    QDBusInterface properties(service, kPlayerPath, kPropertiesInterface, m_bus, this);
    auto *watcher = new QDBusPendingCallWatcher(
        properties.asyncCall("Get", QString(kPlayerInterface), QString("Metadata")), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *call) {
        call->deleteLater();
        const QDBusPendingReply<QVariant> reply = *call;
        if (reply.isError())
            return;
        noteMetadata(metadataFrom(reply.value()));
    });
}

void DbusMprisWatcher::noteMetadata(const QVariantMap &metadata) {
    const QString url = urlFromMetadata(metadata);
    if (url.isEmpty())
        // An idle or stopping player reports no URL; keep the last stream
        // rather than clearing the field under the user.
        return;
    const QString title = titleFromMetadata(metadata);
    if (url == m_currentUrl && title == m_currentTitle)
        return;
    m_currentUrl = url;
    m_currentTitle = title;
    // Also fired for a title-only change on the same stream, so Backend can
    // show the player's name for it; it casts only on a new URL.
    emit streamChanged(url, title);
}
