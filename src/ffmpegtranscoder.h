#pragma once

#include <QByteArray>
#include <QProcess>
#include <QString>
#include <QStringList>

#include "transcoder.h"

// Converts with ffmpeg to the profile older Samsung sets accept: H.264 Main
// video plus AAC audio in an MP4 container (the same shape the DIDL-Lite
// metadata names for video/mp4). The input's duration is probed with
// ffprobe first so progress can be a real percentage; without a duration
// progress reports -1 and the caller shows an endless bar. ffprobe is
// optional: ffmpeg alone still converts.
class FfmpegTranscoder : public Transcoder {
    Q_OBJECT

public:
    explicit FfmpegTranscoder(QObject *parent = nullptr);
    ~FfmpegTranscoder() override;

    bool available() const override;
    void start(const QString &input, const QString &output) override;
    void cancel() override;
    bool isRunning() const override { return m_phase != Phase::Idle; }

    // Pure helpers, tested without running either program.
    static QStringList arguments(const QString &input, const QString &output);
    static QStringList probeArguments(const QString &input);
    // Playback position in milliseconds from one ffmpeg -progress line
    // (out_time_us=..., microseconds), or -1 when the line carries none.
    static qint64 positionMsFromProgressLine(const QString &line);
    // Percent for position/duration, clamped; -1 when either is unknown.
    static int percentFor(qint64 positionMs, qint64 durationMs);
    // Duration in milliseconds from ffprobe's plain seconds output, or -1.
    static qint64 durationMsFromProbeOutput(const QByteArray &output);

private:
    enum class Phase { Idle, Probing, Converting };

    void startConversion();
    void finish(bool ok);
    void onProcessFinished(int code, QProcess::ExitStatus status);
    void readProgress();

    QProcess *m_process = nullptr;
    Phase m_phase = Phase::Idle;
    bool m_cancelled = false;
    QString m_input;
    QString m_output;
    qint64 m_durationMs = 0;
    int m_lastPercent = -2;
    QString m_buffer;
};
