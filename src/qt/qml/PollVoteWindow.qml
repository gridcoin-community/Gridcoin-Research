/*
    Window to vote on a poll.
    It shows the copy of the poll it is opened with. Anyone can write a poll, so its texts are plain
    text and its link opens only an address Polls has checked. PollActions sends the vote and keeps the
    request: the user may close this window at any time.
*/
import QtQuick
import QtQuick.Window
import QtQuick.Controls
import MMPTheme 1.0
import Gridcoin.Qml

Window {
    id: window
    title: qsTr("Vote")
    width: 700
    height: 600
    minimumWidth: 480
    minimumHeight: 450
    flags: Qt.Dialog

    property var poll: ({ ballot: [], multipleChoice: false })     //As Polls.snapshot() returns it
    // The picked answers, by their places in the poll's own order.
    property var chosen: []
    // This window's request, or 0, and why the last one failed.
    property double requestId: 0
    property string failureText: ""
    // Set once the vote was sent: the summary takes the place of the answers.
    property string voteId: ""

    function pick(index) {
        if (!window.poll.multipleChoice) {
            window.chosen = [index]
        } else if (window.chosen.indexOf(index) === -1) {
            window.chosen = window.chosen.concat([index]).sort(function (a, b) { return a - b })
        } else {
            window.chosen = window.chosen.filter(function (i) { return i !== index })
        }
    }

    function submit() {
        window.failureText = ""
        window.requestId = PollActions.vote(window.poll.id, window.poll.title, window.chosen)
    }

    Shortcut {
        sequences: [StandardKey.Close]
        onActivated: window.close()
    }

    // The user's close only: hiding a window does not emit this.
    onClosing: {
        var id = window.requestId
        window.requestId = 0
        if (id !== 0) PollActions.windowClosed(id)
    }

    Connections {
        target: PollActions
        function onFinished(id, outcome, text, txid) {
            if (id !== window.requestId) return
            window.requestId = 0
            window.failureText = text
            window.voteId = txid
        }
    }

    Rectangle {
        id: background
        color: MMPTheme.backgroundColor
        anchors.fill: parent

        // The passphrase prompt of this window's own request. The main
        // window's dialog leaves it out: it could be covered by this window.
        UnlockDialog {
            accepts: function (id) {
                return id === PollActions.unlockId && window.requestId !== 0 && window.requestId === PollActions.requestId
            }
        }

        Rectangle {
            id: body
            color: MMPTheme.bodyColor
            radius: 4
            anchors {
                top: parent.top
                bottom: submitVoteButton.top
                left: parent.left
                right: parent.right
                margins: 10
            }
            Column {
                id: pollHeader
                spacing: 10
                anchors {
                    top: parent.top
                    left: parent.left
                    right: parent.right
                    margins: 20
                }
                Text {
                    objectName: "pollTitleLabel"
                    width: parent.width
                    text: window.poll.title
                    textFormat: Text.PlainText
                    color: MMPTheme.textColor
                    font.weight: Font.DemiBold
                    font.pixelSize: 14
                    wrapMode: Text.Wrap
                }
                Text {
                    objectName: "pollQuestionLabel"
                    width: parent.width
                    visible: text !== ""
                    text: window.poll.question
                    textFormat: Text.PlainText
                    color: MMPTheme.textColor
                    wrapMode: Text.Wrap
                }
                Text {
                    objectName: "pollLinkLabel"
                    width: parent.width
                    text: window.poll.url
                    textFormat: Text.PlainText
                    color: linkArea.enabled ? MMPTheme.cHavelockBlue : MMPTheme.textColor
                    wrapMode: Text.Wrap
                    MouseArea {
                        id: linkArea
                        objectName: "linkArea"
                        enabled: window.poll.urlTarget !== ""
                        width: parent.contentWidth
                        height: parent.contentHeight
                        cursorShape: Qt.PointingHandCursor
                        onClicked: Qt.openUrlExternally(window.poll.urlTarget)
                    }
                }
                Rectangle {
                    height: 1
                    width: parent.width
                    color: MMPTheme.separatorColor
                }
            }
            ListView {
                id: voteOptionsListView
                objectName: "voteOptionsList"
                visible: window.voteId === ""
                // The answers cannot change under a vote that is being sent.
                enabled: window.requestId === 0
                clip: true
                spacing: 10
                anchors {
                    left: parent.left
                    right: parent.right
                    top: pollHeader.bottom
                    bottom: failureLabel.top
                    margins: 20
                }
                model: window.poll.ballot
                ButtonGroup { //Provises mutually exclusive buttons
                    id: optionButtonGroup
                }

                delegate: MouseArea {
                    id: optionDelegate
                    width: voteOptionsListView.width
                    height: Math.max(choiceLoader.height, choiceLabel.implicitHeight)
                    onClicked: window.pick(index)
                    // What the two kinds of button show, whichever is loaded.
                    property bool picked: window.chosen.indexOf(index) !== -1

                    Loader {
                        id: choiceLoader
                        sourceComponent: window.poll.multipleChoice ? checkBoxComponent : radioButtonComponent
                    }
                    Component {
                        id: checkBoxComponent
                        CheckBox {
                            objectName: "voteChoice"
                            checked: optionDelegate.picked
                            onToggled: window.pick(index)
                        }
                    }
                    Component {
                        id: radioButtonComponent
                        RadioButton {
                            objectName: "voteChoice"
                            ButtonGroup.group: optionButtonGroup
                            checked: optionDelegate.picked
                            onToggled: window.pick(index)
                        }
                    }
                    Text {
                        id: choiceLabel
                        objectName: "voteChoiceLabel"
                        text: modelData
                        textFormat: Text.PlainText
                        color: MMPTheme.textColor
                        wrapMode: Text.Wrap
                        anchors {
                            left: choiceLoader.right
                            leftMargin: 5
                            right: parent.right
                        }
                    }
                }
            }
            Text {
                id: failureLabel
                objectName: "voteFailure"
                text: window.failureText
                textFormat: Text.PlainText
                color: MMPTheme.cCarminePink
                wrapMode: Text.Wrap
                anchors {
                    left: parent.left
                    right: parent.right
                    bottom: parent.bottom
                    margins: 20
                }
            }
            Column {
                objectName: "voteSummary"
                visible: window.voteId !== ""
                spacing: 10
                anchors {
                    left: parent.left
                    right: parent.right
                    top: pollHeader.bottom
                    margins: 20
                }
                Text {
                    text: qsTranslate("VoteWizardSummaryPage", "Vote Submitted")
                    color: MMPTheme.textColor
                    font.weight: Font.DemiBold
                }
                Text {
                    objectName: "votedAnswers"
                    width: parent.width
                    text: window.chosen.map(function (i) { return window.poll.ballot[i] }).join("\n")
                    textFormat: Text.PlainText
                    color: MMPTheme.textColor
                    wrapMode: Text.Wrap
                }
                Text {
                    width: parent.width
                    text: qsTranslate("VoteWizardSummaryPage", "Your vote will tally with the next block.")
                    color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
                    wrapMode: Text.Wrap
                }
                Text {
                    objectName: "voteIdLabel"
                    width: parent.width
                    text: window.voteId
                    textFormat: Text.PlainText
                    color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
                    wrapMode: Text.Wrap
                }
                Button {
                    objectName: "copyVoteIdButton"
                    text: qsTranslate("VoteWizardSummaryPage", "Copy ID")
                    onClicked: Clipboard.setText(window.voteId)
                }
            }
        }

        Button {
            id: submitVoteButton
            icon.source: MMPTheme.themeSelect("qrc:/icons/buttons/ic_btn_vote_light.svg", "qrc:/icons/buttons/ic_btn_vote_dark.svg")
            text: qsTr("Vote")
            objectName: "submitVoteButton"
            visible: window.voteId === ""
            enabled: window.chosen.length > 0 && window.requestId === 0
            onClicked: window.submit()
            anchors {
                bottom: parent.bottom
                right: parent.right
                margins: 10
            }
        }
    }
}
