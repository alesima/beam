#include "ffmpegtranscoder.h"

#include <QProcess>
#include <QStandardPaths>

namespace {

QString program(const QString &name) {
    return QStandardPaths::findExecutable(name);
}

} // namespace

FfmpegTranscoder::FfmpegTranscoder(QObject *parent) : Transcoder(parent) {
    m_process = new QProcess(this);
    connect(m_process, &QProcess::finished, this,
            [this](int code, QProcess::ExitStatus status) { onProcessFinished(code, status); });
    connect(m_process, &QProcess::readyReadStandardOutput, this, [this] { readProgress(); });
    // ffmpeg logs to stderr; drained here so a full pipe can never stall it.
    connect(m_process, &QProcess::readyReadStandardError, this, [this] { m_process->readAllStandardError(); });
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;
        // A probe that cannot start only loses the percentage; a conversion
        // that cannot start has failed outright.
        if (m_phase == Phase::Probing)
            startConversion();
        else if (m_phase == Phase::Converting)
            finish(false);
    });
}

FfmpegTranscoder::~FfmpegTranscoder() {
    if (m_process && m_process->state() != QProcess::NotRunning)
        m_process->kill();
}

bool FfmpegTranscoder::available() const {
    return !program(QStringLiteral("ffmpeg")).isEmpty();
}

void FfmpegTranscoder::start(const QString &input, const QString &output) {
    if (isRunning())
        return;
    m_input = input;
    m_output = output;
    m_cancelled = false;
    m_durationMs = 0;
    m_lastPercent = -2;
    m_buffer.clear();
    const QString probe = program(QStringLiteral("ffprobe"));
    if (!probe.isEmpty()) {
        m_phase = Phase::Probing;
        m_process->setProgram(probe);
        m_process->setArguments(probeArguments(input));
        m_process->start();
        return;
    }
    startConversion();
}

void FfmpegTranscoder::startConversion() {
    if (m_cancelled) {
        finish(false);
        return;
    }
    m_phase = Phase::Converting;
    m_buffer.clear();
    m_process->setProgram(program(QStringLiteral("ffmpeg")));
    m_process->setArguments(arguments(m_input, m_output));
    m_process->start();
}

void FfmpegTranscoder::cancel() {
    m_cancelled = true;
    if (m_phase != Phase::Idle && m_process->state() != QProcess::NotRunning)
        m_process->kill();
    else if (m_phase != Phase::Idle)
        finish(false);
}

void FfmpegTranscoder::finish(bool ok) {
    if (m_phase == Phase::Idle)
        return;
    m_phase = Phase::Idle;
    emit finished(ok && !m_cancelled);
}

void FfmpegTranscoder::onProcessFinished(int code, QProcess::ExitStatus status) {
    if (m_phase == Phase::Probing) {
        m_durationMs = qMax<qint64>(0, durationMsFromProbeOutput(m_process->readAllStandardOutput()));
        startConversion();
        return;
    }
    if (m_phase != Phase::Converting)
        return;
    readProgress();
    const bool ok = code == 0 && status == QProcess::NormalExit && !m_cancelled;
    if (ok) {
        m_lastPercent = 100;
        emit progressChanged(100);
    }
    finish(ok);
}

void FfmpegTranscoder::readProgress() {
    if (m_phase != Phase::Converting)
        return;
    m_buffer += QString::fromUtf8(m_process->readAllStandardOutput());
    qsizetype at = 0;
    while ((at = m_buffer.indexOf('\n')) >= 0) {
        const QString line = m_buffer.left(at).trimmed();
        m_buffer.remove(0, at + 1);
        const qint64 positionMs = positionMsFromProgressLine(line);
        if (positionMs < 0)
            continue;
        const int percent = percentFor(positionMs, m_durationMs);
        if (percent != m_lastPercent) {
            m_lastPercent = percent;
            emit progressChanged(percent);
        }
    }
}

QStringList FfmpegTranscoder::arguments(const QString &input, const QString &output) {
    // First video and first audio only, the audio map optional so a silent
    // stream still converts; subtitles and extra tracks are the TV's
    // problem either way. +faststart puts the moov atom up front, which a
    // DLNA player wants before it will start or seek.
    return {QStringLiteral("-hide_banner"), QStringLiteral("-loglevel"), QStringLiteral("error"),
            QStringLiteral("-nostdin"),     QStringLiteral("-progress"), QStringLiteral("pipe:1"),
            QStringLiteral("-y"),           QStringLiteral("-i"),        input,
            QStringLiteral("-map"),         QStringLiteral("0:v:0"),     QStringLiteral("-map"),
            QStringLiteral("0:a:0?"),       QStringLiteral("-c:v"),      QStringLiteral("libx264"),
            QStringLiteral("-profile:v"),   QStringLiteral("main"),      QStringLiteral("-preset"),
            QStringLiteral("veryfast"),     QStringLiteral("-pix_fmt"),  QStringLiteral("yuv420p"),
            QStringLiteral("-c:a"),         QStringLiteral("aac"),       QStringLiteral("-b:a"),
            QStringLiteral("160k"),         QStringLiteral("-ac"),       QStringLiteral("2"),
            QStringLiteral("-movflags"),    QStringLiteral("+faststart"), output};
}

QStringList FfmpegTranscoder::probeArguments(const QString &input) {
    return {QStringLiteral("-v"),           QStringLiteral("error"),
            QStringLiteral("-show_entries"), QStringLiteral("format=duration"),
            QStringLiteral("-of"),          QStringLiteral("default=noprint_wrappers=1:nokey=1"), input};
}

qint64 FfmpegTranscoder::positionMsFromProgressLine(const QString &line) {
    if (line.startsWith(QStringLiteral("out_time_us="))) {
        bool ok = false;
        const qint64 micros = line.mid(12).trimmed().toLongLong(&ok);
        return ok ? micros / 1000 : -1;
    }
    if (line.startsWith(QStringLiteral("out_time="))) {
        // HH:MM:SS.microseconds, as ffmpeg also prints it per block.
        const QStringList parts = line.mid(9).trimmed().split(':');
        if (parts.size() != 3)
            return -1;
        bool hoursOk = false, minutesOk = false, secondsOk = false;
        const int hours = parts.at(0).toInt(&hoursOk);
        const int minutes = parts.at(1).toInt(&minutesOk);
        const double seconds = parts.at(2).toDouble(&secondsOk);
        if (!hoursOk || !minutesOk || !secondsOk || hours < 0 || minutes < 0 || seconds < 0)
            return -1;
        return static_cast<qint64>(hours * 3600000 + minutes * 60000 + seconds * 1000);
    }
    return -1;
}

int FfmpegTranscoder::percentFor(qint64 positionMs, qint64 durationMs) {
    if (positionMs < 0 || durationMs <= 0)
        return -1;
    const qint64 percent = positionMs * 100 / durationMs;
    return static_cast<int>(qBound<qint64>(qint64(0), percent, qint64(100)));
}

qint64 FfmpegTranscoder::durationMsFromProbeOutput(const QByteArray &output) {
    bool ok = false;
    const double seconds = QString::fromUtf8(output).trimmed().toDouble(&ok);
    return ok && seconds > 0 ? static_cast<qint64>(seconds * 1000 + 0.5) : -1;
}
