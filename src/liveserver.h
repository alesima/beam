#pragma once

#include <QByteArray>
#include <QMap>
#include <QTcpServer>

class QTcpSocket;

// Serves one live MPEG-TS stream over HTTP for screen casts, where
// FileServer serves a file: there is no length and no seeking, so a GET
// answers 200 with the DLNA streaming headers and then whatever feed() is
// handed, until the server stops and every client socket closes with it.
// A HEAD (Beam's own probe of what it is about to cast) answers the same
// headers with no body and consumes nothing. Bytes fed before a client
// connects are dropped — the encoder repeats its TS headers and keyframes
// every second, so a mid-stream join still lands on a decodable picture.
class LiveServer : public QTcpServer {
    Q_OBJECT

public:
    explicit LiveServer(QObject *parent = nullptr);

    bool start(const QString &hostIp);
    void stop();
    void feed(const QByteArray &data);
    bool isLive() const { return isListening(); }
    QString url() const;

protected:
    void incomingConnection(qintptr socketDescriptor) override;

private:
    struct Client {
        QByteArray buffer;
        bool streaming = false;
    };
    void onReadyRead(QTcpSocket *socket);
    void respond(QTcpSocket *socket, const QString &headers);
    void writeHeaders(QTcpSocket *socket, int status, const QString &statusText);

    QString m_hostIp;
    QMap<QTcpSocket *, Client *> m_clients;
};
