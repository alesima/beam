#include "gstscreenencoder.h"

#include <QProcess>
#include <QStandardPaths>
#include <QTimer>

namespace {
const char *kProgram = "gst-launch-1.0";
} // namespace

GstScreenEncoder::GstScreenEncoder(QObject *parent) : ScreenEncoder(parent), m_process(new QProcess(this)) {
    m_process->setProcessChannelMode(QProcess::SeparateChannels);
    connect(m_process, &QProcess::started, this, [this] { emit started(); });
    connect(m_process, &QProcess::readyReadStandardOutput, this,
            [this] { emit dataReady(m_process->readAllStandardOutput()); });
    // gst-launch narrates pipeline building on stderr; drain it so a full
    // stderr buffer can never stall the pipeline.
    connect(m_process, &QProcess::readyReadStandardError, this, [this] { m_process->readAllStandardError(); });
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            emit failed(tr("gst-launch-1.0 was not found. Install GStreamer to cast the screen."));
    });
    connect(m_process, &QProcess::finished, this, [this](int, QProcess::ExitStatus) {
        if (!m_stopping)
            emit failed(tr("The screen encoder stopped unexpectedly."));
    });
}

GstScreenEncoder::~GstScreenEncoder() {
    stop();
}

QStringList GstScreenEncoder::gstArgs(quint32 pipewireNodeId) {
    // 30 fps and a keyframe a second, with leaky queues and a zerolatency
    // encoder: a dropped frame costs a frame of smoothness, never a second
    // of lag. The video is converted to what x264 wants; the TS muxer's
    // headers repeat with the keyframes so a TV joining late still syncs.
    return {
        QStringLiteral("pipewiresrc"),
        QStringLiteral("path=%1").arg(pipewireNodeId),
        QStringLiteral("do-timestamp=true"),
        QStringLiteral("!"),
        QStringLiteral("videoconvert"),
        QStringLiteral("!"),
        QStringLiteral("videorate"),
        QStringLiteral("!"),
        QStringLiteral("video/x-raw,format=I420,framerate=30/1"),
        QStringLiteral("!"),
        QStringLiteral("queue"),
        QStringLiteral("max-size-buffers=3"),
        QStringLiteral("leaky=downstream"),
        QStringLiteral("!"),
        QStringLiteral("x264enc"),
        QStringLiteral("tune=zerolatency"),
        QStringLiteral("speed-preset=ultrafast"),
        QStringLiteral("bitrate=4096"),
        QStringLiteral("key-int-max=30"),
        QStringLiteral("bframes=0"),
        QStringLiteral("!"),
        QStringLiteral("h264parse"),
        QStringLiteral("config-interval=-1"),
        QStringLiteral("!"),
        QStringLiteral("mpegtsmux"),
        QStringLiteral("alignment=7"),
        QStringLiteral("!"),
        QStringLiteral("fdsink"),
        QStringLiteral("fd=1"),
        QStringLiteral("sync=false"),
    };
}

void GstScreenEncoder::start(quint32 pipewireNodeId) {
    stop();
    if (m_process->state() != QProcess::NotRunning) {
        // A previous pipeline still going down (a stop the user just asked
        // for): QProcess cannot restart on top of it, so finish the job
        // synchronously rather than never emitting started().
        m_process->kill();
        m_process->waitForFinished(1000);
    }
    const QString program = QStandardPaths::findExecutable(QString::fromLatin1(kProgram));
    if (program.isEmpty()) {
        emit failed(tr("gst-launch-1.0 was not found. Install GStreamer to cast the screen."));
        return;
    }
    m_stopping = false;
    m_process->setProgram(program);
    m_process->setArguments(gstArgs(pipewireNodeId));
    m_process->start();
}

void GstScreenEncoder::stop() {
    if (m_process->state() == QProcess::NotRunning)
        return;
    m_stopping = true;
    m_process->terminate();
    // A wedged pipeline must not hold the stop hostage: escalate to kill if
    // it ignores the polite request.
    QTimer::singleShot(1500, this, [this] {
        if (m_process->state() != QProcess::NotRunning)
            m_process->kill();
    });
}
