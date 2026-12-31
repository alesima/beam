#include "fileserver.h"

#include <QFileInfo>
#include <QHostAddress>
#include <QRegularExpression>
#include <QTcpSocket>

namespace {

QString contentTypeForPath(const QString &path) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == "mp4" || suffix == "m4v")
        return "video/mp4";
    if (suffix == "mkv")
        return "video/x-matroska";
    if (suffix == "avi")
        return "video/x-msvideo";
    if (suffix == "mov")
        return "video/quicktime";
    if (suffix == "webm")
        return "video/webm";
    if (suffix == "ts")
        return "video/vnd.dlna.mpeg-tts";
    if (suffix == "mpg" || suffix == "mpeg")
        return "video/mpeg";
    if (suffix == "srt")
        return "text/srt";
    if (suffix == "mp3")
        return "audio/mpeg";
    if (suffix == "m4a")
        return "audio/mp4";
    return "application/octet-stream";
}

} // namespace

FileServer::FileServer(QObject *parent) : QTcpServer(parent) {}

bool FileServer::start(const QString &filePath, const QString &hostIp, const QString &subtitlePath) {
    if (!QFileInfo::exists(filePath))
        return false;
    m_filePath = filePath;
    m_subtitlePath = QFileInfo::exists(subtitlePath) ? subtitlePath : QString();
    m_hostIp = hostIp;
    if (isListening())
        return true;
    // A stable port, so the one firewall rule the TV needs stays stable too.
    if (listen(QHostAddress::AnyIPv4, 18081))
        return true;
    return listen(QHostAddress::AnyIPv4, 0);
}

void FileServer::stop() {
    close();
    // Work on a copy and clear first: disconnecting a socket can report its
    // disconnection straight back into the handler below, which takes the
    // session out of the map — mutating the map under this loop.
    const QMap<QTcpSocket *, Session *> sessions = m_sessions;
    m_sessions.clear();
    for (auto it = sessions.begin(); it != sessions.end(); ++it) {
        it.key()->disconnectFromHost();
        delete it.value();
    }
}

QString FileServer::url() const {
    if (!isListening() || m_hostIp.isEmpty())
        return {};
    return "http://" + m_hostIp + ':' + QString::number(serverPort()) + "/file";
}

QString FileServer::subtitleUrl() const {
    if (!isListening() || m_hostIp.isEmpty() || m_subtitlePath.isEmpty())
        return {};
    return "http://" + m_hostIp + ':' + QString::number(serverPort()) + "/subtitle.srt";
}

void FileServer::incomingConnection(qintptr socketDescriptor) {
    auto *socket = new QTcpSocket(this);
    if (!socket->setSocketDescriptor(socketDescriptor)) {
        socket->deleteLater();
        return;
    }
    auto *session = new Session();
    m_sessions.insert(socket, session);
    connect(socket, &QTcpSocket::readyRead, this, [this, socket] { onReadyRead(socket); });
    connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
        delete m_sessions.take(socket);
        socket->deleteLater();
    });
    connect(socket, &QTcpSocket::bytesWritten, this, [this, socket] {
        if (auto *session = m_sessions.value(socket))
            pump(socket, session);
    });
}

void FileServer::onReadyRead(QTcpSocket *socket) {
    Session *session = m_sessions.value(socket);
    if (!session)
        return;
    session->buffer += socket->readAll();
    const int headerEnd = session->buffer.indexOf("\r\n\r\n");
    if (headerEnd < 0)
        return;
    const QString headers = QString::fromUtf8(session->buffer.left(headerEnd));
    session->buffer.clear();
    respond(socket, session, headers);
}

void FileServer::respond(QTcpSocket *socket, Session *session, const QString &headers) {
    const QStringList lines = headers.split("\r\n");
    const QStringList requestLine = lines.value(0).split(' ');
    const QString method = requestLine.value(0);
    const QString path = requestLine.value(1).split('?').value(0);
    const QString dlnaFeatures = "DLNA.ORG_OP=01;DLNA.ORG_CI=0;DLNA.ORG_FLAGS=01700000000000000000000000000000";
    const bool wantsSubtitle = path == "/subtitle.srt";
    const QString servedPath = wantsSubtitle ? m_subtitlePath : m_filePath;
    // Samsung sets ask for the caption with a header on the video request
    // itself (getCaptionInfo.sec: 1) and read its URL back from the answer;
    // the DIDL-Lite reference alone is not fetched on a pushed cast.
    const bool captionAsked = !wantsSubtitle && !m_subtitlePath.isEmpty()
                              && headers.contains("getCaptionInfo.sec", Qt::CaseInsensitive);

    auto writeHeaders = [&](int status, const QString &statusText, qint64 length, qint64 rangeStart = 0,
                            qint64 rangeEnd = -1, qint64 total = 0) {
        QString response = "HTTP/1.1 " + QString::number(status) + ' ' + statusText + "\r\n"
                           + "Content-Type: " + contentTypeForPath(servedPath) + "\r\n"
                           + "contentFeatures.dlna.org: " + dlnaFeatures + "\r\n"
                           + "Accept-Ranges: bytes\r\n"
                           + "transferMode.dlna.org: Streaming\r\n";
        if (captionAsked)
            response += "CaptionInfo.sec: " + subtitleUrl() + "\r\n";
        if (rangeEnd >= 0)
            response += "Content-Range: bytes " + QString::number(rangeStart) + '-'
                        + QString::number(rangeEnd) + '/' + QString::number(total) + "\r\n";
        response += "Content-Length: " + QString::number(length) + "\r\n"
                    + "Connection: close\r\n\r\n";
        socket->write(response.toUtf8());
    };

    if (method != "GET" && method != "HEAD") {
        writeHeaders(404, "Not Found", 0);
        socket->disconnectFromHost();
        return;
    }
    if (path != "/file" && !wantsSubtitle) {
        writeHeaders(404, "Not Found", 0);
        socket->disconnectFromHost();
        return;
    }
    if (wantsSubtitle && m_subtitlePath.isEmpty()) {
        writeHeaders(404, "Not Found", 0);
        socket->disconnectFromHost();
        return;
    }

    session->file.setFileName(servedPath);
    if (!session->file.open(QIODevice::ReadOnly)) {
        writeHeaders(500, "Internal Server Error", 0);
        socket->disconnectFromHost();
        return;
    }
    const qint64 total = session->file.size();

    qint64 start = 0;
    qint64 end = total - 1;
    bool partial = false;
    static const QRegularExpression rangePattern(R"(Range:\s*bytes=(\d*)-(\d*))");
    const auto rangeMatch = rangePattern.match(headers);
    if (rangeMatch.hasMatch()) {
        partial = true;
        if (!rangeMatch.captured(1).isEmpty())
            start = rangeMatch.captured(1).toLongLong();
        if (!rangeMatch.captured(2).isEmpty())
            end = rangeMatch.captured(2).toLongLong();
        end = qMin(end, total - 1);
    }
    const qint64 length = qMax<qint64>(0, end - start + 1);
    if (method == "HEAD") {
        writeHeaders(200, "OK", total);
        socket->disconnectFromHost();
        return;
    }
    writeHeaders(partial ? 206 : 200, partial ? "Partial Content" : "OK", length,
                 partial ? start : 0, partial ? end : -1, total);
    session->file.seek(start);
    session->remaining = length;
    pump(socket, session);
}

void FileServer::pump(QTcpSocket *socket, Session *session) {
    if (session->remaining <= 0) {
        if (session->file.isOpen())
            socket->disconnectFromHost();
        return;
    }
    // Keep the socket buffer shallow; bytesWritten drives the next chunk.
    if (socket->bytesToWrite() > 1 << 20)
        return;
    const QByteArray chunk = session->file.read(qMin<qint64>(65536, session->remaining));
    if (chunk.isEmpty()) {
        socket->disconnectFromHost();
        return;
    }
    session->remaining -= chunk.size();
    socket->write(chunk);
    if (session->remaining == 0)
        socket->disconnectFromHost();
}
