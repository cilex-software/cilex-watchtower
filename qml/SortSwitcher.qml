import QtQuick
import QtQuick.Layouts
import QtQuick.Controls.Basic as C
import Watchtower

// Shared camera-sort dropdown for both walls — the live wall sub-bar (LiveMonitor.qml)
// and the synchronized 16-camera playback wall header (TopBar.qml when playbackWall is
// active) — so both surfaces expose the exact same five sort orders and never drift.
Rectangle {
    id: ctl

    property string sortMode: "live"
    readonly property bool popupOpen: sortPopup.visible
    readonly property Item popupContent: sortOptionsCol
    signal sortPicked(string mode)

    function open() { sortPopup.open() }     // verification hook
    function close() { sortPopup.close() }

    // Kept as reactive bindings (not static constants) so LanguageController's live
    // retranslate updates both the closed button and every menu row immediately.
    readonly property var sortLabels: ({
        "live":    qsTr("Live first"),
        "ip":      qsTr("IP address"),
        "default": qsTr("Stream order"),
        "status":  qsTr("Status first"),
        "alpha":   qsTr("Alphabetical")
    })

    readonly property var sortOptions: [
        { id: "live",    lbl: qsTr("Live first") },
        { id: "ip",      lbl: qsTr("IP address") },
        { id: "default", lbl: qsTr("Stream order") },
        { id: "status",  lbl: qsTr("Status first") },
        { id: "alpha",   lbl: qsTr("Alphabetical") }
    ]

    Layout.preferredHeight: 38
    implicitHeight: 38
    implicitWidth: sortRow.implicitWidth + 24
    color: Theme.panel
    border.width: 1
    border.color: (sortMa.containsMouse || sortPopup.visible) ? Theme.accent : Theme.line2

    Row {
        id: sortRow
        anchors.centerIn: parent
        spacing: 8
        Text {
            objectName: "sortSwitcherLabel"
            anchors.verticalCenter: parent.verticalCenter
            text: qsTr("Sort: ") + (ctl.sortLabels[ctl.sortMode] || ctl.sortLabels["default"])
            color: Theme.ink
            font.family: Theme.fontSans
            font.pixelSize: 12
        }
        Icon {
            anchors.verticalCenter: parent.verticalCenter
            name: "chev"
            size: 12
            color: Theme.ink3
        }
    }

    MouseArea {
        id: sortMa
        objectName: "sortSwitcherButton"
        anchors.fill: parent
        hoverEnabled: true
        cursorShape: Qt.PointingHandCursor
        onClicked: sortPopup.open()
    }

    C.Popup {
        id: sortPopup
        y: ctl.height + 4
        x: 0
        width: Math.max(168, ctl.width)
        padding: 0
        background: Rectangle { color: Theme.panel; border.color: Theme.line2; border.width: 1 }
        contentItem: Column {
            id: sortOptionsCol
            Repeater {
                model: ctl.sortOptions
                delegate: Rectangle {
                    required property var modelData
                    objectName: "sortOption_" + modelData.id
                    width: sortPopup.width
                    height: 34
                    color: optMa.containsMouse ? Theme.panel2 : "transparent"
                    Text {
                        objectName: "sortOptionLabel_" + modelData.id
                        anchors { left: parent.left; leftMargin: 12; right: parent.right; rightMargin: 12; verticalCenter: parent.verticalCenter }
                        text: modelData.lbl
                        color: ctl.sortMode === modelData.id ? Theme.accent : Theme.ink
                        font.family: Theme.fontSans
                        font.pixelSize: 12
                        elide: Text.ElideRight
                    }
                    MouseArea {
                        id: optMa
                        anchors.fill: parent
                        hoverEnabled: true
                        cursorShape: Qt.PointingHandCursor
                        onClicked: { ctl.sortPicked(modelData.id); sortPopup.close() }
                    }
                }
            }
        }
    }
}
