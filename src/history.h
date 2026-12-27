#pragma once

#include <QList>
#include <QString>

// What Beam remembers between runs: the TVs it has found and the sources it
// has successfully cast, newest first. One small JSON file in the app data
// directory, written atomically, so a crash mid-save cannot leave a torn
// file behind and the next launch can always read what the last one wrote.
class History {
public:
    struct KnownTv {
        QString name;
        QString model;
        QString descriptionUrl;
        // The TV's mDNS host when its description URL carries no usable one,
        // so a saved TV can still be found after its IP address changes.
        QString mdnsHost;
    };

    struct RecentSource {
        QString url; // An http(s) URL, or a local file path.
        QString label;
        QString kind; // "url" or "file".
    };

    static constexpr int kLimit = 10;

    // An empty path means the default app data location; tests pass a temp
    // file so they never touch the user's real history.
    explicit History(const QString &path = {});

    const QString &path() const { return m_path; }
    const QList<KnownTv> &tvs() const { return m_tvs; }
    const QList<RecentSource> &sources() const { return m_sources; }

    void upsertTv(const KnownTv &tv);
    void addSource(const RecentSource &source);
    void clearSources();

    static QString defaultPath();
    static QString mdnsHostFor(const QString &name, const QString &descriptionUrl);

private:
    void load();
    void save() const;

    QString m_path;
    QList<KnownTv> m_tvs;
    QList<RecentSource> m_sources;
};
