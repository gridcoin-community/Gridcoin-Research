/*
    The researcher wizard's project page: the CPID the core selected, and the
    BOINC projects it found, with the whitelisted ones that are not attached.
*/
import QtQuick
import QtQuick.Layouts
import MMPTheme 1.0
import Gridcoin.Qml

Item {
    id: page

    component Label: Text {
        color: MMPTheme.cWhite
        font.pixelSize: 13
        font.weight: Font.Medium
    }
    // Values the user, the core or the BOINC folder supplies.
    component Value: Text {
        textFormat: Text.PlainText
        color: MMPTheme.translucent(MMPTheme.cWhite, 0.8)
        font.pixelSize: 13
        elide: Text.ElideMiddle
        Layout.fillWidth: true
    }

    Text {
        id: titleText
        text: qsTranslate("ResearcherWizardProjectsPage", "BOINC CPID Detection")
        color: MMPTheme.cWhite
        font.pixelSize: 24
        font.weight: Font.Medium
        anchors {
            top: parent.top
            horizontalCenter: parent.horizontalCenter
            topMargin: 60
        }
    }
    Text {
        id: introText
        text: qsTranslate("ResearcherWizardProjectsPage", "Gridcoin scans the BOINC projects on your computer to find an eligible cross-project identifier (CPID). The network tracks CPIDs to allocate research rewards.")
        color: MMPTheme.translucent(MMPTheme.cWhite, 0.8)
        font.pixelSize: 13
        wrapMode: Text.WordWrap
        horizontalAlignment: Text.AlignHCenter
        anchors {
            top: titleText.bottom
            left: parent.left
            right: parent.right
            topMargin: 15
            leftMargin: 40
            rightMargin: 40
        }
    }

    GridLayout {
        id: summaryGrid
        columns: 2
        columnSpacing: 15
        rowSpacing: 6
        anchors {
            top: introText.bottom
            left: parent.left
            right: refreshButton.left
            topMargin: 20
            leftMargin: 40
            rightMargin: 15
        }
        Label { text: qsTranslate("ResearcherWizardProjectsPage", "Email Address:") }
        Value {
            objectName: "projectsEmail"
            text: ResearcherSetup.email
        }
        Label { text: qsTranslate("ResearcherWizardProjectsPage", "BOINC Folder:") }
        Value {
            objectName: "projectsBoincFolder"
            text: ResearcherSetup.boincPath
        }
        Label { text: qsTranslate("ResearcherWizardProjectsPage", "Selected CPID:") }
        RowLayout {
            spacing: 6
            Image {
                source: ResearcherSetup.eligible ? "qrc:/icons/onboarding/ic_onboarding_table_yes.svg"
                                                 : "qrc:/icons/onboarding/ic_onboarding_table_no.svg"
                sourceSize: Qt.size(14, 14)
            }
            Value {
                objectName: "projectsCpid"
                text: ResearcherSetup.cpid
            }
        }
    }
    OnboardingButton {
        id: refreshButton
        objectName: "wizardRefresh"
        // Widgets' text without its mnemonic marker, as in
        // WalletPromptDialog.qml.
        text: qsTranslate("ResearcherWizardProjectsPage", "&Refresh").replace(/\s*\(&([^&])\)/g, "").replace(/&(&?)/g, "$1")
        enabled: !ResearcherSetup.busy
        onClicked: ResearcherSetup.refresh()
        Accessible.description: qsTranslate("ResearcherWizardProjectsPage", "Re-scan the BOINC projects on your computer.")
        anchors {
            right: parent.right
            rightMargin: 40
            verticalCenter: summaryGrid.verticalCenter
        }
    }

    WizardProjectTable {
        objectName: "projectTable"
        anchors {
            top: summaryGrid.bottom
            left: parent.left
            right: parent.right
            bottom: buttonRow.top
            topMargin: 20
            leftMargin: 40
            rightMargin: 40
            // Room for the window's busy indicator and error text.
            bottomMargin: 45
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
            currentPage: 3
            anchors.centerIn: parent
        }
        OnboardingButton {
            objectName: "wizardContinue"
            text: qsTr("Finish")
            enabled: ResearcherSetup.canContinue
            onClicked: ResearcherSetup.next()
            anchors.right: parent.right
        }
    }
}
