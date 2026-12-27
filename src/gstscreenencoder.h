#pragma once

#include <QStringList>

#include "screenencoder.h"

class QProcess;

// Reads the portal's PipeWire node with gst-launch-1.0's pipewiresrc and
// encodes it to a continuous MPEG-TS stream on stdout: H.264 with x264 at
// zerolatency (no B-frames, a keyframe every second, at most 30 fps), which
// is what keeps the TV a second or so behind the screen instead of a
// buffer behind it. GStreamer is the bridge because ffmpeg has no PipeWire
// input device to read the portal's node with; the codec is libx264 either
// way. Chunks arrive via dataReady() for the live server to feed the TV.
class GstScreenEncoder : public ScreenEncoder {
    Q_OBJECT

public:
    explicit GstScreenEncoder(QObject *parent = nullptr);
    ~GstScreenEncoder() override;

    void start(quint32 pipewireNodeId) override;
    void stop() override;

    // Pure, so the pipeline's shape is testable without a display: the
    // program is gst-launch-1.0 and these are its arguments for one node.
    static QStringList gstArgs(quint32 pipewireNodeId);

private:
    QProcess *m_process;
    // A stop the caller asked for is not a failure: finished() only reports
    // a process that ended on its own.
    bool m_stopping = false;
};
