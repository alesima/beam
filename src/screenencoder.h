#pragma once

#include <QByteArray>
#include <QObject>

// Turns a captured screen into a continuous MPEG-TS byte stream: started()
// once the encoder is running, dataReady() with each chunk of encoded
// video, failed() when encoding stops on its own (a stop() the caller asked
// for is not a failure). The GStreamer implementation lives in
// gstscreenencoder.{h,cpp}; tests inject a fake.
class ScreenEncoder : public QObject {
    Q_OBJECT

public:
    explicit ScreenEncoder(QObject *parent = nullptr) : QObject(parent) {}
    ~ScreenEncoder() override = default;

    virtual void start(quint32 pipewireNodeId) = 0;
    virtual void stop() = 0;

signals:
    void started();
    void dataReady(const QByteArray &data);
    void failed(const QString &message);
};
