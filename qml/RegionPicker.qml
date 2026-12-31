import QtQuick

// Opens the RegionSelector on the recorded screen. Shared by the sidebar and the floating bubble.
QtObject {
    id: picker

    function open() {
        const screens = Devices.screens;
        let entry = screens.length > 0 ? screens[0] : null;
        for (let i = 0; i < screens.length; i++) {
            if (screens[i].id === RecordingSettings.screenId) {
                entry = screens[i];
            }
        }
        if (entry === null) {
            return;
        }
        picker.selector.createObject(null, {
            screenId: entry.id,
            screenGeometry: entry.geometry,
            pixelRatio: entry.pixelRatio
        }).show();
    }

    readonly property Component selector: Component {
        RegionSelector {
            onClosing: destroy()
        }
    }
}
