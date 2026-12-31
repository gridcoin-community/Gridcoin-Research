/*
    View showing current and completed polls
    Provides access to poll creation and poll details
*/
import QtQuick
import QtQuick.Controls
import QtQml.Models
import MMPTheme 1.0
import Gridcoin.Qml

Rectangle {
    id: main
    objectName: "pollView"
    color: MMPTheme.backgroundColor

    // The tab, the search and the sort live in Polls: this page is made again
    // on each visit and shows what they are.

    // One more line of a poll's card.
    component CardField: Row {
        property alias label: fieldLabel.text
        property alias value: fieldValue.text
        property alias valueColor: fieldValue.color
        spacing: 10
        Text {
            id: fieldLabel
            color: MMPTheme.textColor
            textFormat: Text.PlainText
        }
        Text {
            id: fieldValue
            width: Math.min(implicitWidth, Math.max(0, parent.width - x - 10))
            color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
            textFormat: Text.PlainText
            elide: Text.ElideRight
        }
    }
    // A coloured marker with a white text.
    component Pill: Rectangle {
        property alias text: pillLabel.text
        height: 20
        width: pillLabel.implicitWidth + 20
        radius: 10
        Text {
            id: pillLabel
            color: MMPTheme.cWhite
            anchors.centerIn: parent
        }
    }

    Shortcut {
        sequences: [StandardKey.Find]
        onActivated: searchBox.forceActiveFocus(Qt.ShortcutFocusReason)
    }

    Rectangle {
        id: header
        color: MMPTheme.headerColor
        height: 70
        anchors {
            left: parent.left
            right: parent.right
            top: parent.top
        }
        Rectangle {
            id: bottomBorder
            height: 1
            color: MMPTheme.themeSelect("transparent", MMPTheme.cBlack)
            anchors {
                left: parent.left
                right: parent.right
                bottom: parent.bottom
            }
        }

        Text {
            id: titleText
            text: qsTr("Polls")
            font.weight: Font.DemiBold
            font.pixelSize: 22
            color: MMPTheme.textColor
            anchors {
                verticalCenter: parent.verticalCenter
                left: parent.left
                leftMargin: 22
            }
        }
        Rectangle {
            id: activeSeparator
            visible: Polls.activeCount >= 0
            color: MMPTheme.separatorColor
            height: titleText.height*0.625
            width: 1
            anchors {
                bottom: titleText.baseline
                bottomMargin: -1
                left: titleText.right
                leftMargin: 8
            }
        }

        // A list that has not been read has no number to show.
        property string activeString: qsTr("%n active", "", Polls.activeCount)
        Text {
            id: activeNumText
            objectName: "activeCount"
            visible: activeSeparator.visible
            text: Polls.activeCount
            color: MMPTheme.highlightColor
            font.weight: Font.DemiBold
            anchors {
                baseline: titleText.baseline
                baselineOffset: -2
                left: activeSeparator.right
                leftMargin: 8
            }
        }
        Text {
            id: activeLabelText
            height: activeSeparator.height
            objectName: "activeLabel"
            visible: activeSeparator.visible
            text:  parent.activeString.slice(activeNumText.text.length)
            color: MMPTheme.textColor
            anchors {
                baseline: activeNumText.baseline
                left: activeNumText.right
            }
        }

        Rectangle {
            id: completedSeparator
            visible: Polls.completedCount >= 0
            color: MMPTheme.separatorColor
            height: titleText.height*0.625
            width: 1
            anchors {
                bottom: titleText.baseline
                bottomMargin: -1
                left: activeLabelText.right
                leftMargin: 8
            }
        }

        property string completedString: qsTr("%n completed", "", Polls.completedCount)
        Text {
            id: completedNumText
            objectName: "completedCount"
            visible: completedSeparator.visible
            text: Polls.completedCount
            color: MMPTheme.highlightColor
            font.weight: Font.DemiBold
            anchors {
                baseline: titleText.baseline
                baselineOffset: -2
                left: completedSeparator.right
                leftMargin: 8
            }
        }
        Text {
            id: completedLabelText
            height: completedSeparator.height
            objectName: "completedLabel"
            visible: completedSeparator.visible
            text:  parent.completedString.slice(completedNumText.text.length)
            color: MMPTheme.textColor
            anchors {
                baseline: completedNumText.baseline
                left: completedNumText.right
            }
        }

        SearchBox {
            id: searchBox
            objectName: "searchBox"
            enabled: Polls.available
            placeholderText: qsTranslate("VotingPage", "Search by title")
            text: Polls.searchText
            onTextChanged: Polls.searchText = text
            anchors {
                verticalCenter: parent.verticalCenter
                right: parent.right
                rightMargin: 20
            }
        }
    }
    Rectangle {
        id: tabBarSeperator
        height: 1
        color: MMPTheme.bodySeparatorColor
        anchors {
            left: parent.left
            right: parent.right
            bottom: header.bottom
        }
    }

    Rectangle {
        id: tabSelection
        color: MMPTheme.ternaryBodyColor
        height: 40
        anchors {
            left: parent.left
            right: parent.right
            top: tabBarSeperator.bottom
        }

        PollTabButton {
            id: activeTabButton
            objectName: "activeTabButton"
            text: qsTranslate("VotingPage", "&Active").replace("&", "")
            enabled: Polls.available
            current: !Polls.completedShown
            anchors {
                left: parent.left
                top: parent.top
                bottom: parent.bottom
            }
            onClicked: Polls.completedShown = false
        }
        PollTabButton {
            id: completedTabButton
            objectName: "completedTabButton"
            text: qsTranslate("VotingPage", "&Completed").replace("&", "")
            enabled: Polls.available
            current: Polls.completedShown
            anchors {
                left: activeTabButton.right
                top: parent.top
                bottom: parent.bottom
            }
            onClicked: Polls.completedShown = true
        }
        Button {
            id: refreshButton
            objectName: "refreshButton"
            text: qsTranslate("VotingPage", "&Refresh").replace("&", "")
            enabled: Polls.available && !Polls.busy
            onClicked: Polls.refresh()
            icon.source: MMPTheme.isLightTheme ? "/icons/buttons/ic_btn_refresh_light.svg" : "/icons/buttons/ic_btn_refresh_dark.svg"
            anchors {
                right: parent.right
                rightMargin: 10
                verticalCenter: parent.verticalCenter
            }
        }
        Button {
            id: createPollButton
            objectName: "createPollButton"
            text: qsTranslate("VotingPage", "Create &Poll").replace("&", "")
            enabled: Polls.available
            icon.source: MMPTheme.isLightTheme ? "/icons/buttons/ic_btn_create_light.svg" : "/icons/buttons/ic_btn_create_dark.svg"
            anchors {
                right: refreshButton.left
                rightMargin: 10
                verticalCenter: parent.verticalCenter
            }
            onClicked: window.openWindow("PollCreationWindow.qml", {})
        }
        Button {
            id: sortButton
            objectName: "sortButton"
            text: qsTranslate("VotingPage", "Sort by...")
            enabled: Polls.available
            onClicked: sortMenu.open()
            anchors {
                right: createPollButton.left
                rightMargin: 10
                verticalCenter: parent.verticalCenter
            }
            // The column in use shows its direction. Chosen again, it turns
            // the order round.
            Menu {
                id: sortMenu
                objectName: "sortMenu"
                y: sortButton.height + 1

                palette.text: MMPTheme.textColor
                palette.windowText: MMPTheme.textColor
                palette.highlightedText: MMPTheme.textColor
                palette.highlight: MMPTheme.ternaryBodyColor
                background: Rectangle {
                    implicitWidth: 220
                    color: MMPTheme.headerColor
                    border {
                        color: MMPTheme.borderColor
                        width: 1
                    }
                }

                Instantiator {
                    model: Polls.columnNames
                    delegate: MenuItem {
                        objectName: "sortItem" + index
                        text: modelData
                        icon.source: index !== Polls.sortColumn ? ""
                            : Polls.sortAscending ? MMPTheme.themeSelect("qrc:/icons/generic/ic_arrow_up_light.svg", "qrc:/icons/generic/ic_arrow_up_dark.svg")
                            : MMPTheme.themeSelect("qrc:/icons/generic/ic_arrow_down_light.svg", "qrc:/icons/generic/ic_arrow_down_dark.svg")
                        onTriggered: Polls.chooseSort(index)
                    }
                    onObjectAdded: (index, object) => sortMenu.insertItem(index, object)
                    onObjectRemoved: (index, object) => sortMenu.removeItem(object)
                }
            }
        }
    }

    Column {
        objectName: "noPolls"
        visible: pollListView.count === 0
        spacing: 5
        width: pollListView.width
        anchors.centerIn: pollListView
        Image {
            source: "qrc:/icons/generic/ic_no_result.svg"
            sourceSize: Qt.size(50, 50)
            anchors.horizontalCenter: parent.horizontalCenter
        }
        Text {
            objectName: "noPollsText"
            width: parent.width
            text: !Polls.available ? qsTranslate("VotingPage", "Polls and voting are available once the wallet is synced.")
                : Polls.searchText !== "" && (Polls.completedShown ? Polls.completedCount : Polls.activeCount) > 0
                  ? qsTr("No poll matches the search.")
                : qsTranslate("PollTab", "Press \"Refresh\" to update the list.") + "\n"
                  + qsTranslate("PollTab", "This may take several minutes.")
            color: MMPTheme.lightTextColor
            wrapMode: Text.WordWrap
            horizontalAlignment: Text.AlignHCenter
        }
    }

    // The polls stay when the wallet loses its sync, as in Widgets.
    Text {
        id: outOfSyncNotice
        objectName: "outOfSyncNotice"
        visible: !Polls.available && pollListView.count > 0
        text: qsTr("These polls may be out of date: the wallet is not in sync.")
        color: MMPTheme.lightTextColor
        wrapMode: Text.WordWrap
        horizontalAlignment: Text.AlignHCenter
        anchors {
            top: tabSelection.bottom
            topMargin: 10
            left: pollListView.left
            right: pollListView.right
        }
    }

    ListView {
        id: pollListView
        objectName: "pollList"
        clip: true
        enabled: Polls.available
        spacing: 10
        ScrollIndicator.vertical: ScrollIndicator {
            parent: pollListView.parent
            anchors {
                top: pollListView.top
                bottom: pollListView.bottom
                right: pollListView.right
                rightMargin: 1
            }
        }
        anchors {
            top: outOfSyncNotice.visible ? outOfSyncNotice.bottom : tabSelection.bottom
            left: parent.left
            right: parent.right
            bottom: parent.bottom
            margins: 10
        }
        model: Polls.completedShown ? Polls.completedPolls : Polls.activePolls
        delegate: Rectangle {
            width: parent ? parent.width : 0
            height: 200
            color: MMPTheme.bodyColor
            radius: 4
            Accessible.role: Accessible.ListItem
            Accessible.name: model.accessibleText

            Text {
                id: titleLabel
                objectName: "titleLabel"
                text: model.title
                textFormat: Text.PlainText
                color: MMPTheme.textColor
                font.weight: Font.DemiBold
                elide: Text.ElideRight
                anchors {
                    top: parent.top
                    topMargin: 15
                    left: parent.left
                    leftMargin: 20
                    right: markerRow.left
                    rightMargin: 10
                }
            }
            Row {
                id: markerRow
                spacing: 5
                anchors {
                    right: parent.right
                    rightMargin: 20
                    verticalCenter: titleLabel.verticalCenter
                }
                Pill {
                    objectName: "stalePill"
                    visible: model.isStale
                    color: MMPTheme.cLightSlateGray
                    text: qsTranslate("PollCard", "Stale")
                }
                Pill {
                    objectName: "validatedPill"
                    visible: model.isValidated
                    color: MMPTheme.cDullLime
                    text: qsTranslate("PollCard", "Validated")
                }
                Pill {
                    objectName: "invalidPill"
                    visible: model.isInvalid
                    color: MMPTheme.cCarminePink
                    text: qsTranslate("PollCard", "Invalid")
                }
            }
            Text {
                id: expirationLabel
                text: qsTr("Expiration:")
                color: MMPTheme.textColor
                anchors {
                    top: titleLabel.bottom
                    topMargin: 15
                    left: titleLabel.left
                }
            }
            Text {
                id: bestAnswerLabel
                text: qsTr("Top Answer:")
                color: MMPTheme.textColor
                anchors {
                    top: expirationLabel.bottom
                    topMargin: 5
                    left: titleLabel.left
                }
            }
            Text {
                id: expirationDataLabel
                color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
                text: model.expirationText
                anchors {
                    top: titleLabel.bottom
                    topMargin: 15
                    left: expirationLabel.right
                    leftMargin: 20
                }
            }
            Text {
                id: bestAnswerDataLabel
                color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
                objectName: "topAnswerLabel"
                text: model.topAnswer
                textFormat: Text.PlainText
                elide: Text.ElideRight
                anchors {
                    top: expirationDataLabel.bottom
                    topMargin: 5
                    left: expirationDataLabel.left
                    right: parent.horizontalCenter
                    rightMargin: -20
                }
            }

            Text {
                id: activeVoteWeightLabel
                text: qsTr("Active Vote Weight:")
                color: MMPTheme.textColor
                anchors {
                    left: titleLabel.left
                    top: bestAnswerLabel.bottom
                    topMargin: 5
                }
            }
            Text {
                id: activeVoteWeightDataLabel
                text: model.activeWeightText
                color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
                anchors {
                    left: activeVoteWeightLabel.right
                    leftMargin: 10
                    top: activeVoteWeightLabel.top
                }
            }

            Text {
                id: votesLabel
                color: MMPTheme.textColor
                text: qsTr("Votes:")
                anchors {
                    top: expirationLabel.top
                    left: parent.horizontalCenter
                    leftMargin: 70
                }
            }
            Text {
                id: votesDataLabel
                color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
                text: model.votesText
                anchors {
                    left: weightDataLabel.left
                    top: votesLabel.top
                }
            }
            Text {
                id: weightLabel
                color: MMPTheme.textColor
                text: qsTr("Total Weight:")
                anchors {
                    left: votesLabel.left
                    top: bestAnswerLabel.top
                }
            }
            Text {
                id: weightDataLabel
                text: model.totalWeightText
                color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
                anchors {
                    top: weightLabel.top
                    left: weightLabel.right
                    leftMargin: 10
                }
            }
            Text {
                id: percentActiveVoteWeightLabel
                text: qsTr("% of AVW:")
                visible: model.percentText !== ""
                color: MMPTheme.textColor
                anchors {
                    left: votesLabel.left
                    top: activeVoteWeightLabel.top
                }
            }
            Text {
                id: percentActiveVoteWeightDataLabel
                color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
                text: model.percentText
                anchors {
                    top: percentActiveVoteWeightLabel.top
                    left: weightDataLabel.left
                }
            }

            Grid {
                id: ownVoteGrid
                columns: 2
                rowSpacing: 5
                anchors {
                    left: titleLabel.left
                    top: activeVoteWeightLabel.bottom
                    topMargin: 5
                }
                readonly property real firstWidth: votesLabel.x - titleLabel.x
                readonly property real secondWidth: parent.width - votesLabel.x - 20
                CardField {
                    width: parent.firstWidth
                    label: qsTranslate("PollCard", "Your Vote(s):")
                    value: model.myVoteText
                }
                CardField {
                    width: parent.secondWidth
                    label: qsTranslate("PollCard", "Your Vote Weight(s):")
                    value: model.myWeightText
                }
                CardField {
                    width: parent.firstWidth
                    label: model.typeText
                    value: model.remainingText
                    valueColor: model.isUrgent ? MMPTheme.cCarminePink : MMPTheme.translucent(MMPTheme.textColor, 0.7)
                }
                CardField {
                    width: parent.secondWidth
                    visible: model.myPercentText !== ""
                    label: qsTranslate("PollCard", "Your % of AVW:")
                    value: model.myPercentText
                }
            }

            Rectangle {
                id: pollFooterRect
                color: MMPTheme.ternaryBodyColor
                anchors {
                    top: ownVoteGrid.bottom
                    topMargin: 15
                    left: parent.left
                    right: parent.right
                    bottom: parent.bottom
                    bottomMargin: 4
                }
                Rectangle {
                    id: pollFooterRectCornerRect
                    height: 8
                    radius: 4
                    color: MMPTheme.ternaryBodyColor
                    anchors {
                        verticalCenter: parent.bottom
                        left: parent.left
                        right: parent.right
                    }
                }
                Rectangle {
                    id: balanceIndicatorCircle
                    color: MMPTheme.cHavelockBlue
                    height: 20
                    width: balanceLabel.implicitWidth + 20
                    radius: 10
                    visible: model.weighsBalance
                    anchors {
                        left: parent.left
                        verticalCenter: parent.verticalCenter
                        leftMargin: 20
                    }

                    Text {
                        id: balanceLabel
                        color: MMPTheme.cWhite
                        text: qsTr("Balance")
                        anchors.centerIn: parent
                        verticalAlignment: Text.AlignVCenter
                        horizontalAlignment: Text.AlignHCenter
                    }
                }
                Rectangle {
                    id: magnitudeIndicatorCircle
                    color: MMPTheme.cDullLime
                    height: 20
                    width: magnitudeLabel.implicitWidth + 20
                    radius: 10
                    visible: model.weighsMagnitude
                    anchors {
                        left: balanceIndicatorCircle.visible ? balanceIndicatorCircle.right : parent.left
                        verticalCenter: parent.verticalCenter
                        leftMargin: balanceIndicatorCircle.visible ? 10 : 20
                    }

                    Text {
                        id: magnitudeLabel
                        color: MMPTheme.cWhite
                        text: qsTr("Magnitude")
                        anchors.centerIn: parent
                        verticalAlignment: Text.AlignVCenter
                        horizontalAlignment: Text.AlignHCenter
                    }
                }

                Button {
                    id: detailsButton
                    objectName: "detailsButton"
                    text: qsTr("Details")
                    icon.source: MMPTheme.isLightTheme ? "qrc:/icons/buttons/ic_btn_details_light.svg" : "qrc:/icons/buttons/ic_btn_details_dark.svg"
                    onClicked: window.openWindow("PollDetailsWindow.qml", { poll: Polls.snapshot(model.pollId) })
                    anchors {
                        right: parent.right
                        rightMargin: 10
                        verticalCenter: parent.verticalCenter
                    }
                }
                Button {
                    id: voteButton
                    objectName: "voteButton"
                    text: qsTr("Vote")
                    icon.source: MMPTheme.isLightTheme ? "qrc:/icons/buttons/ic_btn_vote_light.svg" : "qrc:/icons/buttons/ic_btn_vote_dark.svg"
                    visible: model.canVote
                    onClicked: window.openWindow("PollVoteWindow.qml", { poll: Polls.snapshot(model.pollId) })
                    anchors {
                        right: detailsButton.left
                        rightMargin: 10
                        verticalCenter: parent.verticalCenter
                    }
                }

            }
        }
    }
}
