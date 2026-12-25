/*
    The sync overlay: covers the page on show while the wallet is out of sync,
    until the user hides it, as the Widgets wallet's SyncOverlay does. The tab
    menu, the banner and the footer stay outside it. MainWindow.qml disables
    the page beneath while it is visible.
*/
import QtQuick
import MMPTheme 1.0
import Gridcoin.Qml

Rectangle {
    id: overlay
    objectName: "syncOverlay"

    // Set while a page is on show that must stay usable out of sync.
    property bool suspended: false
    // Set by Hide; cleared when the wallet reaches sync, so a later loss of
    // sync shows the overlay again.
    property bool dismissed: false

    // The progress line needs peers that are ahead. Cut, not rounded: it never
    // reads 100% while out of sync.
    readonly property bool hasProgress: ClientStatus.numConnections > 0 && ClientStatus.numBlocks < ClientStatus.numBlocksPeers
    readonly property int percent: hasProgress ? Math.floor(100 * ClientStatus.numBlocks / ClientStatus.numBlocksPeers) : 0

    visible: !ClientStatus.inSync && !dismissed && !suspended
    color: MMPTheme.translucent(MMPTheme.cBlack, 0.63)

    Connections {
        target: ClientStatus
        function onSyncChanged() {
            if (ClientStatus.inSync) overlay.dismissed = false
        }
    }

    // The page beneath is disabled as well; this keeps the mouse on the overlay.
    MouseArea {
        anchors.fill: parent
        acceptedButtons: Qt.AllButtons
        hoverEnabled: true
        onWheel: (wheel) => { wheel.accepted = true }
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(480, overlay.width - 40)
        height: content.implicitHeight + 48
        radius: 4
        color: MMPTheme.bodyColor
        border.color: MMPTheme.lightBorderColor
        border.width: 1

        Column {
            id: content
            anchors {
                left: parent.left
                right: parent.right
                verticalCenter: parent.verticalCenter
                leftMargin: 32
                rightMargin: 32
            }
            spacing: 12

            Image {
                anchors.horizontalCenter: parent.horizontalCenter
                source: "qrc:/icons/generic/ic_no_result.svg"
                sourceSize: Qt.size(48, 48)
            }

            Text {
                objectName: "syncOverlayTitle"
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                textFormat: Text.PlainText
                text: qsTranslate("SyncOverlay", "Wallet is syncing")
                font.family: MMPTheme.baseFont.family
                font.pixelSize: 18
                font.bold: true
                color: MMPTheme.textColor
            }

            Text {
                objectName: "syncOverlayDetail"
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                textFormat: Text.PlainText
                text: overlay.hasProgress
                      ? qsTranslate("SyncOverlay", "The wallet is currently synchronizing with the Gridcoin network. Progress: %1 of %2 blocks (%3%).\n\nOperations such as beacon management, voting, and sending transactions should not be performed until synchronization is complete.").arg(ClientStatus.numBlocks).arg(ClientStatus.numBlocksPeers).arg(overlay.percent)
                      : qsTranslate("SyncOverlay", "The displayed information may be out of date. Your wallet automatically synchronizes with the Gridcoin network after a connection is established, but this process has not completed yet.\n\nOperations such as beacon management, voting, and sending transactions should not be performed until synchronization is complete.")
                font: MMPTheme.baseFont
                color: MMPTheme.textColor
            }

            Button {
                objectName: "syncOverlayHide"
                anchors.horizontalCenter: parent.horizontalCenter
                width: 120
                text: qsTranslate("SyncOverlay", "Hide")
                // Hiding an item leaves the focus on it; disabling it does not.
                enabled: overlay.visible
                onClicked: overlay.dismissed = true
            }
        }
    }
}
