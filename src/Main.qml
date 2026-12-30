import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Layouts

ApplicationWindow {
    id: win
    width: 680
    height: 840
    minimumWidth: 560
    minimumHeight: 540
    visible: true
    title: "Beam"
    color: theme.background

    Material.theme: theme.light ? Material.Light : Material.Dark
    Material.accent: theme.accent
    Material.background: theme.background
    Material.foreground: theme.foreground

    readonly property bool rightToLeft: Qt.application.layoutDirection === Qt.RightToLeft
    // Single-key shortcuts give way while the URL field has the keyboard, or
    // typing stretches of text would fire them.
    readonly property bool typing: urlField.activeFocus

    // The position labels are the one place a clock is drawn by hand; the
    // backend speaks seconds, the window speaks h:mm:ss.
    function formatTime(seconds) {
        const total = Math.max(0, Math.floor(seconds));
        const hours = Math.floor(total / 3600);
        const minutes = Math.floor((total % 3600) / 60);
        const secs = total % 60;
        const mm = (minutes < 10 ? "0" : "") + minutes;
        const ss = (secs < 10 ? "0" : "") + secs;
        return hours > 0 ? hours + ":" + mm + ":" + ss : minutes + ":" + ss;
    }

    onActiveChanged: backend.setMonitoring(active)

    Shortcut { sequence: "?"; enabled: !win.typing; onActivated: help.opened ? help.close() : help.open() }
    Shortcut { sequence: "Q"; enabled: !win.typing; onActivated: Qt.quit() }
    Shortcut {
        sequence: "Space"
        enabled: !win.typing
        onActivated: {
            if (backend.playing || backend.paused)
                backend.pauseToggle();
            else if (backend.tvFound && urlField.text.trim() !== "")
                backend.cast();
        }
    }
    Shortcut { sequence: "Ctrl+D"; onActivated: backend.detectStream() }
    Shortcut { sequence: "Ctrl+R"; onActivated: backend.scan() }
    Shortcut {
        sequence: "M"
        enabled: !win.typing && backend.volumeAvailable && !backend.busy
        onActivated: backend.setMuted(!backend.muted)
    }
    Shortcut { sequence: "A"; enabled: !win.typing; onActivated: backend.autoCast = !backend.autoCast }

    Item {
        anchors.fill: parent
        LayoutMirroring.enabled: win.rightToLeft
        LayoutMirroring.childrenInherit: true

        ColumnLayout {
            anchors.fill: parent
            anchors.margins: 24
            spacing: 12

            Label {
                text: qsTr("Cast to your TV")
                font.pixelSize: 28
                font.bold: true
            }

            Label {
                objectName: "status"
                Layout.fillWidth: true
                wrapMode: Text.Wrap
                text: backend.statusText
                color: theme.colors.muted || theme.foreground
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Label {
                    Layout.preferredWidth: 110
                    text: qsTr("TV")
                    font.bold: true
                }
                ComboBox {
                    objectName: "tvCombo"
                    Layout.fillWidth: true
                    visible: backend.knownTvs.length > 0
                    enabled: !backend.busy && !backend.scanning && !backend.playing && !backend.paused
                    model: backend.knownTvs
                    textRole: "name"
                    currentIndex: backend.selectedTvIndex
                    focusPolicy: Qt.NoFocus
                    Material.roundedScale: theme.radius
                    onActivated: index => backend.selectKnownTv(index)
                }
                Label {
                    objectName: "tvName"
                    Layout.fillWidth: true
                    visible: backend.knownTvs.length === 0
                    text: backend.tvFound ? backend.tvName : qsTr("Not found")
                    elide: Text.ElideRight
                }
                Button {
                    objectName: "scanButton"
                    text: qsTr("Scan")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    enabled: !backend.scanning
                    onClicked: backend.scan()
                }
            }

            RowLayout {
                Layout.leftMargin: 122
                spacing: 12

                Label {
                    Layout.fillWidth: true
                    visible: backend.tvModel !== ""
                    text: backend.tvModel
                    color: theme.colors.muted || theme.foreground
                    elide: Text.ElideRight
                }
                Label {
                    objectName: "tvUnavailable"
                    visible: backend.selectedTvUnavailable
                    text: qsTr("Unavailable")
                    color: theme.colors.red || theme.foreground
                }
                Item { Layout.fillWidth: true }
            }

            ColumnLayout {
                Layout.fillWidth: true
                visible: backend.discoveredTvs.length > 0
                spacing: 4

                Label { text: qsTr("TV"); font.bold: true }
                Repeater {
                    model: backend.discoveredTvs

                    delegate: RowLayout {
                        required property int index
                        required property var modelData
                        Layout.fillWidth: true
                        spacing: 12

                        CheckBox {
                            objectName: "tvSelectBox"
                            checked: modelData.selected
                            enabled: !backend.busy && !backend.playing && !backend.paused
                            focusPolicy: Qt.NoFocus
                            Material.roundedScale: theme.radius
                            onToggled: backend.setTvSelected(index, checked)
                        }
                        Label {
                            Layout.fillWidth: true
                            text: modelData.name
                            elide: Text.ElideRight
                        }
                        Label {
                            visible: modelData.status !== ""
                            text: modelData.status
                            color: theme.colors.muted || theme.foreground
                            elide: Text.ElideRight
                        }
                    }
                }
            }

            TextField {
                id: urlField
                objectName: "urlField"
                Layout.fillWidth: true
                placeholderText: qsTr("Stream URL")
                Material.roundedScale: theme.radius
                text: backend.sourceUrl
                onTextEdited: backend.sourceUrl = text
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Button {
                    objectName: "detectButton"
                    text: qsTr("Detect from Stremio")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onClicked: backend.detectStream()
                }
                Button {
                    objectName: "fileButton"
                    text: qsTr("Cast a file…")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    onClicked: backend.castFile()
                }
                Button {
                    objectName: "screenButton"
                    text: qsTr("Cast screen…")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    enabled: backend.tvFound && !backend.busy && !backend.screenCasting
                    onClicked: backend.castScreen()
                }
                Label {
                    Layout.fillWidth: true
                    visible: backend.streamDetected
                    text: backend.sourceLabel !== "" ? backend.sourceLabel : qsTr("Stremio stream")
                    color: theme.colors.muted || theme.foreground
                    elide: Text.ElideRight
                }
                Label {
                    objectName: "screenLabel"
                    visible: backend.screenCasting
                    text: qsTr("Screen cast")
                    color: theme.colors.muted || theme.foreground
                    elide: Text.ElideRight
                }
            }

            CheckBox {
                objectName: "autoCastToggle"
                text: qsTr("Auto-cast new streams")
                Material.roundedScale: theme.radius
                focusPolicy: Qt.NoFocus
                checked: backend.autoCast
                onToggled: backend.autoCast = checked
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12

                Button {
                    id: castButton
                    objectName: "castButton"
                    text: qsTr("Cast")
                    highlighted: true
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    enabled: backend.tvFound && urlField.text.trim() !== "" && !backend.busy
                    onClicked: backend.cast()
                    contentItem: Label {
                        text: castButton.text
                        font: castButton.font
                        color: castButton.enabled ? theme.accentForeground : (theme.colors.muted || theme.foreground)
                        horizontalAlignment: Text.AlignHCenter
                        verticalAlignment: Text.AlignVCenter
                    }
                }
                Button {
                    objectName: "pauseButton"
                    text: backend.playing ? qsTr("Pause") : qsTr("Resume")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    enabled: (backend.playing || backend.paused) && !backend.busy
                    onClicked: backend.pauseToggle()
                }
                Button {
                    objectName: "stopButton"
                    text: qsTr("Stop")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    enabled: (backend.playing || backend.paused || backend.reconnecting) && !backend.busy
                    onClicked: backend.stop()
                }
                Item { Layout.fillWidth: true }
            }

            // A codec rejection (or a stop right after Play) offers the
            // conversion right here, next to Cast; while it runs, its
            // progress and a way out replace the offer.
            RowLayout {
                Layout.fillWidth: true
                spacing: 12
                visible: backend.convertOffered || backend.converting

                Button {
                    objectName: "convertButton"
                    text: qsTr("Convert to MP4")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    visible: backend.convertOffered && !backend.converting
                    enabled: backend.tvFound && !backend.busy
                    onClicked: backend.convertToMp4()
                }
                Label {
                    Layout.fillWidth: true
                    visible: backend.convertOffered && !backend.converting
                    text: qsTr("The TV may not support this stream's format.")
                    color: theme.colors.muted || theme.foreground
                    wrapMode: Text.Wrap
                }
                ProgressBar {
                    objectName: "convertProgress"
                    Layout.fillWidth: true
                    visible: backend.converting
                    focusPolicy: Qt.NoFocus
                    from: 0
                    to: 100
                    value: Math.max(0, backend.convertProgress)
                    indeterminate: backend.convertProgress < 0
                }
                Button {
                    objectName: "cancelConvertButton"
                    text: qsTr("Cancel")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    visible: backend.converting
                    onClicked: backend.cancelConvert()
                }
            }

            // The sliders are synced by hand, not bound: a bound value would
            // fight the thumb while it is being dragged, and a poll landing
            // mid-drag would snap it back. While pressed, the backend's word
            // waits; on release, the slider's word goes to the TV.
            Connections {
                target: backend
                function onPositionChanged() {
                    if (!positionSlider.pressed)
                        positionSlider.value = backend.positionSeconds;
                }
                function onVolumeChanged() {
                    if (!volumeSlider.pressed)
                        volumeSlider.value = backend.volume;
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12
                visible: backend.playing || backend.paused

                Slider {
                    id: positionSlider
                    objectName: "positionSlider"
                    Layout.fillWidth: true
                    from: 0
                    to: backend.durationSeconds
                    // Dragging is offered only once the TV has accepted a
                    // Seek; a TV that refuses (the Samsung UN43NU7100)
                    // still shows its position here, thumb disabled.
                    enabled: backend.seekSupported && backend.durationSeconds > 0 && !backend.busy
                    focusPolicy: Qt.NoFocus
                    onPressedChanged: {
                        if (!pressed)
                            backend.seekTo(Math.round(value));
                    }
                }
                Label {
                    objectName: "positionLabel"
                    Layout.preferredWidth: 64
                    text: positionSlider.pressed ? win.formatTime(positionSlider.value) : win.formatTime(backend.positionSeconds)
                    horizontalAlignment: Text.AlignRight
                }
                Label {
                    objectName: "durationLabel"
                    Layout.preferredWidth: 72
                    text: backend.durationSeconds > 0 ? win.formatTime(backend.durationSeconds) : "--:--"
                    color: theme.colors.muted || theme.foreground
                }
            }

            RowLayout {
                Layout.fillWidth: true
                spacing: 12
                visible: backend.tvFound

                Label {
                    Layout.preferredWidth: 110
                    text: qsTr("Volume")
                    font.bold: true
                }
                Slider {
                    id: volumeSlider
                    objectName: "volumeSlider"
                    Layout.fillWidth: true
                    from: 0
                    to: 100
                    stepSize: 1
                    enabled: backend.volumeAvailable
                    focusPolicy: Qt.NoFocus
                    onPressedChanged: {
                        if (!pressed)
                            backend.setVolume(Math.round(value));
                    }
                }
                Button {
                    objectName: "muteButton"
                    text: backend.muted ? qsTr("Unmute") : qsTr("Mute")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    enabled: backend.volumeAvailable && !backend.busy
                    onClicked: backend.setMuted(!backend.muted)
                }
                Label {
                    objectName: "volumeLabel"
                    Layout.preferredWidth: 48
                    text: backend.volumeAvailable ? backend.volume.toLocaleString(Qt.locale(), 'f', 0) + "%" : "--%"
                    color: theme.colors.muted || theme.foreground
                }
            }

            // The queue a playlist source became: the current item bold,
            // every item playable now, movable, and removable — except the
            // one on the TV, which stays until playback stops.
            RowLayout {
                Layout.fillWidth: true
                visible: backend.queue.length > 0

                Label {
                    text: qsTr("Queue")
                    font.bold: true
                }
            }

            ListView {
                objectName: "queueList"
                Layout.fillWidth: true
                Layout.preferredHeight: Math.min(contentHeight, 132)
                visible: backend.queue.length > 0
                clip: true
                model: backend.queue

                delegate: Item {
                    required property int index
                    required property var modelData
                    width: ListView.view ? ListView.view.width : 0
                    height: 44

                    RowLayout {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 12

                        Label {
                            Layout.preferredWidth: 32
                            horizontalAlignment: Text.AlignRight
                            text: index + 1
                            color: theme.colors.muted || theme.foreground
                        }
                        Label {
                            Layout.fillWidth: true
                            text: modelData.label !== "" ? modelData.label : modelData.url
                            color: index === backend.queueIndex ? theme.accent : theme.foreground
                            font.bold: index === backend.queueIndex
                            elide: Text.ElideRight
                        }
                        Button {
                            objectName: "queuePlayButton"
                            text: qsTr("Play")
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            enabled: !backend.busy
                                       && !(index === backend.queueIndex && (backend.playing || backend.paused))
                            onClicked: backend.playQueueItem(index)
                        }
                        Button {
                            objectName: "queueUpButton"
                            text: qsTr("Up")
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            enabled: !backend.busy && index > 0
                            onClicked: backend.moveQueueItem(index, index - 1)
                        }
                        Button {
                            objectName: "queueDownButton"
                            text: qsTr("Down")
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            enabled: !backend.busy && index < backend.queue.length - 1
                            onClicked: backend.moveQueueItem(index, index + 1)
                        }
                        Button {
                            objectName: "queueRemoveButton"
                            text: qsTr("Remove")
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            enabled: !backend.busy
                                     && !(index === backend.queueIndex && (backend.playing || backend.paused))
                            onClicked: backend.removeFromQueue(index)
                        }
                    }
                }
            }

            RowLayout {
                Layout.fillWidth: true
                visible: backend.recentSources.length > 0

                Label {
                    text: qsTr("Recent")
                    font.bold: true
                }
                Item { Layout.fillWidth: true }
                Button {
                    objectName: "clearRecentsButton"
                    text: qsTr("Clear")
                    Material.roundedScale: theme.radius
                    focusPolicy: Qt.NoFocus
                    enabled: !backend.busy
                    onClicked: backend.clearRecents()
                }
            }

            ListView {
                objectName: "recentList"
                Layout.fillWidth: true
                Layout.preferredHeight: Math.min(contentHeight, 132)
                visible: backend.recentSources.length > 0
                clip: true
                model: backend.recentSources

                delegate: Item {
                    required property int index
                    required property var modelData
                    width: ListView.view ? ListView.view.width : 0
                    height: 44

                    RowLayout {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.verticalCenter: parent.verticalCenter
                        spacing: 12

                        Label {
                            Layout.fillWidth: true
                            text: modelData.label !== "" ? modelData.label : modelData.url
                            color: modelData.available ? theme.foreground : (theme.colors.muted || theme.foreground)
                            elide: Text.ElideRight
                        }
                        Label {
                            visible: !modelData.available
                            text: qsTr("Unavailable")
                            color: theme.colors.red || theme.foreground
                        }
                        Button {
                            objectName: "recentCastButton"
                            text: qsTr("Cast")
                            Material.roundedScale: theme.radius
                            focusPolicy: Qt.NoFocus
                            enabled: modelData.available && !backend.busy
                            onClicked: backend.castRecent(index)
                        }
                    }
                }
            }

            Item { Layout.fillHeight: true }
        }
    }

    Popup {
        id: help
        objectName: "help"
        anchors.centerIn: Overlay.overlay
        modal: true
        focus: true
        padding: 24
        background: Rectangle {
            color: theme.background
            border.color: theme.colors.selection
            radius: theme.radius
        }

        ColumnLayout {
            spacing: 8
            LayoutMirroring.enabled: win.rightToLeft
            LayoutMirroring.childrenInherit: true

            Repeater {
                model: [
                    { keys: "Space", action: qsTr("Cast, or pause and resume") },
                    { keys: "Ctrl+D", action: qsTr("Detect the Stremio stream") },
                    { keys: "Ctrl+R", action: qsTr("Scan for TVs") },
                    { keys: "M", action: qsTr("Mute or unmute") },
                    { keys: "A", action: qsTr("Turn auto-cast on or off") },
                    { keys: "?", action: qsTr("Show or hide the shortcuts") },
                    { keys: "Q", action: qsTr("Quit") }
                ]
                delegate: RowLayout {
                    required property var modelData
                    spacing: 24

                    Label {
                        Layout.preferredWidth: 64
                        text: modelData.keys
                        color: theme.accent
                        font.bold: true
                    }
                    Label { text: modelData.action }
                }
            }
        }
    }
}
