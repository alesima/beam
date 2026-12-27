#pragma once

#include <QObject>
#include <QString>

// The stream converter Beam needs, narrowed to one job: turn one input
// (a stream URL or a local file) into an MP4 file on disk, reporting which
// fraction is done. The ffmpeg implementation lives in
// ffmpegtranscoder.{h,cpp}; tests inject a fake that writes plain bytes.
class Transcoder : public QObject {
    Q_OBJECT

public:
    explicit Transcoder(QObject *parent = nullptr) : QObject(parent) {}
    ~Transcoder() override = default;

    // True when the converter program is present and start() can run.
    virtual bool available() const = 0;
    // Starts converting input to output, replacing output if it exists.
    // Reports through progressChanged() and finished(); never blocks.
    virtual void start(const QString &input, const QString &output) = 0;
    // Stops a running conversion; finished(false) follows. A no-op when idle.
    virtual void cancel() = 0;
    virtual bool isRunning() const = 0;

signals:
    // Percent complete, 0 to 100; -1 when the fraction is unknown (no
    // duration could be probed), so the caller can spin an endless bar.
    void progressChanged(int percent);
    // The conversion ended: true only when output was written by a program
    // that exited cleanly and the user did not cancel.
    void finished(bool ok);
};
