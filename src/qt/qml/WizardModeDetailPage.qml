/*
    The researcher wizard's help page: what each participation mode gives, with
    the choice repeated above the columns.
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MMPTheme 1.0
import Gridcoin.Qml

Item {
    id: page

    // One row for each property of the modes: solo, pool, staking only. A
    // string is shown as it is, a bool as an icon.
    readonly property var rows: [
        [qsTranslate("ResearcherWizardModeDetailPage", "Earn BOINC Rewards"), true, true, false],
        [qsTranslate("ResearcherWizardModeDetailPage", "Earn 10 GRC Block Reward"), true, false, true],
        [qsTranslate("ResearcherWizardModeDetailPage", "Helps Secure Network"), true, false, true],
        [qsTranslate("ResearcherWizardModeDetailPage", "Decentralized"), true, false, true],
        [qsTranslate("ResearcherWizardModeDetailPage", "Ability to Vote"), true, false, true],
        [qsTranslate("ResearcherWizardModeDetailPage", "Keep 100% of Rewards"), true, false, true],
        [qsTranslate("ResearcherWizardModeDetailPage", "No Upfront Investment"), false, true, false],
        [qsTranslate("ResearcherWizardModeDetailPage", "BOINC Leaderboards"), true,
         qsTranslate("ResearcherWizardModeDetailPage", "Pool Only"), false]
    ]

    component ModeButton: RadioButton {
        id: modeButton
        property int choice: ResearcherSetup.NoChoice
        checked: ResearcherSetup.chosenMode === modeButton.choice
        onToggled: if (checked) ResearcherSetup.chosenMode = modeButton.choice
        opacity: enabled ? 1 : 0.5
        Layout.alignment: Qt.AlignHCenter
        contentItem: Text {
            leftPadding: modeButton.indicator.width + modeButton.spacing
            text: modeButton.text
            color: MMPTheme.cWhite
            font.pixelSize: 15
            verticalAlignment: Text.AlignVCenter
        }
    }

    Text {
        id: titleText
        text: qsTranslate("ResearcherWizardModeDetailPage", "How can I participate?")
        color: MMPTheme.cWhite
        font.pixelSize: 24
        font.weight: Font.Medium
        anchors {
            top: parent.top
            horizontalCenter: parent.horizontalCenter
            topMargin: 60
        }
    }

    GridLayout {
        columns: 4
        columnSpacing: 20
        rowSpacing: 18
        anchors {
            top: titleText.bottom
            left: parent.left
            right: parent.right
            topMargin: 40
            leftMargin: 40
            rightMargin: 40
        }

        Text {
            text: qsTranslate("ResearcherWizardModeDetailPage", "My Choice:")
            color: MMPTheme.cWhite
            font.pixelSize: 15
            Layout.fillWidth: true
        }
        ModeButton {
            objectName: "detailSoloChoice"
            text: qsTranslate("ResearcherWizardModeDetailPage", "Solo")
            choice: ResearcherSetup.SoloChoice
            enabled: ResearcherSetup.modeAvailable(ResearcherSetup.SoloChoice)
        }
        ModeButton {
            objectName: "detailPoolChoice"
            text: qsTranslate("ResearcherWizardModeDetailPage", "Pool")
            choice: ResearcherSetup.PoolChoice
            enabled: ResearcherSetup.modeAvailable(ResearcherSetup.PoolChoice)
        }
        ModeButton {
            objectName: "detailStakerChoice"
            text: qsTranslate("ResearcherWizardModeDetailPage", "Non-cruncher")
            choice: ResearcherSetup.NoncruncherChoice
        }

        Repeater {
            model: page.rows.length * 4
            Item {
                id: cell
                required property int index
                readonly property var value: page.rows[Math.floor(cell.index / 4)][cell.index % 4]
                readonly property bool isText: typeof cell.value === "string"
                implicitWidth: cell.isText ? cellText.implicitWidth : 16
                implicitHeight: Math.max(cellText.implicitHeight, 16)
                Layout.alignment: cell.index % 4 === 0 ? Qt.AlignLeft : Qt.AlignHCenter

                Text {
                    id: cellText
                    visible: cell.isText
                    text: cell.isText ? cell.value : ""
                    color: MMPTheme.translucent(MMPTheme.cWhite, 0.8)
                    font.pixelSize: 14
                }
                Image {
                    visible: !cell.isText
                    anchors.centerIn: parent
                    sourceSize: Qt.size(16, 16)
                    source: cell.value === true ? "qrc:/icons/onboarding/ic_onboarding_table_yes.svg"
                                                : "qrc:/icons/onboarding/ic_onboarding_table_no.svg"
                }
            }
        }
    }

    Text {
        objectName: "wizardUnavailable"
        text: ResearcherSetup.unavailableText
        color: MMPTheme.cWhite
        font.pixelSize: 13
        opacity: 0.8
        anchors {
            bottom: buttonRow.top
            horizontalCenter: parent.horizontalCenter
            bottomMargin: 20
        }
    }

    Item {
        id: buttonRow
        height: backButton.implicitHeight
        anchors {
            bottom: parent.bottom
            left: parent.left
            right: parent.right
            margins: 40
            bottomMargin: 30
        }
        OnboardingButton {
            id: backButton
            objectName: "wizardBack"
            text: qsTr("Back")
            enabled: ResearcherSetup.canGoBack
            onClicked: ResearcherSetup.back()
            anchors.left: parent.left
        }
        OnboardingPageIndicator {
            currentPage: 1
            anchors.centerIn: parent
        }
        OnboardingButton {
            objectName: "wizardContinue"
            text: qsTr("Continue")
            enabled: ResearcherSetup.canContinue
            onClicked: ResearcherSetup.next()
            anchors.right: parent.right
        }
    }
}
