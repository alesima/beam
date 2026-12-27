#pragma once

#include <QObject>

// The screen selector Beam needs, narrowed like the file picker: ask the
// user (through the XDG desktop portal's screencast dialog) for one screen
// or window to share, and report the PipeWire node that carries it. The
// portal implementation lives in portalscreencapturer.{h,cpp}; tests inject
// a fake. A session stays open from selection until releaseScreen(), which
// is what keeps the shared stream alive on the portal's side.
class ScreenCapturer : public QObject {
    Q_OBJECT

public:
    explicit ScreenCapturer(QObject *parent = nullptr) : QObject(parent) {}
    ~ScreenCapturer() override = default;

    virtual void requestScreen() = 0;
    // Ends any pending request and closes the portal session, if one is open.
    virtual void releaseScreen() = 0;

signals:
    void screenSelected(quint32 pipewireNodeId);
    void failed(const QString &message);
    void cancelled();
};
