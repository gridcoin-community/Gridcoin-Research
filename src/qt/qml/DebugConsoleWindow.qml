/*
    Window providing debug information. May need to be converted to a widget to embed widgets such as network traffic
*/
import QtQuick
import QtQuick.Window
import QtQuick.Controls
import QtQuick.Layouts
import MMPTheme 1.0
import Gridcoin.Qml

Window {
    id: window
    title: qsTr("Debug Console")
    width: 700
    height: 600
    minimumWidth: 500
    minimumHeight: 450
    flags: Qt.Dialog

    // The tab shown first: a debugTabRow.currentTab value.
    property string initialTab: "information"

    // Network refreshes the peer table while a window is visible, and counts
    // the visible windows. Qt can tell of a change after the next one has been
    // made, so each window remembers whether it is counted.
    property bool counted: false
    function countVisible(shown) {
        if (shown === counted) return
        counted = shown
        Network.setWindowVisible(shown)
    }
    onVisibleChanged: countVisible(visible)
    Component.onDestruction: countVisible(false)

    function openPeerMenu(id) {
        peerMenu.nodeId = id
        peerMenu.popup()
    }

    // Shows a new window from `file`, created by the main window, which opened
    // this one. Created here it would go when this window is closed, and
    // created in the tab whose button asks for it, its bindings and handlers
    // would end when another tab is shown.
    function openChildWindow(file) {
        window.transientParent.openWindow(file, {})
    }

    // Children of the window, not of a row: a refresh drops the last row when
    // a peer has gone, and an open menu has to outlive that.
    PopupMenu {
        id: peerMenu
        objectName: "peerMenu"
        // The peer the menu was opened for.
        property var nodeId: -1
        MenuItem {
            objectName: "peerMenuDisconnect"
            text: qsTranslate("RPCConsole", "&Disconnect")
            onTriggered: Network.disconnectPeer(peerMenu.nodeId)
        }
        PopupMenu {
            title: qsTranslate("RPCConsole", "Ban for")
            MenuItem {
                objectName: "peerMenuBanHour"
                text: qsTranslate("RPCConsole", "1 &hour")
                onTriggered: Network.banPeer(peerMenu.nodeId, 3600)
            }
            MenuItem {
                objectName: "peerMenuBanDay"
                text: qsTranslate("RPCConsole", "1 &day")
                onTriggered: Network.banPeer(peerMenu.nodeId, 86400)
            }
            MenuItem {
                objectName: "peerMenuBanWeek"
                text: qsTranslate("RPCConsole", "1 &week")
                onTriggered: Network.banPeer(peerMenu.nodeId, 604800)
            }
            MenuItem {
                objectName: "peerMenuBanYear"
                text: qsTranslate("RPCConsole", "1 &year")
                onTriggered: Network.banPeer(peerMenu.nodeId, 31536000)
            }
        }
    }
    PopupMenu {
        id: banMenu
        objectName: "banMenu"
        property string subnet
        MenuItem {
            objectName: "banMenuUnban"
            text: qsTranslate("RPCConsole", "&Unban")
            onTriggered: Network.unban(banMenu.subnet)
        }
    }
    component PopupMenu: Menu {
        palette.text: MMPTheme.textColor
        palette.windowText: MMPTheme.textColor
        palette.buttonText: MMPTheme.textColor
        palette.brightText: MMPTheme.textColor
        palette.highlightedText: MMPTheme.textColor
        palette.highlight: MMPTheme.ternaryBodyColor
        background: Rectangle {
            implicitWidth: 160
            color: MMPTheme.headerColor
            border.color: MMPTheme.borderColor
        }
    }
    Shortcut {
        sequences: [StandardKey.Close]
        onActivated: window.close()
    }
    Rectangle {
        id: debugTabMenuRect
        color: MMPTheme.headerColor
        height: 70
        anchors {
            left: parent.left
            right: parent.right
            top: parent.top
        }
        Rectangle {
            id: headerBottomBorderRect
            color: MMPTheme.themeSelect("transparent", MMPTheme.cBlack)
            height: 1
            width: parent.width
            anchors.bottom: parent.bottom
        }
        RowLayout {
            id: tabMenuRowLayout
            objectName: "debugTabRow"
            anchors.centerIn: parent
            spacing: 30
            property Item currentItem: {
                switch (window.initialTab) {
                case "traffic":
                    return networkTrafficTabButton
                case "console":
                    return consoleTabButton
                case "scraper":
                    return scraperTabButton
                case "peers":
                    return peersTabButton
                }
                return informationTabButton
            }
            readonly property string currentTab: {
                switch (currentItem) {
                case networkTrafficTabButton:
                    return "traffic"
                case consoleTabButton:
                    return "console"
                case scraperTabButton:
                    return "scraper"
                case peersTabButton:
                    return "peers"
                }
                return "information"
            }
            Shortcut {
                sequences: [StandardKey.MoveToNextPage]
                onActivated: {
                    switch(tabMenuRowLayout.currentItem) {
                    case informationTabButton:
                        tabMenuRowLayout.currentItem = networkTrafficTabButton
                        break
                    case networkTrafficTabButton:
                        tabMenuRowLayout.currentItem = consoleTabButton
                        break
                    case consoleTabButton:
                        tabMenuRowLayout.currentItem = scraperTabButton
                        break
                    case scraperTabButton:
                        tabMenuRowLayout.currentItem = peersTabButton
                        break
                    case peersTabButton:
                        break
                    }
                }
            }
            Shortcut {
                sequences: [StandardKey.MoveToPreviousPage]
                onActivated: {
                    switch(tabMenuRowLayout.currentItem) {
                    case informationTabButton:
                        break
                    case networkTrafficTabButton:
                        tabMenuRowLayout.currentItem = informationTabButton
                        break
                    case consoleTabButton:
                        tabMenuRowLayout.currentItem = networkTrafficTabButton
                        break
                    case scraperTabButton:
                        tabMenuRowLayout.currentItem = consoleTabButton
                        break
                    case peersTabButton:
                        tabMenuRowLayout.currentItem = scraperTabButton
                        break
                    }
                }
            }

            MouseArea {
                id: informationTabButton
                objectName: "informationTab"
                Layout.preferredHeight: 50
                Layout.preferredWidth: 80
                opacity: tabMenuRowLayout.currentItem==informationTabButton ? 1 : 0.4
                onClicked: tabMenuRowLayout.currentItem = informationTabButton
                Image {
                    id: informationIcon
                    sourceSize: Qt.size(30,30)
                    source: MMPTheme.themeSelect("/icons/tabs/ic_tab_info_light.svg", "/icons/tabs/ic_tab_info_dark.svg")
                    anchors {
                        top: parent.top
                        horizontalCenter: parent.horizontalCenter
                    }
                }
                Text {
                    id: informationLabel
                    text: qsTr("Information")
                    color: MMPTheme.textColor
                    font.weight:  tabMenuRowLayout.currentItem==informationTabButton ? Font.DemiBold : Font.Medium
                    anchors {
                        top: informationIcon.bottom
                        topMargin: 5
                        horizontalCenter: parent.horizontalCenter
                    }
                }
            }
            MouseArea {
                id: networkTrafficTabButton
                objectName: "trafficTab"
                Layout.preferredHeight: 50
                Layout.preferredWidth: 80
                opacity: tabMenuRowLayout.currentItem==networkTrafficTabButton ? 1 : 0.4
                onClicked: tabMenuRowLayout.currentItem = networkTrafficTabButton
                Image {
                    id: networkTrafficIcon
                    sourceSize: Qt.size(30,30)
                    source: MMPTheme.themeSelect("qrc:/icons/tabs/ic_tab_net_traffic_light.svg", "qrc:/icons/tabs/ic_tab_net_traffic_dark.svg")
                    anchors {
                        top: parent.top
                        horizontalCenter: parent.horizontalCenter
                    }
                }
                Text {
                    id: networkTrafficLabel
                    text: qsTr("Network Traffic")
                    color: MMPTheme.textColor
                    font.weight:  tabMenuRowLayout.currentItem==networkTrafficTabButton ? Font.DemiBold : Font.Medium
                    anchors {
                        top: networkTrafficIcon.bottom
                        topMargin: 5
                        horizontalCenter: parent.horizontalCenter
                    }
                }
            }
            MouseArea {
                id: consoleTabButton
                objectName: "consoleTab"
                Layout.preferredHeight: 50
                Layout.preferredWidth: 80
                opacity: tabMenuRowLayout.currentItem==consoleTabButton ? 1 : 0.4
                onClicked: tabMenuRowLayout.currentItem = consoleTabButton
                Image {
                    id: consoleIcon
                    sourceSize: Qt.size(30,30)
                    source: MMPTheme.themeSelect("/icons/tabs/ic_tab_console_light.svg", "/icons/tabs/ic_tab_console_dark.svg")
                    anchors {
                        top: parent.top
                        horizontalCenter: parent.horizontalCenter
                    }
                }
                Text {
                    id: consoleLabel
                    text: qsTr("Console")
                    color: MMPTheme.textColor
                    font.weight:  tabMenuRowLayout.currentItem==consoleTabButton ? Font.DemiBold : Font.Medium
                    anchors {
                        top: consoleIcon.bottom
                        topMargin: 5
                        horizontalCenter: parent.horizontalCenter
                    }
                }
            }
            MouseArea {
                id: scraperTabButton
                objectName: "scraperTab"
                Layout.preferredHeight: 50
                Layout.preferredWidth: 50
                opacity: tabMenuRowLayout.currentItem==scraperTabButton ? 1 : 0.4
                onClicked: tabMenuRowLayout.currentItem = scraperTabButton
                Image {
                    id: scraperIcon
                    sourceSize: Qt.size(30,30)
                    source: MMPTheme.themeSelect("qrc:/icons/tabs/ic_tab_cmd_line_light.svg", "qrc:/icons/tabs/ic_tab_cmd_line_dark.svg")
                    anchors {
                        top: parent.top
                        horizontalCenter: parent.horizontalCenter
                    }
                }
                Text {
                    id: scraperLabel
                    text: qsTr("Scraper")
                    color: MMPTheme.textColor
                    font.weight: tabMenuRowLayout.currentItem==scraperTabButton ? Font.DemiBold : Font.Medium
                    anchors {
                        top: scraperIcon.bottom
                        topMargin: 5
                        horizontalCenter: parent.horizontalCenter
                    }
                }

            }
            MouseArea {
                id: peersTabButton
                objectName: "peersTab"
                Layout.preferredHeight: 50
                Layout.preferredWidth: 80
                opacity: tabMenuRowLayout.currentItem==peersTabButton ? 1 : 0.4
                onClicked: tabMenuRowLayout.currentItem = peersTabButton
                Image {
                    id: peersIcon
                    sourceSize: Qt.size(30,30)
                    source: MMPTheme.themeSelect("/icons/tabs/ic_tab_nodes_light.svg", "/icons/tabs/ic_tab_nodes_dark.svg")
                    anchors {
                        top: parent.top
                        horizontalCenter: parent.horizontalCenter
                    }
                }
                Text {
                    id: nodesSettingsLabel
                    text: qsTr("Peers")
                    color: MMPTheme.textColor
                    font.weight:  tabMenuRowLayout.currentItem==peersTabButton ? Font.DemiBold : Font.Medium
                    anchors {
                        top: peersIcon.bottom
                        topMargin: 5
                        horizontalCenter: parent.horizontalCenter
                    }
                }
            }
        }
    }
    Rectangle {
        id: background
        color: MMPTheme.backgroundColor
        anchors {
            top: debugTabMenuRect.bottom
            left: parent.left
            right: parent.right
            bottom: parent.bottom
        }
        Loader {
            id: debugContentLoader
            anchors.fill: parent
            sourceComponent: {
                switch (tabMenuRowLayout.currentItem) {
                case informationTabButton:
                    return informationView
                case networkTrafficTabButton:
                    return networkTrafficView
                case consoleTabButton:
                    return consoleView
                case scraperTabButton:
                    return scraperView
                case peersTabButton:
                    return peersView
                }
            }
        }
    }
    Component {
        id: informationView
        Item {
            Rectangle {
                id: corePanel
                color: MMPTheme.bodyColor
                radius: 4
                anchors {
                    top: parent.top
                    left: parent.left
                    right: parent.horizontalCenter
                    bottom: debugLogButton.top
                    margins: 10
                    rightMargin: 5
                }
                PanelTitle {
                    id: corePanelTitle
                    text: qsTr("Gridcoin Core")
                    anchors {
                        left: parent.left
                        top: parent.top
                        topMargin: 10
                        leftMargin: 20
                    }
                }
                Rectangle {
                    id: corePanelTitleSeparator
                    height: 1
                    color: MMPTheme.separatorColor
                    anchors {
                        top: corePanelTitle.bottom
                        left: parent.left
                        right: parent.right
                        margins: 20
                        topMargin: 5
                    }
                }
                GridLayout {
                    id: corePanelGridLayout
                    columns: 2
                    columnSpacing: 10
                    rowSpacing: 20
                    clip: true
                    anchors {
                        top: corePanelTitleSeparator.bottom
                        left: parent.left
                        right: parent.right
                        margins: 20
                        topMargin: 10
                    }
                    Text {
                        text: qsTr("Client Name:")
                        color: MMPTheme.textColor
                    }
                    Text {
                        objectName: "clientNameValue"
                        text: DebugInfo.clientName
                        textFormat: Text.PlainText
                        color: MMPTheme.lightTextColor
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Text {
                        text: qsTr("Client Version:")
                        color: MMPTheme.textColor
                    }
                    Text{
                        objectName: "clientVersionValue"
                        text: DebugInfo.clientVersion
                        textFormat: Text.PlainText
                        color: MMPTheme.lightTextColor
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Text {
                        text: qsTr("OpenSSL version:")
                        color: MMPTheme.textColor
                    }
                    Text {
                        text: DebugInfo.openSslVersion
                        textFormat: Text.PlainText
                        color: MMPTheme.lightTextColor
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Text {
                        text: qsTr("Boost Version:")
                        color: MMPTheme.textColor
                    }
                    Text {
                        text: DebugInfo.boostVersion
                        textFormat: Text.PlainText
                        color: MMPTheme.lightTextColor
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Text {
                        text: qsTr("Qt Version:")
                        color: MMPTheme.textColor
                    }
                    Text {
                        text: DebugInfo.qtVersion
                        textFormat: Text.PlainText
                        color: MMPTheme.lightTextColor
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Text {
                        text: qsTr("Startup Time:")
                        color: MMPTheme.textColor
                    }
                    Text {
                        text: DebugInfo.startupTime
                        textFormat: Text.PlainText
                        color: MMPTheme.lightTextColor
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Text {
                        text: qsTr("Difficulty:")
                        color: MMPTheme.textColor
                    }
                    Text {
                        text: ClientStatus.difficulty.toFixed(3)
                        textFormat: Text.PlainText
                        color: MMPTheme.lightTextColor
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                }
            }
            Rectangle {
                id: networkPanel
                color: MMPTheme.bodyColor
                radius: 4
                anchors {
                    top: parent.top
                    left: parent.horizontalCenter
                    right: parent.right
                    bottom: debugLogButton.top
                    margins: 10
                    leftMargin: 5
                }
                PanelTitle {
                    id: networkPanelTitle
                    text: qsTr("Network")
                    anchors {
                        left: parent.left
                        top: parent.top
                        topMargin: 10
                        leftMargin: 20
                    }
                }
                Rectangle {
                    id: networkPanelTitleSeparator
                    height: 1
                    color: MMPTheme.separatorColor
                    anchors {
                        top: networkPanelTitle.bottom
                        left: parent.left
                        right: parent.right
                        margins: 20
                        topMargin: 5
                    }
                }
                GridLayout {
                    id: networkPanelGridLayout
                    columns: 2
                    columnSpacing: 10
                    rowSpacing: 20
                    clip: true
                    anchors {
                        top: networkPanelTitleSeparator.bottom
                        left: parent.left
                        right: parent.right
                        margins: 20
                        topMargin: 10
                    }
                    Text {
                        text: qsTr("Number of Connections:")
                        color: MMPTheme.textColor
                    }
                    Text {
                        text: ClientStatus.numConnections
                        textFormat: Text.PlainText
                        color: MMPTheme.lightTextColor
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Text {
                        text: qsTr("On Testnet:")
                        color: MMPTheme.textColor
                    }
                    Text {
                        objectName: "testNetValue"
                        text: ClientStatus.isTestNet ? qsTranslate("RPCConsole", "Yes") : qsTranslate("RPCConsole", "No")
                        textFormat: Text.PlainText
                        color: MMPTheme.lightTextColor
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Text {
                        text: qsTr("Current Number of Blocks:")
                        color: MMPTheme.textColor
                    }
                    Text {
                        objectName: "debugBlocksValue"
                        text: ClientStatus.numBlocks
                        textFormat: Text.PlainText
                        color: MMPTheme.lightTextColor
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Text {
                        text: qsTr("Total Estimated Blocks:")
                        color: MMPTheme.textColor
                    }
                    Text {
                        objectName: "debugPeersBlocksValue"
                        text: ClientStatus.numBlocksPeers === 0 ? qsTranslate("RPCConsole", "N/A") : ClientStatus.numBlocksPeers
                        textFormat: Text.PlainText
                        color: MMPTheme.lightTextColor
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                    Text {
                        text: qsTr("Last Block Time:")
                        color: MMPTheme.textColor
                    }
                    Text {
                        objectName: "lastBlockTimeValue"
                        text: DebugInfo.lastBlockTimeText
                        textFormat: Text.PlainText
                        color: MMPTheme.lightTextColor
                        elide: Text.ElideRight
                        Layout.fillWidth: true
                    }
                }
            }
            Button {
                id: debugLogButton
                objectName: "debugLogButton"
                text: qsTr("Event Log")
                icon.source: MMPTheme.themeSelect("qrc:/icons/buttons/ic_btn_log_light.svg", "qrc:/icons/buttons/ic_btn_log_dark.svg")
                anchors {
                    bottom: parent.bottom
                    right: parent.right
                    margins: 10
                }
                onClicked: DebugInfo.openDebugLog()
            }
            Button {
                id: diagnosticsButton
                objectName: "diagnosticsButton"
                text: qsTranslate("DiagnosticsDialog", "Diagnostics")
                anchors {
                    bottom: parent.bottom
                    right: debugLogButton.left
                    margins: 10
                }
                onClicked: window.openChildWindow("DiagnosticsWindow.qml")
            }
            Text {
                id: commandLineOptionsLabel
                objectName: "commandLineOptionsLabel"
                text: qsTranslate("RPCConsole", "Command-line options")
                color: MMPTheme.textColor
                // A long translation wraps, short of the Diagnostics button.
                width: Math.min(implicitWidth, diagnosticsButton.x - commandLineOptionsButton.width - 30)
                wrapMode: Text.Wrap
                anchors {
                    left: parent.left
                    leftMargin: 10
                    verticalCenter: commandLineOptionsButton.verticalCenter
                }
            }
            Button {
                id: commandLineOptionsButton
                objectName: "commandLineOptionsButton"
                text: qsTranslate("RPCConsole", "&Show")
                anchors {
                    bottom: parent.bottom
                    left: commandLineOptionsLabel.right
                    margins: 10
                }
                onClicked: window.openChildWindow("CommandLineOptionsWindow.qml")
            }
        }
    }
    Component {
        id: networkTrafficView
        Rectangle {
            id: networkTrafficItem
            color: MMPTheme.bodyColor
            radius: 4
            anchors {
                fill: parent
                margins: 10
            }
            // What TrafficGraphWidget paints, from Network's samples.
            Canvas {
                id: trafficCanvas
                objectName: "trafficCanvas"
                property var samplesIn: Network.samplesIn
                property var samplesOut: Network.samplesOut
                property real maxRate: Network.maxRate
                property color graphColor: MMPTheme.themeSelect("#ebecee", "#1a2632")
                property color axisColor: MMPTheme.themeSelect("#585c6b", "#aeb4b6")
                onSamplesInChanged: requestPaint()
                onSamplesOutChanged: requestPaint()
                onMaxRateChanged: requestPaint()
                onGraphColorChanged: requestPaint()
                onAxisColorChanged: requestPaint()
                anchors {
                    top: parent.top
                    left: parent.left
                    right: parent.right
                    bottom: suppressedText.visible ? suppressedText.top : trafficControls.top
                    margins: 10
                }

                readonly property int margin: 10
                readonly property int sampleCount: 800

                function drawGrid(ctx, step, color, skipTenth) {
                    var bottom = height - margin
                    var h = height - margin * 2
                    ctx.strokeStyle = color
                    ctx.fillStyle = color
                    ctx.fillText(Number(step.toPrecision(6)) + " kB/s", margin, bottom - h * step / maxRate)
                    ctx.beginPath()
                    for (var count = 1; count * step < maxRate; ++count) {
                        // The coarser grid has drawn this line.
                        if (skipTenth && count % 10 === 0) continue
                        var y = Math.floor(bottom - h * count * step / maxRate) + 0.5
                        ctx.moveTo(margin, y)
                        ctx.lineTo(width - margin, y)
                    }
                    ctx.stroke()
                }
                function drawSamples(ctx, samples, fill, line) {
                    if (samples.length === 0) return
                    var bottom = height - margin
                    var h = height - margin * 2
                    var w = width - margin * 2
                    var x = margin + w
                    ctx.beginPath()
                    ctx.moveTo(x, bottom)
                    for (var i = 0; i < samples.length; ++i) {
                        x = margin + w - w * i / sampleCount
                        ctx.lineTo(x, bottom - h * samples[i] / maxRate)
                    }
                    ctx.lineTo(x, bottom)
                    ctx.fillStyle = fill
                    ctx.fill()
                    ctx.strokeStyle = line
                    ctx.stroke()
                }
                onPaint: {
                    var ctx = getContext("2d")
                    ctx.reset()
                    ctx.fillStyle = graphColor
                    ctx.fillRect(0, 0, width, height)
                    if (maxRate <= 0) return
                    ctx.lineWidth = 1
                    ctx.strokeStyle = axisColor
                    ctx.beginPath()
                    ctx.moveTo(margin, height - margin + 0.5)
                    ctx.lineTo(width - margin, height - margin + 0.5)
                    ctx.stroke()
                    // The power of ten below the maximum, and the next lower
                    // one when that draws two lines or fewer.
                    var step = Math.pow(10, Math.floor(Math.log10(maxRate)))
                    drawGrid(ctx, step, axisColor, false)
                    if (maxRate / step <= 3) drawGrid(ctx, step / 10, Qt.darker(axisColor), true)
                    drawSamples(ctx, samplesIn, "rgba(0, 255, 0, 0.5)", "#00ff00")
                    drawSamples(ctx, samplesOut, "rgba(255, 0, 0, 0.5)", "#ff0000")
                }
            }
            Text {
                id: suppressedText
                objectName: "trafficSuppressedText"
                visible: Network.trafficSuppressed
                text: qsTr("The network graph is turned off by the option -suppressnetworkgraph.")
                color: MMPTheme.textColor
                wrapMode: Text.WordWrap
                anchors {
                    left: parent.left
                    right: parent.right
                    bottom: trafficControls.top
                    margins: 10
                }
            }
            RowLayout {
                id: trafficControls
                spacing: 10
                anchors {
                    left: parent.left
                    right: parent.right
                    bottom: parent.bottom
                    margins: 10
                }
                Slider {
                    objectName: "trafficRangeSlider"
                    from: 1
                    to: 288
                    stepSize: 1
                    value: Network.rangeSteps
                    onMoved: Network.setRangeSteps(Math.round(value))
                    Layout.fillWidth: true
                }
                Text {
                    text: Network.rangeText
                    color: MMPTheme.textColor
                    horizontalAlignment: Text.AlignRight
                    Layout.preferredWidth: 70
                }
                Text {
                    text: qsTranslate("RPCConsole", "In:") + " " + Network.bytesInText
                    color: MMPTheme.cDullLime
                    Layout.minimumWidth: 70
                }
                Text {
                    text: qsTranslate("RPCConsole", "Out:") + " " + Network.bytesOutText
                    color: MMPTheme.cCarminePink
                    Layout.minimumWidth: 70
                }
                Button {
                    text: qsTranslate("RPCConsole", "&Clear")
                    onClicked: Network.clearTraffic()
                }
            }
        }
    }
    Component {
        id: consoleView
        Rectangle {
            id: consoleItem
            color: MMPTheme.cCarminePink
            radius: 4
            anchors {
                fill: parent
                margins: 10
            }
        }
    }
    Component {
        id: scraperView
        Rectangle {
            id: scraperItem
            color: MMPTheme.bodyColor
            radius: 4
            anchors {
                fill: parent
                margins: 10
            }
            ListView {
                id: scraperLogList
                objectName: "scraperLogList"
                clip: true
                // A new line scrolls the list while it shows its end, as the
                // Widgets log does. Once the list has placed the line, which it
                // has not when the row is added. Not by the list's count: a full
                // log drops a line for each new one, and its count stays.
                // Nothing scrolls it while the user moves it: where the movement
                // ends decides. That may be the end as it was before a line came
                // in the meantime.
                property bool followEnd: true
                property real endBeforeLine: Infinity
                function showEnd() { if (followEnd) positionViewAtEnd() }
                onMovementStarted: {
                    followEnd = false
                    endBeforeLine = Infinity
                }
                onMovementEnded: {
                    followEnd = atYEnd || contentY >= endBeforeLine
                    showEnd()
                }
                Connections {
                    target: DebugInfo.scraperLog
                    function onRowsAboutToBeInserted() {
                        if (scraperLogList.atYEnd) {
                            scraperLogList.endBeforeLine = scraperLogList.originY + scraperLogList.contentHeight - scraperLogList.height
                        }
                    }
                    function onRowsInserted() { Qt.callLater(scraperLogList.showEnd) }
                }
                Component.onCompleted: positionViewAtEnd()
                anchors {
                    fill: parent
                    margins: 10
                }
                ScrollIndicator.vertical: ScrollIndicator {}
                model: DebugInfo.scraperLog
                delegate: TextEdit {
                    width: scraperLogList.width
                    text: model.line
                    textFormat: TextEdit.PlainText
                    readOnly: true
                    selectByMouse: true
                    wrapMode: TextEdit.Wrap
                    color: MMPTheme.lightTextColor
                }
            }
        }
    }
    Component {
        id: peersView
        Rectangle {
            id: body
            color: MMPTheme.bodyColor
            radius: 4
            anchors {
                fill: parent
                margins: 10
            }
            Rectangle {
                id: tableRect
                color: "transparent"
                border.color: MMPTheme.lightBorderColor
                radius: 4
                anchors {
                    top: parent.top
                    left: parent.left
                    right: parent.right
                    bottom: banPanel.visible ? banPanel.top : peerDetailPanel.top
                    margins: 10
                }
                TableHeader {
                    id: tableHeader
                    property real nodeIDwidth: 0.10
                    property real nodeServiceWidth: 0.25
                    property real pingWidth: 0.10
                    property real sentWidth: 0.15
                    property real receivedWidth: 0.15
                    property real userAgentWidth: 0.25
                    model: [{text: qsTr("Node ID"), width: tableHeader.width*nodeIDwidth},
                        {text: qsTr("Node/Service"), width: tableHeader.width*nodeServiceWidth},
                        {text: qsTr("Ping"), width: tableHeader.width*pingWidth},
                        {text: qsTr("Sent"), width: tableHeader.width*sentWidth},
                        {text: qsTr("Received"), width: tableHeader.width*receivedWidth},
                        {text: qsTr("User Agent"), width: tableHeader.width*userAgentWidth}]
                }
                ListView {
                    id: peersListView
                    objectName: "peersList"
                    clip: true
                    anchors {
                        top: tableHeader.bottom
                        left: parent.left
                        right: parent.right
                        bottom: parent.bottom
                        leftMargin: 1
                        rightMargin: 1
                    }
                    ScrollIndicator.vertical: ScrollIndicator {
                        anchors {
                            top: parent.top
                            bottom: parent.bottom
                            right: parent.right
                            rightMargin: 1
                        }
                    }
                    model: Network.peers
                    delegate: Rectangle {
                        id: delegateRect
                        width: peersListView.width
                        height: 25
                        color: model.nodeId === Network.selectedPeerId ? MMPTheme.translucent(MMPTheme.highlightColor, 0.3)
                               : index%2===1 ? MMPTheme.themeSelect(MMPTheme.cFrostWhite, "#212c3b") : "transparent"
                        radius: 4
                        MouseArea {
                            anchors.fill: parent
                            acceptedButtons: Qt.LeftButton | Qt.RightButton
                            onClicked: function(mouse) {
                                var id = model.nodeId
                                Network.selectPeer(id)
                                if (mouse.button === Qt.RightButton) window.openPeerMenu(id)
                            }
                        }
                        Row {
                            id: dataRow
                            height: parent.height
                            Item {
                                id: nodeIDItem
                                width: tableHeader.nodeIDwidth*delegateRect.width
                                height: parent.height
                                Text {
                                    id: nodeIDText
                                    text: model.nodeId
                                    color: MMPTheme.lightTextColor
                                    textFormat: Text.PlainText
                                    verticalAlignment: Text.AlignVCenter
                                    elide: Text.ElideRight
                                    anchors.fill: parent
                                    anchors.leftMargin: 10
                                }
                            }
                            Item {
                                id: nodeServiceItem
                                width: tableHeader.nodeServiceWidth*delegateRect.width
                                height: parent.height
                                Text {
                                    id: nodeServiceText
                                    text: model.address
                                    color: MMPTheme.lightTextColor
                                    textFormat: Text.PlainText
                                    verticalAlignment: Text.AlignVCenter
                                    elide: Text.ElideRight
                                    anchors.fill: parent
                                    anchors.leftMargin: 10
                                }
                            }
                            Item {
                                id: pingItem
                                width: tableHeader.pingWidth*delegateRect.width
                                height: parent.height
                                Text {
                                    id: pingText
                                    text: model.ping
                                    color: MMPTheme.lightTextColor
                                    textFormat: Text.PlainText
                                    verticalAlignment: Text.AlignVCenter
                                    elide: Text.ElideRight
                                    anchors.fill: parent
                                    anchors.leftMargin: 10
                                }
                            }
                            Item {
                                id: sentItem
                                width: tableHeader.sentWidth*delegateRect.width
                                height: parent.height
                                Text {
                                    id: sentText
                                    text: model.sent
                                    color: MMPTheme.lightTextColor
                                    textFormat: Text.PlainText
                                    verticalAlignment: Text.AlignVCenter
                                    elide: Text.ElideRight
                                    anchors.fill: parent
                                    anchors.leftMargin: 10
                                }
                            }
                            Item {
                                id: receivedItem
                                width: tableHeader.receivedWidth*delegateRect.width
                                height: parent.height
                                Text {
                                    id: receivedText
                                    text: model.received
                                    color: MMPTheme.lightTextColor
                                    textFormat: Text.PlainText
                                    verticalAlignment: Text.AlignVCenter
                                    elide: Text.ElideRight
                                    anchors.fill: parent
                                    anchors.leftMargin: 10
                                }
                            }
                            Item {
                                id: userAgentItem
                                width: tableHeader.userAgentWidth*delegateRect.width
                                height: parent.height
                                Text {
                                    id: userAgentText
                                    text: model.userAgent
                                    color: MMPTheme.lightTextColor
                                    textFormat: Text.PlainText
                                    verticalAlignment: Text.AlignVCenter
                                    elide: Text.ElideRight
                                    anchors.fill: parent
                                    anchors.leftMargin: 10
                                }
                            }
                        }
                    }
                }
            }
            Item {
                id: banPanel
                objectName: "banPanel"
                visible: Network.bansVisible
                height: 110
                anchors {
                    left: parent.left
                    right: parent.right
                    bottom: peerDetailPanel.top
                    margins: 10
                }
                Text {
                    id: banTitle
                    text: qsTranslate("RPCConsole", "Banned peers")
                    color: MMPTheme.textColor
                    font.weight: Font.DemiBold
                }
                Rectangle {
                    color: "transparent"
                    border.color: MMPTheme.lightBorderColor
                    radius: 4
                    anchors {
                        top: banTitle.bottom
                        topMargin: 5
                        left: parent.left
                        right: parent.right
                        bottom: parent.bottom
                    }
                    TableHeader {
                        id: banHeader
                        model: [{text: qsTranslate("BanTableModel", "IP/Netmask"), width: banHeader.width*0.5},
                            {text: qsTranslate("BanTableModel", "Banned Until"), width: banHeader.width*0.5}]
                    }
                    ListView {
                        id: bansListView
                        objectName: "bansList"
                        clip: true
                        anchors {
                            top: banHeader.bottom
                            left: parent.left
                            right: parent.right
                            bottom: parent.bottom
                            margins: 1
                        }
                        ScrollIndicator.vertical: ScrollIndicator {}
                        model: Network.bans
                        delegate: MouseArea {
                            width: bansListView.width
                            height: 25
                            acceptedButtons: Qt.LeftButton | Qt.RightButton
                            onClicked: function(mouse) {
                                Network.clearSelection()
                                if (mouse.button !== Qt.RightButton) return
                                banMenu.subnet = model.subnet
                                banMenu.popup()
                            }
                            Text {
                                text: model.subnet
                                textFormat: Text.PlainText
                                color: MMPTheme.lightTextColor
                                elide: Text.ElideRight
                                x: 10
                                width: parent.width*0.5 - 10
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            Text {
                                text: model.bannedUntil
                                textFormat: Text.PlainText
                                color: MMPTheme.lightTextColor
                                elide: Text.ElideRight
                                x: parent.width*0.5 + 10
                                width: parent.width*0.5 - 10
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }
                    }
                }
            }
            Item {
                id: peerDetailPanel
                objectName: "peerDetailPanel"
                readonly property bool selected: Network.selectedPeerId >= 0
                height: selected ? 175 : 20
                clip: true
                anchors {
                    left: parent.left
                    right: parent.right
                    bottom: parent.bottom
                    margins: 10
                }
                Text {
                    id: peerHeading
                    objectName: "peerHeading"
                    text: {
                        if (!peerDetailPanel.selected) return qsTranslate("RPCConsole", "Select a peer to view detailed information.")
                        var detail = Network.peerDetail
                        return detail.address + " " + detail.nodeIdText + (detail.viaText === "" ? "" : ", " + detail.viaText)
                    }
                    textFormat: Text.PlainText
                    color: MMPTheme.textColor
                    font.weight: Font.DemiBold
                    elide: Text.ElideRight
                    width: parent.width
                }
                GridLayout {
                    visible: peerDetailPanel.selected
                    columns: 2
                    columnSpacing: 20
                    rowSpacing: 3
                    anchors {
                        top: peerHeading.bottom
                        topMargin: 5
                        left: parent.left
                        right: parent.right
                    }
                    Repeater {
                        model: [
                            { label: qsTranslate("RPCConsole", "Direction"), key: "direction" },
                            { label: qsTranslate("RPCConsole", "Last Send"), key: "lastSend" },
                            { label: qsTranslate("RPCConsole", "Version"), key: "version" },
                            { label: qsTranslate("RPCConsole", "Last Receive"), key: "lastRecv" },
                            { label: qsTranslate("RPCConsole", "User Agent"), key: "subversion" },
                            { label: qsTranslate("RPCConsole", "Sent"), key: "bytesSent" },
                            { label: qsTranslate("RPCConsole", "Services"), key: "services" },
                            { label: qsTranslate("RPCConsole", "Received"), key: "bytesRecv" },
                            { label: qsTranslate("RPCConsole", "Starting Block"), key: "startingHeight" },
                            { label: qsTranslate("RPCConsole", "Ping Time"), key: "pingTime" },
                            { label: qsTranslate("RPCConsole", "Ban Score"), key: "banScore" },
                            { label: qsTranslate("RPCConsole", "Ping Wait"), key: "pingWait" },
                            { label: qsTranslate("RPCConsole", "Connection Time"), key: "connTime" },
                            { label: qsTranslate("RPCConsole", "Min Ping"), key: "minPing" },
                            { label: qsTranslate("RPCConsole", "Time Offset"), key: "timeOffset" }
                        ]
                        delegate: Item {
                            Layout.fillWidth: true
                            Layout.preferredWidth: 1
                            implicitHeight: valueText.implicitHeight
                            Text {
                                text: modelData.label
                                color: MMPTheme.textColor
                                width: 110
                                elide: Text.ElideRight
                            }
                            Text {
                                id: valueText
                                objectName: "peer_" + modelData.key
                                text: peerDetailPanel.selected ? Network.peerDetail[modelData.key] : ""
                                textFormat: Text.PlainText
                                color: MMPTheme.lightTextColor
                                elide: Text.ElideRight
                                x: 115
                                width: parent.width - x
                            }
                        }
                    }
                }
            }
        }
    }
}
