#include "history.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStandardPaths>
#include <QUrl>

History::History(const QString &path) : m_path(path.isEmpty() ? defaultPath() : path) {
    load();
}

QString History::defaultPath() {
    const QString folder = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    return folder.isEmpty() ? QString() : folder + "/history.json";
}

QString History::mdnsHostFor(const QString &name, const QString &descriptionUrl) {
    const QString host = QUrl(descriptionUrl).host();
    if (host.isEmpty())
        return {};
    QHostAddress address;
    if (!address.setAddress(host))
        return host; // Already a name (often a .local mDNS host): keep it.
    // The description URL carries an IP address. A TV whose address changes
    // is still the same TV under its friendly name, so the candidate mDNS
    // host is the slugged name; resolving it is best-effort and harmless
    // when the TV never answers to it.
    QString slug;
    for (const QChar c : name.toLower()) {
        if (c.isLetterOrNumber())
            slug += c;
        else if (!slug.isEmpty() && !slug.endsWith('-'))
            slug += '-';
    }
    slug = slug.trimmed();
    while (slug.endsWith('-'))
        slug.chop(1);
    return slug.isEmpty() ? QString() : slug + ".local";
}

void History::upsertTv(const KnownTv &tv) {
    if (tv.descriptionUrl.isEmpty())
        return;
    KnownTv entry = tv;
    for (int i = 0; i < m_tvs.size(); ++i) {
        const KnownTv &known = m_tvs.at(i);
        // Match by name and model first, so a TV found at a new address
        // updates its saved entry instead of leaving a stale duplicate.
        const bool sameTv = !tv.name.isEmpty() && known.name == tv.name && known.model == tv.model;
        if (!sameTv && known.descriptionUrl != tv.descriptionUrl)
            continue;
        if (entry.mdnsHost.isEmpty()) {
            entry.mdnsHost = known.mdnsHost;
        } else {
            // An mDNS host taken from a hostname URL is a real hint; keep it
            // over one derived from a friendly name at an IP address.
            QHostAddress knownHost;
            if (!known.mdnsHost.isEmpty() && !knownHost.setAddress(QUrl(known.descriptionUrl).host()))
                entry.mdnsHost = known.mdnsHost;
        }
        m_tvs.removeAt(i);
        break;
    }
    m_tvs.prepend(entry);
    while (m_tvs.size() > kLimit)
        m_tvs.removeLast();
    save();
}

void History::addSource(const RecentSource &source) {
    if (source.url.isEmpty())
        return;
    m_sources.removeIf([&source](const RecentSource &known) { return known.url == source.url; });
    m_sources.prepend(source);
    while (m_sources.size() > kLimit)
        m_sources.removeLast();
    save();
}

void History::clearSources() {
    m_sources.clear();
    save();
}

History::PlaybackPosition History::positionFor(const QString &url) const {
    for (const PlaybackPosition &position : m_positions) {
        if (position.url == url)
            return position;
    }
    return {};
}

void History::savePosition(const PlaybackPosition &position) {
    if (position.url.isEmpty() || position.positionSeconds <= 0)
        return;
    m_positions.removeIf([&position](const PlaybackPosition &known) { return known.url == position.url; });
    m_positions.prepend({position.url, position.positionSeconds, qMax(0, position.durationSeconds)});
    while (m_positions.size() > kPositionLimit)
        m_positions.removeLast();
    save();
}

void History::clearPosition(const QString &url) {
    const qsizetype before = m_positions.size();
    m_positions.removeIf([&url](const PlaybackPosition &known) { return known.url == url; });
    if (m_positions.size() != before)
        save();
}

void History::load() {
    if (m_path.isEmpty())
        return;
    QFile file(m_path);
    if (!file.open(QIODevice::ReadOnly))
        return;
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    for (const QJsonValue &value : root.value("tvs").toArray()) {
        const QJsonObject tv = value.toObject();
        KnownTv entry;
        entry.name = tv.value("name").toString();
        entry.model = tv.value("model").toString();
        entry.descriptionUrl = tv.value("descriptionUrl").toString();
        entry.mdnsHost = tv.value("mdnsHost").toString();
        if (!entry.descriptionUrl.isEmpty() && m_tvs.size() < kLimit)
            m_tvs.append(entry);
    }
    for (const QJsonValue &value : root.value("sources").toArray()) {
        const QJsonObject source = value.toObject();
        RecentSource entry;
        entry.url = source.value("url").toString();
        entry.label = source.value("label").toString();
        entry.kind = source.value("kind").toString();
        if (entry.url.isEmpty())
            continue;
        if (entry.kind.isEmpty())
            entry.kind = entry.url.startsWith('/') || entry.url.startsWith("file://") ? "file" : "url";
        if (m_sources.size() < kLimit)
            m_sources.append(entry);
    }
    for (const QJsonValue &value : root.value("positions").toArray()) {
        const QJsonObject position = value.toObject();
        PlaybackPosition entry;
        entry.url = position.value("url").toString();
        entry.positionSeconds = position.value("positionSeconds").toInt();
        entry.durationSeconds = qMax(0, position.value("durationSeconds").toInt());
        if (!entry.url.isEmpty() && entry.positionSeconds > 0 && m_positions.size() < kPositionLimit)
            m_positions.append(entry);
    }
}

void History::save() const {
    if (m_path.isEmpty())
        return;
    QJsonArray tvs;
    for (const KnownTv &tv : m_tvs) {
        tvs.append(QJsonObject{{"name", tv.name},
                               {"model", tv.model},
                               {"descriptionUrl", tv.descriptionUrl},
                               {"mdnsHost", tv.mdnsHost}});
    }
    QJsonArray sources;
    for (const RecentSource &source : m_sources) {
        sources.append(QJsonObject{{"url", source.url}, {"label", source.label}, {"kind", source.kind}});
    }
    QJsonArray positions;
    for (const PlaybackPosition &position : m_positions) {
        positions.append(QJsonObject{{"url", position.url},
                                     {"positionSeconds", position.positionSeconds},
                                     {"durationSeconds", position.durationSeconds}});
    }
    const QJsonObject root{{"tvs", tvs}, {"sources", sources}, {"positions", positions}};
    QDir().mkpath(QFileInfo(m_path).absolutePath());
    // Atomic: the new file replaces the old in one rename, and a directory
    // that cannot hold a temp file fails the save instead of truncating.
    QSaveFile file(m_path);
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly))
        return;
    file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    file.commit();
}
