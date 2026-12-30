#pragma once

#include <QByteArray>
#include <QFile>
#include <QMap>
#include <QTcpServer>

class QTcpSocket;

// Serves one local media file over HTTP with byte ranges, the way the
// Stremio streaming server does — DLNA players ask for ranges and for the
// DLNA content-features header before they will play a remote file. This is
// how a file on this machine becomes a castable URL for the TV.
class FileServer : public QTcpServer {
    Q_OBJECT

public:
    explicit FileServer(QObject *parent = nullptr);

    // subtitlePath is the optional .srt companion of the media file: served
    // at subtitleUrl(), named in the CaptionInfo.sec answer to a video
    // request carrying getCaptionInfo.sec, and referenced from the cast
    // metadata by the caller.
    bool start(const QString &filePath, const QString &hostIp, const QString &subtitlePath = {});
    void stop();
    bool isServing() const { return isListening(); }
    QString url() const;
    QString subtitleUrl() const;

protected:
    void incomingConnection(qintptr socketDescriptor) override;

private:
    struct Session {
        QByteArray buffer;
        QFile file;
        qint64 remaining = 0;
    };
    void onReadyRead(QTcpSocket *socket);
    void pump(QTcpSocket *socket, Session *session);
    void respond(QTcpSocket *socket, Session *session, const QString &headers);

    QString m_filePath;
    QString m_subtitlePath;
    QString m_hostIp;
    QMap<QTcpSocket *, Session *> m_sessions;
};
