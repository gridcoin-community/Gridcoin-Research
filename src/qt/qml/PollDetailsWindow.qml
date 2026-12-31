/*
    A window showing detailed information about a poll such as the poll description and current votes
    It shows the copy it is opened with, so a later read of the polls does not change it. Anyone can
    write a poll, so its texts are plain text and its link opens only an address Polls has checked.
*/
import QtQuick
import QtQuick.Window
import QtQuick.Controls
import MMPTheme 1.0

Window {
    id: window
    title: qsTranslate("PollResultDialog", "Poll Details")
    width: 700
    height: 600
    minimumWidth: 450
    minimumHeight: 250
    flags: Qt.Dialog
    property var poll: ({ choices: [], fields: [] })     //As Polls.snapshot() returns it

    Shortcut {
        sequences: [StandardKey.Close]
        onActivated: window.close()
    }

    Rectangle {
        id: background
        color: MMPTheme.backgroundColor
        anchors.fill: parent

        Rectangle {
            id: body
            color: MMPTheme.bodyColor
            radius: 4
            anchors {
                top: parent.top
                bottom: parent.bottom
                left: parent.left
                right: parent.right
                margins: 10
            }
            ListView {
                id: pollResultListView
                objectName: "pollResultList"
                clip: true
                ScrollIndicator.vertical: ScrollIndicator {
                    parent: pollResultListView.parent
                    anchors {
                        top: pollResultListView.top
                        bottom: pollResultListView.bottom
                        right: pollResultListView.right
                        rightMargin: 1
                    }
                }
                anchors {
                    left: parent.left
                    right: parent.right
                    top: parent.top
                    bottom: parent.bottom
                    margins: 20
                }
                header: Column {
                    width: pollResultListView.width
                    spacing: 10
                    bottomPadding: 20
                    Text {
                        text: window.poll.startText + " → " + window.poll.expirationText
                        color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
                    }
                    Text {
                        objectName: "titleLabel"
                        width: parent.width
                        text: window.poll.title
                        textFormat: Text.PlainText
                        color: MMPTheme.textColor
                        font.weight: Font.DemiBold
                        font.pixelSize: 14
                        wrapMode: Text.Wrap
                    }
                    Text {
                        objectName: "questionLabel"
                        width: parent.width
                        visible: text !== ""
                        text: window.poll.question
                        textFormat: Text.PlainText
                        color: MMPTheme.textColor
                        wrapMode: Text.Wrap
                    }
                    Text {
                        objectName: "linkLabel"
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
                    Row {
                        visible: window.poll.topAnswer !== ""
                        spacing: 5
                        Text {
                            id: topAnswerLabel
                            text: qsTranslate("PollDetails", "Top Answer:")
                            color: MMPTheme.textColor
                        }
                        Text {
                            objectName: "topAnswerLabel"
                            width: pollResultListView.width - x
                            text: window.poll.topAnswer
                            textFormat: Text.PlainText
                            color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
                            wrapMode: Text.Wrap
                        }
                    }
                    Text {
                        visible: window.poll.fields.length > 0
                        text: qsTranslate("PollDetails", "Additional Fields")
                        color: MMPTheme.textColor
                    }
                    Repeater {
                        model: window.poll.fields
                        Text {
                            objectName: "fieldLabel" + index
                            width: pollResultListView.width
                            text: modelData.name + ": " + modelData.value
                            textFormat: Text.PlainText
                            color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
                            wrapMode: Text.Wrap
                        }
                    }
                }
                footer: Text {
                    objectName: "idLabel"
                    width: pollResultListView.width
                    text: qsTranslate("PollResultDialog", "Poll ID") + ": " + window.poll.id
                    textFormat: Text.PlainText
                    color: MMPTheme.translucent(MMPTheme.textColor, 0.5)
                    wrapMode: Text.Wrap
                }
                model: window.poll.choices
                delegate: Item {
                    id: resultDelegate
                    height: 80
                    width: parent ? parent.width : 0

                    Rectangle {
                        id: separatorRect
                        color: MMPTheme.separatorColor
                        height: 1
                        anchors {
                            left: parent.left
                            right: parent.right
                            top: parent.top
                        }
                    }
                    Text {
                        id: answerLabel
                        objectName: "answerLabel"
                        text: modelData.label
                        textFormat: Text.PlainText
                        elide: Text.ElideRight
                        color: MMPTheme.textColor
                        anchors {
                            left: parent.left
                            right: parent.right
                            top: separatorRect.bottom
                            topMargin: 10
                        }
                    }

                    ProgressBar {
                        id: voteProportionBar
                        objectName: "answerBar"
                        value: modelData.bar

                        anchors {
                            left: parent.left
                            right: parent.right
                            top: answerLabel.bottom
                            topMargin: 5
                        }
                        background: Rectangle {
                            id: barBackgroundRect
                            height: 12
                            radius: height/2
                            color: MMPTheme.ternaryBodyColor
                        }
                        contentItem: Item {
                            id: content
                            implicitWidth: 200
                            implicitHeight: 12
                            Rectangle {
                                height: parent.height
                                width: voteProportionBar.visualPosition * parent.width
                                radius: height/2
                                gradient: Gradient{
                                    orientation: Gradient.Horizontal
                                    GradientStop {
                                        position: 0.0
                                        color: "#00dbde"
                                    }
                                    GradientStop {
                                        position: 1.0
                                        color: {
                                            var startRed = 0
                                            var startGreen = 219
                                            var startBlue = 222
                                            var endRed = 252
                                            var endGreen = 0
                                            var endBlue = 255
                                            var outRed = voteProportionBar.value * endRed + (1-voteProportionBar.value) * startRed
                                            var outGreen = voteProportionBar.value * endGreen + (1-voteProportionBar.value) * startGreen
                                            var outBlue = voteProportionBar.value * endBlue + (1-voteProportionBar.value) * startBlue
                                            return Qt.rgba(outRed/255, outGreen/255, outBlue/255, 1)
                                        }
                                    }
                                }
                            }
                        }
                    }

                    Text {
                        id: weightLabel
                        text: qsTr("Weight:")
                        color: MMPTheme.translucent(MMPTheme.textColor, 0.5)
                        anchors {
                            top: voteProportionBar.bottom
                            topMargin: 10
                            left: parent.left
                        }
                    }
                    Text {
                        id: weightDataLabel
                        text: modelData.weightText
                        color: MMPTheme.translucent(MMPTheme.textColor, 0.5)
                        anchors {
                            top: weightLabel.top
                            left: weightLabel.right
                            leftMargin: 5
                        }
                    }
                    Text {
                        id: answerPercentLabel
                        objectName: "answerPercent"
                        text: modelData.percentText
                        color: MMPTheme.translucent(MMPTheme.textColor, 0.5)
                        anchors {
                            top: weightLabel.top
                            right: parent.right
                        }
                    }
                }
            }
        }
    }
}
