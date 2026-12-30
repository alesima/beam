// beam — cast a stream (from Stremio, via VLC) to the TV on this network.

#include <QCoreApplication>
#include <QEventLoop>
#include <QGuiApplication>
#include <QIcon>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeySequence>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTimer>
#include <QUrl>

#include <csignal>
#include <cstdio>

#include "backend.h"
#include "portalfilepicker.h"
#include "theme.h"
#include "translator.h"

namespace {

volatile std::sig_atomic_t stopRequested = 0;
void handleStopSignal(int) {
    stopRequested = 1;
}

const char *usageText =
    "Beam — cast a stream to the TV on this network\n"
    "\n"
    "Usage:\n"
    "  beam open                     Open the window (default)\n"
    "  beam check [--json]           Scan for a DLNA TV on this network\n"
    "  beam source [--json]          Print the Stremio stream VLC is playing\n"
    "  beam cast <url> [--title T] [--tv <description-url>] [--convert] [--json]\n"
    "                                  Play a URL on the TV (detects the Stremio\n"
    "                                  stream when no URL is given). With\n"
    "                                  --convert, a stream the TV rejects for\n"
    "                                  its format is transcoded to MP4 with\n"
    "                                  ffmpeg and the MP4 is cast instead. A\n"
    "                                  .m3u/.m3u8 file or URL casts as a queue,\n"
    "                                  item by item; this process then stays\n"
    "                                  alive advancing it until Ctrl+C\n"
    "  beam cast-screen [--tv <url>] [--json]\n"
    "                                  Cast the screen (asks through the\n"
    "                                  screencast portal which one to share)\n"
    "  beam pause [--tv <url>] [--json]\n"
    "                                  Pause or resume playback on the TV\n"
    "  beam stop [--tv <url>] [--json]\n"
    "                                  Stop playback on the TV\n"
    "  beam status [--tv <url>] [--json]\n"
    "                                  Report the TV's playback state, position,\n"
    "                                  duration and volume\n"
    "  beam volume <0-100> [--tv <url>] [--json]\n"
    "                                  Set the TV's volume\n"
    "  beam mute [--tv <url>] [--json]\n"
    "                                  Mute the TV\n"
    "  beam unmute [--tv <url>] [--json]\n"
    "                                  Unmute the TV\n"
    "  beam seek <seconds|HH:MM:SS> [--tv <url>] [--json]\n"
    "                                  Seek to a position (fails on TVs that\n"
    "                                  refuse Seek, like the Samsung UN43NU7100)\n"
    "\n"
    "Exit code 0 means the command did its job; 1 means it could not.\n";

// Runs the event loop until pred() holds or the timeout passes; returns pred().
bool waitUntil(const std::function<bool()> &pred, int timeoutMs) {
    if (pred())
        return true;
    QEventLoop loop;
    QTimer timer;
    timer.setInterval(100);
    QObject::connect(&timer, &QTimer::timeout, &loop, [&loop, &pred] {
        if (pred())
            loop.quit();
    });
    QTimer::singleShot(timeoutMs, &loop, &QEventLoop::quit);
    timer.start();
    loop.exec();
    return pred();
}

QString flagValue(const QStringList &args, const QString &flag) {
    const int at = args.indexOf(flag);
    return at >= 0 && at + 1 < args.size() ? args.at(at + 1) : QString();
}

void printJson(const QJsonObject &object) {
    std::printf("%s\n", QJsonDocument(object).toJson(QJsonDocument::Compact).constData());
}

int runCli(Backend &backend, const QStringList &args) {
    const QString command = args.value(1);
    const bool json = args.contains("--json");
    const QString tvOption = flagValue(args, "--tv");
    const int timeoutMs = flagValue(args, "--timeout").toInt() * 1000 > 0
                              ? flagValue(args, "--timeout").toInt() * 1000
                              : 30000;

    // Waits for one Backend finished-signal, disconnecting afterwards so the
    // lambda, which captures stack flags by reference, can never fire again.
    auto waitSignal = [&](auto signal, int timeout, bool *result = nullptr) -> bool {
        bool done = false;
        const QMetaObject::Connection connection =
            QObject::connect(&backend, signal, &backend, [&, result](bool value) {
                if (result)
                    *result = value;
                done = true;
            });
        const bool arrived = waitUntil([&] { return done; }, timeout);
        QObject::disconnect(connection);
        return arrived;
    };
    auto ensureTv = [&]() -> bool {
        if (!tvOption.isEmpty()) {
            backend.setDescriptionUrl(tvOption);
            bool done = false;
            bool found = false;
            backend.fetchDescription(QUrl(tvOption), [&](bool ok) {
                found = ok;
                done = true;
            });
            return waitUntil([&] { return done; }, timeoutMs) && found;
        }
        if (!backend.tvDescriptionUrl().isEmpty() && backend.selectedTvIndex() >= 0) {
            // A saved TV answers at its known address in one request; only
            // a miss pays for a scan.
            bool done = false;
            bool found = false;
            backend.fetchDescription(QUrl(backend.tvDescriptionUrl()), [&](bool ok) {
                found = ok;
                done = true;
            });
            if (waitUntil([&] { return done; }, timeoutMs) && found)
                return true;
        }
        bool scanned = false;
        backend.scan();
        return waitSignal(&Backend::scanFinished, timeoutMs, &scanned) && scanned;
    };
    auto refresh = [&]() -> bool {
        bool ok = false;
        backend.refreshState();
        return waitSignal(&Backend::actionFinished, 15000, &ok) && ok;
    };
    auto stateName = [&]() {
        if (backend.playing())
            return QStringLiteral("playing");
        if (backend.paused())
            return QStringLiteral("paused");
        return QStringLiteral("stopped");
    };
    auto queueJson = [&]() {
        QJsonArray queue;
        for (const QVariant &item : backend.queue()) {
            const QVariantMap entry = item.toMap();
            queue.append(QJsonObject{{"url", entry.value("url").toString()},
                                     {"label", entry.value("label").toString()}});
        }
        return queue;
    };
    auto report = [&](const QJsonObject &extra) {
        QJsonObject object = extra;
        if (!backend.queue().isEmpty()) {
            object["queue"] = queueJson();
            object["queueIndex"] = backend.queueIndex();
        }
        object["state"] = stateName();
        object["tv"] = backend.tvName();
        object["positionSeconds"] = backend.positionSeconds();
        object["durationSeconds"] = backend.durationSeconds();
        object["seekSupported"] = backend.seekSupported();
        if (backend.volumeAvailable()) {
            object["volume"] = backend.volume();
            object["muted"] = backend.muted();
        }
        if (json)
            printJson(object);
        else {
            std::printf("TV: %s (model %s)\nState: %s\n", qPrintable(backend.tvName()),
                        qPrintable(backend.tvModel()), qPrintable(stateName()));
            if (backend.durationSeconds() > 0 || backend.positionSeconds() > 0)
                std::printf("Position: %s / %s\nSeek: %s\n",
                            qPrintable(Backend::secondsToHms(backend.positionSeconds())),
                            qPrintable(Backend::secondsToHms(backend.durationSeconds())),
                            backend.seekSupported() ? "supported" : "not supported");
            if (backend.volumeAvailable())
                std::printf("Volume: %d%s\n", backend.volume(), backend.muted() ? " (muted)" : "");
        }
    };
    // Invokes a Backend action and waits for its actionFinished, connecting
    // first because an action refused before any network call can finish
    // synchronously, before a later connect would ever hear it.
    auto invokeAndWait = [&](auto invoke) -> bool {
        bool done = false;
        bool ok = false;
        const QMetaObject::Connection connection =
            QObject::connect(&backend, &Backend::actionFinished, &backend, [&](bool value) {
                ok = value;
                done = true;
            });
        invoke();
        const bool arrived = waitUntil([&] { return done; }, 15000);
        QObject::disconnect(connection);
        return arrived && ok;
    };
    // The TV downloads from this process, so a cast it hosts (a file, the
    // screen) stays alive until Ctrl+C, then stops the TV on the way out.
    auto stayAliveHosting = [&](const char *message) {
        std::signal(SIGINT, handleStopSignal);
        std::signal(SIGTERM, handleStopSignal);
        if (!json)
            std::printf("%s\n", message);
        while (!stopRequested)
            waitUntil([&] { return stopRequested != 0; }, 3600000);
        backend.stop();
        waitUntil([&] { return !backend.playing() && !backend.paused(); }, 10000);
    };
    auto firstArgument = [&]() {
        for (int i = 2; i < args.size(); ++i) {
            if (!args.at(i).startsWith('-') && !args.value(i - 1).startsWith('-'))
                return args.at(i);
        }
        return QString();
    };

    if (command == "check") {
        bool scanned = false;
        backend.scan();
        // A saved TV stays selected after a missed scan, so the scan's own
        // verdict, not tvFound, says whether anything answered just now.
        const bool found = waitSignal(&Backend::scanFinished, timeoutMs, &scanned) && scanned;
        if (json) {
            printJson({{"found", found},
                       {"tv", found ? backend.tvName() : QString()},
                       {"model", found ? backend.tvModel() : QString()}});
        } else if (found) {
            std::printf("Found: %s (%s)\n", qPrintable(backend.tvName()), qPrintable(backend.tvModel()));
        } else {
            std::fprintf(stderr, "No DLNA TV found on this network.\n");
        }
        return found ? 0 : 1;
    }

    if (command == "source") {
        backend.detectStream();
        const QString detected = backend.detectedSource().isEmpty() ? backend.sourceUrl() : backend.detectedSource();
        if (!backend.streamDetected() && detected.isEmpty()) {
            if (!json)
                std::fprintf(stderr, "No stream is playing in VLC or mpv.\n");
            else
                printJson({{"found", false}});
            return 1;
        }
        if (json) {
            QJsonObject object{{"found", true}, {"url", detected}, {"label", backend.sourceLabel()}};
            if (!backend.queue().isEmpty()) {
                object["queue"] = queueJson();
                object["queueIndex"] = backend.queueIndex();
            }
            printJson(object);
        }
        else
            std::printf("%s\n", qPrintable(detected));
        return 0;
    }

    if (command == "cast") {
        QString url;
        for (int i = 2; i < args.size(); ++i) {
            if (!args.at(i).startsWith('-') && !args.value(i - 1).startsWith('-'))
                url = args.at(i);
        }
        if (url.isEmpty()) {
            backend.detectStream();
            url = backend.sourceUrl();
        }
        if (url.isEmpty()) {
            std::fprintf(stderr, "No stream URL given and none detected.\n");
            return 1;
        }
        if (!ensureTv())
            return 1;
        backend.setSourceUrl(url);
        const QString title = flagValue(args, "--title");
        if (!title.isEmpty())
            backend.setSourceLabel(title);
        bool ok = false;
        backend.cast();
        if (!waitSignal(&Backend::castFinished, 60000, &ok) || !ok) {
            if (args.contains("--convert") && backend.convertOffered()) {
                // The TV rejected the format: convert to MP4 (as long as
                // that takes) and cast the result. Both finishes are
                // connected before converting, which can complete
                // synchronously on a refused start.
                bool converted = false;
                bool convertOk = false;
                bool castAgain = false;
                bool castOk = false;
                const auto convertedConnection = QObject::connect(
                    &backend, &Backend::convertFinished, &backend, [&](bool value) {
                        convertOk = value;
                        converted = true;
                    });
                const auto castConnection = QObject::connect(
                    &backend, &Backend::castFinished, &backend, [&](bool value) {
                        if (converted) {
                            castOk = value;
                            castAgain = true;
                        }
                    });
                backend.convertToMp4();
                const bool settled =
                    waitUntil([&] { return castAgain || (converted && !convertOk); }, 3600000);
                QObject::disconnect(convertedConnection);
                QObject::disconnect(castConnection);
                ok = settled && converted && convertOk && castOk;
            }
            if (!ok) {
                std::fprintf(stderr, "The TV did not start playback: %s\n", qPrintable(backend.statusText()));
                if (backend.convertOffered() && !args.contains("--convert"))
                    std::fprintf(stderr, "This looks like a format the TV cannot play. "
                                         "Re-run with --convert to transcode it to MP4.\n");
                return 1;
            }
        }
        refresh();
        report({{"url", url}});
        if (!backend.playing() && !backend.paused())
            return 1;
        if (backend.queue().size() > 1)
            // Advancing the queue happens here, on this process's polls:
            // leaving now would strand the TV on the first item.
            stayAliveHosting("Playing the queue from this process. Ctrl+C stops.");
        else if (backend.servingFile() || backend.screenCasting())
            stayAliveHosting("Serving the file from this process. Ctrl+C stops.");
        return 0;
    }

    if (command == "cast-screen") {
        if (!ensureTv())
            return 1;
        bool ok = false;
        backend.castScreen();
        if (!waitSignal(&Backend::castFinished, 60000, &ok) || !ok) {
            std::fprintf(stderr, "The screen did not reach the TV: %s\n", qPrintable(backend.statusText()));
            return 1;
        }
        refresh();
        report({{"screen", true}});
        if (!backend.playing() && !backend.paused())
            return 1;
        stayAliveHosting("Casting the screen from this process. Ctrl+C stops.");
        return 0;
    }

    if (command == "pause") {
        if (!ensureTv() || !refresh())
            return 1;
        backend.pauseToggle();
        const bool toggled = waitSignal(&Backend::actionFinished, 15000);
        refresh();
        report({});
        return toggled ? 0 : 1;
    }

    if (command == "stop") {
        if (!ensureTv())
            return 1;
        backend.stop();
        const bool stopped = waitSignal(&Backend::actionFinished, 30000);
        refresh();
        report({});
        return stopped ? 0 : 1;
    }

    if (command == "volume") {
        if (!ensureTv())
            return 1;
        bool numberOk = false;
        const int percent = firstArgument().toInt(&numberOk);
        if (!numberOk || percent < 0 || percent > 100) {
            std::fprintf(stderr, "Volume must be a number from 0 to 100.\n");
            return 1;
        }
        const bool done = invokeAndWait([&] { backend.setVolume(percent); });
        refresh();
        report({});
        return done ? 0 : 1;
    }

    if (command == "mute" || command == "unmute") {
        if (!ensureTv())
            return 1;
        const bool done = invokeAndWait([&] { backend.setMuted(command == "mute"); });
        refresh();
        report({});
        return done ? 0 : 1;
    }

    if (command == "seek") {
        if (!ensureTv())
            return 1;
        const QString target = firstArgument();
        int seconds = -1;
        if (target.contains(':')) {
            seconds = Backend::hmsToSeconds(target);
        } else {
            bool numberOk = false;
            const int value = target.toInt(&numberOk);
            if (numberOk)
                seconds = value;
        }
        if (seconds < 0) {
            std::fprintf(stderr, "Seek needs seconds or HH:MM:SS.\n");
            return 1;
        }
        const bool done = invokeAndWait([&] { backend.seekTo(seconds); });
        refresh();
        report({});
        return done ? 0 : 1;
    }

    if (command == "status") {
        if (!ensureTv() || !refresh())
            return 1;
        report({});
        return 0;
    }

    std::fprintf(stderr, "%s", usageText);
    return 2;
}

} // namespace

int main(int argc, char *argv[]) {
    QStringList args;
    for (int i = 0; i < argc; ++i)
        args << QString::fromLocal8Bit(argv[i]);
    const bool cli = args.size() > 1 && args.at(1) != "open";
    if (cli)
        qputenv("QT_QPA_PLATFORM", "offscreen");

    QGuiApplication app(argc, argv);
    app.setApplicationName("beam");
    app.setApplicationVersion("0.1.0");

    // Matches the window to beam.desktop, so the compositor (Wayland app_id)
    // and the launcher pick up the installed icon. The compiled-in copy covers
    // a run from build/, and needs qt6-svg's icon engine.
    app.setDesktopFileName("beam");
    app.setWindowIcon(QIcon::fromTheme("beam", QIcon(":/beam.svg")));

    QQuickStyle::setStyle("Material");

    // Installed before anything is translated, and every qsTr() binding is
    // re-evaluated when the Omarchy language changes.
    Translator translator;
    app.installTranslator(&translator);

    Theme theme;
    PortalFilePicker picker;
    Backend backend(&picker);
    QObject::connect(&translator, &Translator::changed, &backend, &Backend::retranslate);

    if (args.contains("--help") || args.contains("-h")) {
        std::printf("%s", usageText);
        return 0;
    }
    if (args.contains("--version")) {
        std::printf("beam 0.1.0\n");
        return 0;
    }
    if (cli)
        return runCli(backend, args);

    backend.start();

    QQmlApplicationEngine engine;
    QObject::connect(&translator, &Translator::changed, &engine, &QQmlEngine::retranslate);
    engine.rootContext()->setContextProperty("translator", &translator);
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("backend", &backend);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;

    // `omarchy agent look app` runs the app offscreen with these set, to see
    // the window without a display: size it to OMARCHY_LOOK_SIZE when given,
    // press the keys in OMARCHY_LOOK_KEYS through the window's Shortcuts,
    // save it once it has settled, and quit.
    if (const QString shot = qEnvironmentVariable("OMARCHY_LOOK_SCREENSHOT"); !shot.isEmpty()) {
        const QStringList size = qEnvironmentVariable("OMARCHY_LOOK_SIZE").split('x');
        if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()); window && size.size() == 2)
            window->resize(size[0].toInt(), size[1].toInt());
        const QStringList keys = qEnvironmentVariable("OMARCHY_LOOK_KEYS").split(' ', Qt::SkipEmptyParts);
        for (int i = 0; i < keys.size(); ++i) {
            QTimer::singleShot(800 + i * 300, &app, [&engine, key = QKeySequence(keys[i])] {
                for (QObject *shortcut : engine.rootObjects().constFirst()->findChildren<QObject *>()) {
                    if (qstrcmp(shortcut->metaObject()->className(), "QQuickShortcut") == 0
                        && shortcut->property("enabled").toBool()
                        && QKeySequence(shortcut->property("sequence").toString()) == key) {
                        QMetaObject::invokeMethod(shortcut, "activated");
                        break;
                    }
                }
            });
        }
        const int delay = qEnvironmentVariableIsSet("OMARCHY_LOOK_DELAY_MS") ? qEnvironmentVariableIntValue("OMARCHY_LOOK_DELAY_MS") : 1500;
        QTimer::singleShot(800 + keys.size() * 300 + delay, &app, [&engine, shot] {
            if (auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst()))
                window->grabWindow().save(shot);
            QCoreApplication::quit();
        });
    }

    return app.exec();
}
