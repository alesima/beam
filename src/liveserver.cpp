#include "liveserver.h"

#include <QHostAddress>
#include <QTcpSocket>

namespace {

// DLNA streaming flags without the range bit FileServer advertises: a live
// stream has no byte range to offer.
const char *kDlnaFeatures = "DLNA.ORG_CI=0;DLNA.ORG_FLAGS=01700000000000000000000000000000";
// Past this much unsent data the TV has stopped drinking (paused on its
// remote, asleep): dropping a chunk costs a glitch until the next keyframe
// at most, where buffering it would cost the machine its memory.
const qint64 kMaxBufferedBytes = 8 * 1024 * 1024;

} // namespace

LiveServer::LiveServer(QObject *parent) : QTcpServer(parent) {}

bool LiveServer::start(const QString &hostIp) {
    m_hostIp = hostIp;
    if (isListening())
        return true;
    // The same stable port as the file server, so the one firewall rule the
    // TV needs covers both ways Beam serves media.
    if (listen(QHostAddress::AnyIPv4, 18081))
        return true;
    return listen(QHostAddress::AnyIPv4, 0);
}

void LiveServer::stop() {
    close();
    // Work on a copy and clear first: disconnecting a socket can report its
    // disconnection straight back into the handler below, which takes the
    // client out of the map — mutating the map under this loop.
    const QMap<QTcpSocket *, Client *> clients = m_clients;
    m_clients.clear();
    for (auto it = clients.begin(); it != clients.end(); ++it) {
        it.key()->disconnectFromHost();
        delete it.value();
    }
}

QString LiveServer::url() const {
    if (!isListening() || m_hostIp.isEmpty())
        return {};
    return "http://" + m_hostIp + ':' + QString::number(serverPort()) + "/live.ts";
}

void LiveServer::feed(const QByteArray &data) {
    if (data.isEmpty())
        return;
    for (auto it = m_clients.begin(); it != m_clients.end(); ++it) {
        Client *client = it.value();
        if (!client->streaming)
            continue;
        if (it.key()->bytesToWrite() > kMaxBufferedBytes)
            continue;
        it.key()->write(data);
    }
}

void LiveServer::incomingConnection(qintptr socketDescriptor) {
    auto *socket = new QTcpSocket(this);
    if (!socket->setSocketDescriptor(socketDescriptor)) {
        socket->deleteLater();
        return;
    }
    m_clients.insert(socket, new Client());
    connect(socket, &QTcpSocket::readyRead, this, [this, socket] { onReadyRead(socket); });
    connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
        delete m_clients.take(socket);
        socket->deleteLater();
    });
}

void LiveServer::onReadyRead(QTcpSocket *socket) {
    Client *client = m_clients.value(socket);
    if (!client)
        return;
    client->buffer += socket->readAll();
    const int headerEnd = client->buffer.indexOf("\r\n\r\n");
    if (headerEnd < 0)
        return;
    const QString headers = QString::fromUtf8(client->buffer.left(headerEnd));
    client->buffer.clear();
    respond(socket, headers);
}

void LiveServer::writeHeaders(QTcpSocket *socket, int status, const QString &statusText) {
    const QString response = "HTTP/1.1 " + QString::number(status) + ' ' + statusText + "\r\n"
                             + "Content-Type: video/vnd.dlna.mpeg-tts\r\n"
                             + "contentFeatures.dlna.org: " + kDlnaFeatures + "\r\n"
                             + "transferMode.dlna.org: Streaming\r\n"
                             + "Connection: close\r\n\r\n";
    socket->write(response.toUtf8());
}

void LiveServer::respond(QTcpSocket *socket, const QString &headers) {
    const QStringList lines = headers.split("\r\n");
    const QStringList requestLine = lines.value(0).split(' ');
    const QString method = requestLine.value(0);
    const QString path = requestLine.value(1).split('?').value(0);
    if (path != "/live.ts" || (method != "GET" && method != "HEAD")) {
        writeHeaders(socket, 404, "Not Found");
        socket->disconnectFromHost();
        return;
    }
    writeHeaders(socket, 200, "OK");
    if (method == "HEAD") {
        socket->disconnectFromHost();
        return;
    }
    if (auto *client = m_clients.value(socket))
        client->streaming = true;
}
