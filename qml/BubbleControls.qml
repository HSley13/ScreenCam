import QtQuick
import QtQuick.Controls
import Qt.labs.platform as Platform

// The pill under the floating bubble before recording: start, and what to record (a screen,
// a window or an area) without going back to the main window.
Rectangle {
    id: pill

    property real targetMaxWidth: 220
    // A native menu is open: the pill stays while the mouse is in it.
    readonly property bool menuOpen: screenMenu.shown || windowMenu.shown
    readonly property string shortcutText: Qt.platform.os === "osx" ? "⌘⇧R" : "Ctrl+Shift+R"

    implicitWidth: row.implicitWidth + 24
    implicitHeight: 56
    radius: height / 2
    color: Theme.surface
    border.width: 2
    border.color: Recorder.errorString.length > 0 ? Theme.warning : Theme.stroke

    component TargetChip: Rectangle {
        id: chip

        signal clicked()
        property string text
        property bool selected: false

        implicitWidth: chipLabel.implicitWidth + 16
        implicitHeight: 22
        radius: height / 2
        color: selected ? Theme.accentSoft : chipArea.containsMouse ? Theme.surfaceRaised : "transparent"
        border.width: 1
        border.color: selected ? Theme.accent : Theme.stroke

        Label {
            id: chipLabel
            anchors.centerIn: parent
            text: chip.text
            color: chip.selected ? Theme.text : Theme.textMuted
            font.pixelSize: 11
            font.weight: chip.selected ? Font.DemiBold : Font.Normal
        }

        MouseArea {
            id: chipArea
            anchors.fill: parent
            hoverEnabled: true
            cursorShape: Qt.PointingHandCursor
            onClicked: chip.clicked()
        }
    }

    Row {
        id: row
        anchors.centerIn: parent
        spacing: 10

        RecordingControls.PillButton {
            tint: Theme.record
            tip: qsTr("Start recording (%1)").arg(pill.shortcutText)
            onClicked: Recorder.start()

            Rectangle {
                anchors.centerIn: parent
                width: 12
                height: 12
                radius: 6
                color: "white"
            }
        }

        Column {
            anchors.verticalCenter: parent.verticalCenter
            spacing: 4

            Row {
                spacing: 4

                TargetChip {
                    text: Devices.screens.length > 1 ? qsTr("Screen ▾") : qsTr("Screen")
                    selected: RecordingSettings.captureTarget === RecordingSettings.Screen
                    onClicked: {
                        if (Devices.screens.length > 1) {
                            screenMenu.open();
                        } else {
                            RecordingSettings.captureTarget = RecordingSettings.Screen;
                        }
                    }
                }

                TargetChip {
                    text: qsTr("Window ▾")
                    selected: RecordingSettings.captureTarget === RecordingSettings.Window
                    onClicked: {
                        Capture.refreshWindows();
                        windowMenu.open();
                    }
                }

                TargetChip {
                    text: qsTr("Area…")
                    selected: RecordingSettings.captureTarget === RecordingSettings.Region
                    onClicked: regionPicker.open()
                }
            }

            Label {
                width: Math.min(implicitWidth, pill.targetMaxWidth)
                elide: Text.ElideRight
                color: Recorder.errorString.length > 0 ? Theme.warning : Theme.textMuted
                font.pixelSize: 11
                text: Recorder.errorString.length > 0 ? Recorder.errorString : Capture.targetLabel
            }
        }
    }

    RegionPicker {
        id: regionPicker
    }

    // An error about the previous choice no longer applies.
    Connections {
        target: RecordingSettings
        function onCaptureTargetChanged() {
            Recorder.clearError();
        }
        function onScreenIdChanged() {
            Recorder.clearError();
        }
        function onRegionChanged() {
            Recorder.clearError();
        }
    }

    Platform.Menu {
        id: screenMenu

        property bool shown: false
        onAboutToShow: shown = true
        onAboutToHide: shown = false

        Instantiator {
            model: Devices.screens
            delegate: Platform.MenuItem {
                required property var modelData
                text: modelData.name
                checkable: true
                checked: RecordingSettings.captureTarget === RecordingSettings.Screen
                         && RecordingSettings.screenId === modelData.id
                onTriggered: {
                    RecordingSettings.screenId = modelData.id;
                    RecordingSettings.captureTarget = RecordingSettings.Screen;
                }
            }
            onObjectAdded: (index, object) => screenMenu.insertItem(index, object)
            onObjectRemoved: (index, object) => screenMenu.removeItem(object)
        }
    }

    Platform.Menu {
        id: windowMenu

        property bool shown: false
        onAboutToShow: shown = true
        onAboutToHide: shown = false

        Instantiator {
            model: Capture.windows
            delegate: Platform.MenuItem {
                required property var modelData
                text: modelData.name
                checkable: true
                checked: RecordingSettings.captureTarget === RecordingSettings.Window
                         && Capture.selectedWindow === modelData.id
                onTriggered: {
                    Capture.selectedWindow = modelData.id;
                    RecordingSettings.captureTarget = RecordingSettings.Window;
                    Recorder.clearError();
                }
            }
            onObjectAdded: (index, object) => windowMenu.insertItem(index, object)
            onObjectRemoved: (index, object) => windowMenu.removeItem(object)
        }

        Platform.MenuItem {
            visible: Capture.windows.length === 0
            enabled: false
            text: qsTr("No app windows found")
        }
    }
}
