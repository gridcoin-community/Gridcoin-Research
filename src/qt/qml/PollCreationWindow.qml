/*
    A window for the creation of polls.
    The poll types, the projects and the limits come from PollActions.readPollForm(), called when the
    window opens and, while it has no types, again when polls become available.
    PollActions sends the poll and keeps the request: the user may close this window at any time.
*/
import QtQuick
import QtQuick.Window
import QtQuick.Controls
import QtQuick.Layouts
import MMPTheme 1.0
import Gridcoin.Qml

Window {
    id: window
    title: qsTr("Create Poll")
    width: 700
    height: 600
    minimumWidth: 480
    minimumHeight: 450
    flags: Qt.Dialog

    // What PollActions.readPollForm() brought, the id of that read, and
    // whether it has ended.
    property var form: ({ types: [], projects: [], extraFields: false, maxDays: 0, maxTitle: 0, maxQuestion: 0,
                          maxUrl: 0, maxChoice: 0, maxChoices: 0, maxProjectName: 0, maxProjectUrl: 0 })
    property double formId: 0
    property bool formRead: false
    readonly property bool ready: Polls.available && window.form.types.length > 0
    // This window's request, or 0, the title of its poll, and why the last
    // one failed.
    property double requestId: 0
    property string sentTitle: ""
    property string failureText: ""

    function readForm() {
        window.formId = PollActions.readPollForm()
        window.formRead = window.formId === 0
    }

    function submit(poll) {
        window.failureText = ""
        window.sentTitle = poll.title
        window.requestId = PollActions.createPoll(poll)
    }

    Component.onCompleted: readForm()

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
        target: Polls
        function onAvailableChanged() {
            if (Polls.available && window.form.types.length === 0) window.readForm()
        }
    }

    Connections {
        target: PollActions
        function onPollFormRead(id, form) {
            if (id !== window.formId) return
            window.form = form
            window.formRead = true
        }
        function onFeeConfirmationRequested(id, title, text) {
            if (id !== window.requestId) return
            feePrompt.feeId = id
            feePrompt.title = title
            feePrompt.text = text
            feePrompt.open()
        }
        function onFinished(id, outcome, text, txid) {
            if (id !== window.requestId) return
            window.requestId = 0
            window.failureText = text
            if (txid !== "") stackView.replace(null, pollSummaryView, {pollTitle: window.sentTitle, pollId: txid})
        }
    }

    Rectangle {
        color: MMPTheme.backgroundColor
        anchors.fill: parent

        WalletPromptDialog {
            id: feePrompt
            objectName: "feePrompt"
            property double feeId: 0
            defaultYes: true
            noText: qsTr("No")
            onAnswered: function (yes) { PollActions.confirmFee(feePrompt.feeId, yes) }
        }

        // The passphrase prompt of this window's own request, as in the vote
        // window.
        UnlockDialog {
            accepts: function (id) {
                return id === PollActions.unlockId && window.requestId !== 0 && window.requestId === PollActions.requestId
            }
        }

        // Why nothing can be sent, or why the last poll was not, under every
        // page.
        Text {
            id: messageLabel
            objectName: "createMessage"
            text: {
                if (!Polls.available) return qsTranslate("VotingPage", "Polls and voting are available once the wallet is synced.")
                if (window.formRead && window.form.types.length === 0) {
                    return qsTr("The poll types could not be read. Close this window and open it again to retry.")
                }
                return window.failureText
            }
            textFormat: Text.PlainText
            color: MMPTheme.cCarminePink
            wrapMode: Text.Wrap
            visible: text !== ""
            anchors {
                left: parent.left
                right: parent.right
                bottom: parent.bottom
                leftMargin: 20
                rightMargin: 20
                bottomMargin: 10
            }
        }
    }

    StackView {
        id: stackView
        initialItem: pollChoiceView
        anchors {
            fill: parent
            bottomMargin: messageLabel.visible ? messageLabel.implicitHeight + 10 : 0
        }
        onCurrentItemChanged: {
            if (currentItem && currentItem.defaultFocusItem) currentItem.defaultFocusItem.forceActiveFocus()
        }
    }

    Component {
        id: pollChoiceView
        Rectangle {
            id: choiceBackground
            objectName: "typePage"
            color: MMPTheme.backgroundColor
            // The chosen type, as PollActions.pollFormRead brings it, or null.
            readonly property var pollType: window.form.types[pollTypeComboBox.currentIndex] || null
            property Item defaultFocusItem: pollTypeComboBox
            Rectangle {
                id: choiceBody
                color: MMPTheme.bodyColor
                radius: 4
                anchors {
                    top: parent.top
                    bottom: nextButton.top
                    left: parent.left
                    right: parent.right
                    margins: 10
                }
                ScrollView {
                    id: contentScrollView
                    anchors.fill: parent
                    clip: true
                    contentWidth: availableWidth
                    contentHeight: createPollTitleLabel.implicitHeight + createPollTitleLabel.anchors.topMargin +
                                   communityGuidelinesLabel.implicitHeight + communityGuidelinesLabel.anchors.topMargin +
                                   guidelinesLink.implicitHeight + guidelinesLink.anchors.topMargin +
                                   separator.height + separator.anchors.topMargin +
                                   pollTypeLabel.implicitHeight + pollTypeLabel.anchors.topMargin +
                                   pollTypeDescription.implicitHeight + pollTypeDescription.anchors.topMargin +
                                   pollDurationLabel.implicitHeight + pollDurationLabel.anchors.topMargin

                    Text {
                        id: createPollTitleLabel
                        text: qsTr("Create a poll")
                        color: MMPTheme.textColor
                        font.weight: Font.DemiBold
                        font.pixelSize: 15
                        clip: true
                        anchors {
                            top: parent.top
                            left: parent.left
                            leftMargin: 30
                            topMargin: 20
                        }
                    }
                    Text {
                        id: communityGuidelinesLabel
                        text: qsTr("The Gridcoin community established guidelines for polls with requirements for each type. Please read the wiki for more information:")
                        color: MMPTheme.textColor
                        wrapMode: Text.WordWrap
                        anchors {
                            top: createPollTitleLabel.bottom
                            left: createPollTitleLabel.left
                            right: parent.right
                            topMargin: 20
                            rightMargin: 20

                        }
                    }
                    ClickableLink {
                        id: guidelinesLink
                        urlString: "https://gridcoin.us/wiki/voting.html"
                        displayString: "gridcoin.us/wiki/voting.html"
                        anchors {
                            top: communityGuidelinesLabel.bottom
                            left: communityGuidelinesLabel.left
                            topMargin: 10
                        }
                    }
                    Rectangle {
                        id: separator
                        height: 1
                        color: MMPTheme.separatorColor
                        anchors {
                            top: guidelinesLink.bottom
                            left: parent.left
                            right: parent.right
                            leftMargin: 30
                            rightMargin: 30
                            topMargin: 20
                        }
                    }
                    Text {
                        id: pollTypeLabel
                        text: qsTr("Poll Type:")
                        color: MMPTheme.textColor
                        anchors {
                            top: separator.bottom
                            left: separator.left
                            topMargin: 20
                        }
                    }
                    ComboBox {
                        id: pollTypeComboBox
                        objectName: "pollTypeList"
                        focus: true
                        Component.onCompleted: forceActiveFocus()
                        KeyNavigation.tab: nextButton
                        // While its list is open, the box keeps the key and takes the marked type.
                        function returnPressed (event) {
                            if (popup.visible) event.accepted = false
                            else nextButton.activate()
                        }
                        Keys.onReturnPressed: event => returnPressed(event)
                        Keys.onEnterPressed: event => returnPressed(event)
                        model: window.form.types.map(function (type) { return type.name })
                        anchors {
                            left: pollTypeLabel.right
                            leftMargin: 10
                            verticalCenter: pollTypeLabel.verticalCenter
                        }
                    }
                    Text {
                        id: pollTypeDescription
                        objectName: "pollTypeDescription"
                        text: choiceBackground.pollType ? choiceBackground.pollType.description : ""
                        textFormat: Text.PlainText
                        color: MMPTheme.textColor
                        wrapMode: Text.WordWrap
                        anchors {
                            top: pollTypeLabel.bottom
                            left: parent.left
                            right: parent.right
                            leftMargin: 30
                            rightMargin: 30
                            topMargin: 20
                        }
                    }
                    Text {
                        id: pollDurationLabel
                        objectName: "pollMinDays"
                        text: choiceBackground.pollType ? qsTr("Minimum duration: %1 days").arg(choiceBackground.pollType.minDays) : ""
                        color: MMPTheme.textColor
                        wrapMode: Text.WordWrap
                        anchors {
                            top: pollTypeDescription.bottom
                            left: parent.left
                            right: parent.right
                            leftMargin: 30
                            rightMargin: 30
                            topMargin: 10
                        }
                    }
                }
            }
            Button {
                id: nextButton
                objectName: "nextButton"
                text: qsTr("Next")
                enabled: window.ready && choiceBackground.pollType !== null
                icon.source: MMPTheme.themeSelect("/icons/generic/ic_chevron_right_light.svg", "/icons/generic/ic_chevron_right_dark.svg")
                onClicked: activate()
                Keys.onEnterPressed: activate()
                Keys.onReturnPressed: activate()
                KeyNavigation.tab: pollTypeComboBox
                function activate () {
                    if (!enabled) return
                    var pollType = choiceBackground.pollType
                    stackView.push(pollType.isProject ? projectSelectionView : pollCreationDetailView, {pollType: pollType})
                }
                anchors {
                    bottom: parent.bottom
                    right: parent.right
                    margins: 10
                }
            }
        }
    }

    Component {
        id: pollCreationDetailView
        Rectangle {
            id: detailBackground
            objectName: "detailPage"
            color: MMPTheme.backgroundColor
            property Item defaultFocusItem: durationSpinbox
            // The chosen type, and what a project poll starts with: its title
            // and the fields sent with it.
            property var pollType: ({})
            property string pollTitle
            property var pollFields: []
            // The texts of the own answers, trimmed.
            property var choices: []
            readonly property bool ownChoices: responseTypeComboBox.currentIndex !== 0
            readonly property bool complete: {
                if (titleTextEdit.text.trim() === "" || discussionURLTextField.text.trim() === "") return false
                return !ownChoices || (choices.length >= 2 && choices.indexOf("") === -1)
            }

            function readChoices() {
                var texts = []
                for (var i = 0; i < choicesListModel.count; ++i) texts.push(choicesListModel.get(i).choiceText.trim())
                detailBackground.choices = texts
            }

            function submit() {
                // A number still being typed counts once its field has lost
                // the focus.
                createPollButton.forceActiveFocus()
                window.submit({
                    type: pollType.type,
                    title: titleTextEdit.text,
                    days: durationSpinbox.value,
                    question: questionTextField.text,
                    url: discussionURLTextField.text,
                    weightType: weightTypeComboBox.currentIndex,
                    responseType: responseTypeComboBox.currentIndex,
                    choices: ownChoices ? choices : [],
                    fields: pollFields
                })
            }

            Component.onCompleted: readChoices()

            Rectangle {
                id: detailBody
                color: MMPTheme.bodyColor
                radius: 4
                clip: true
                anchors {
                    top: parent.top
                    bottom: createPollButton.top
                    left: parent.left
                    right: parent.right
                    margins: 10
                }
                ScrollView {
                    id: contentScrollView
                    anchors.fill: parent
                    clip: true
                    contentWidth: availableWidth
                    // The form cannot change under a poll that is being sent.
                    enabled: window.requestId === 0
                    contentHeight: createPollTitleLabel.implicitHeight + createPollTitleLabel.anchors.topMargin +
                                   separator.implicitHeight + separator.anchors.topMargin +
                                   formGrid.implicitHeight + formGrid.anchors.topMargin +
                                   20


                    Text {
                        id: createPollTitleLabel
                        text: qsTr("Poll Details")
                        color: MMPTheme.textColor
                        font.weight: Font.DemiBold
                        font.pixelSize: 15
                        clip: true
                        anchors {
                            top: parent.top
                            left: parent.left
                            leftMargin: 30
                            topMargin: 20
                        }
                    }
                    Rectangle {
                        id: separator
                        height: 1
                        color: MMPTheme.separatorColor
                        anchors {
                            top: createPollTitleLabel.bottom
                            left: parent.left
                            right: parent.right
                            leftMargin: 30
                            rightMargin: 30
                            topMargin: 20
                        }
                    }
                    GridLayout {
                        id: formGrid
                        rowSpacing: 20
                        columnSpacing: 20
                        columns: 2
                        anchors {
                            top: separator.bottom
                            left: parent.left
                            right: parent.right
                            leftMargin: 30
                            rightMargin: 30
                            topMargin: 20
                        }
                        Text {
                            id: lockedFieldsLabel
                            color: MMPTheme.highlightColor
                            visible: pollType.weightLocked || pollType.responseLocked
                            Layout.columnSpan: 2
                            text: qsTranslate("PollWizardDetailsPage", "Some fields are locked for the selected poll type.")
                            wrapMode: Text.WordWrap
                        }
                        Text {
                            id: pollTypeLabel
                            text: qsTr("Poll Type:")
                            color: MMPTheme.textColor
                        }
                        Item {
                            id: pollTypeDurationItem
                            height: pollTypeBackgroundRect.height
                            Layout.fillWidth: true
                            Rectangle {
                                id: pollTypeBackgroundRect
                                color: MMPTheme.lightTextColor
                                height: pollTypeDataLabel.implicitHeight + 12
                                width: pollTypeDataLabel.implicitWidth + 20
                                radius: 4
                                anchors {
                                    left: parent.left
                                    verticalCenter: parent.verticalCenter
                                }
                                Text {
                                    id: pollTypeDataLabel
                                    objectName: "chosenPollType"
                                    text: pollType.name
                                    textFormat: Text.PlainText
                                    font.weight: Font.DemiBold
                                    color: MMPTheme.themeSelect(MMPTheme.cWhite, "#161b24")
                                    verticalAlignment: Text.AlignVCenter
                                    horizontalAlignment: Text.AlignHCenter
                                    anchors.fill: parent
                                }
                            }
                            SpinBox {
                                id: durationSpinbox
                                objectName: "durationField"
                                width: 60
                                value: pollType.minDays
                                from: pollType.minDays
                                to: window.form.maxDays
                                editable: true
                                anchors {
                                    right: parent.right
                                    verticalCenter: parent.verticalCenter
                                }
                            }
                            Text {
                                id: durationLabel
                                text: qsTr("Duration (days):")
                                color: MMPTheme.textColor
                                elide: Text.ElideRight
                                horizontalAlignment: Text.AlignRight
                                anchors {
                                    right: durationSpinbox.left
                                    rightMargin: 10
                                    left: pollTypeBackgroundRect.right
                                    leftMargin: 10
                                    verticalCenter: parent.verticalCenter
                                }
                            }
                        }
                        Text {
                            id: titleLabel
                            text: qsTr("Title: ")
                            color: MMPTheme.textColor
                        }
                        TextField {
                            id: titleTextEdit
                            objectName: "titleField"
                            maximumLength: window.form.maxTitle
                            text: pollTitle
                            Layout.fillWidth: true
                        }
                        Text {
                            id: questionLabel
                            text: qsTr("Question:")
                            color: MMPTheme.textColor
                        }
                        TextField {
                            id: questionTextField
                            objectName: "questionField"
                            maximumLength: window.form.maxQuestion
                            Layout.fillWidth: true
                        }
                        Text {
                            id: discussionURLLabel
                            text: qsTr("Discussion URL:")
                            color: MMPTheme.textColor
                        }
                        TextField {
                            id: discussionURLTextField
                            objectName: "urlField"
                            maximumLength: window.form.maxUrl
                            placeholderText: qsTranslate("PollWizardDetailsPage", "A link to the main discussion thread on GitHub or Reddit.")
                            Layout.fillWidth: true
                            KeyNavigation.tab: weightTypeComboBox
                        }
                        Text {
                            id: weightTypeLabel
                            text: qsTr("Weight Type:")
                            color: MMPTheme.textColor
                        }
                        ComboBox {
                            id: weightTypeComboBox
                            objectName: "weightTypeList"
                            currentIndex: pollType.weightLocked ? 1 : 0
                            enabled: !pollType.weightLocked
                            model: [qsTr("Balance"), qsTr("Magnitude + Balance")]
                            KeyNavigation.tab: responseTypeComboBox
                        }
                        Text {
                            id: responseTypeLabel
                            text: qsTr("Response Type:")
                            color: MMPTheme.textColor
                        }
                        ComboBox {
                            id: responseTypeComboBox
                            objectName: "responseTypeList"
                            // A locked one is Yes/No/Abstain, the first.
                            currentIndex: 0
                            enabled: !pollType.responseLocked
                            model: [qsTr("Yes/No/Abstain"), qsTr("Single Choice"), qsTr("Multiple Choice")]
                            KeyNavigation.tab: {
                                if (currentIndex === 0 || !choicesListView || choicesListView.count === 0) return backButton
                                return choicesListView.itemAtIndex(0).textEdit
                            }
                        }
                        Text {
                            id: choicesLabel
                            Layout.alignment: Qt.AlignTop
                            text: qsTr("Choices:")
                            color: MMPTheme.textColor
                            visible: ownChoices
                        }
                        Rectangle {
                            id: choicesListRect
                            Layout.fillWidth: true
                            implicitHeight: Math.max(26+30*choicesListView.count, 26+3*30)
                            color: MMPTheme.themeSelect(MMPTheme.cWhite, "#17222c")
                            border.color: MMPTheme.lightBorderColor
                            radius: 4
                            visible: ownChoices
                            ListView {
                                id: choicesListView
                                objectName: "choicesList"
                                clip: true
                                currentIndex: 0
                                interactive: false
                                onCurrentItemChanged: if (currentItem) currentItem.textEdit.forceActiveFocus()
                                anchors {
                                    top: parent.top
                                    left: parent.left
                                    right: parent.right
                                    bottom: tableFooterRect.top
                                    leftMargin: 1
                                    rightMargin: 1
                                    topMargin: 1
                                }
                                model: ListModel{
                                    id: choicesListModel
                                    ListElement{choiceText: ""}
                                    ListElement{choiceText: ""}
                                }
                                delegate: MouseArea {
                                    width: choicesListView.width
                                    height: 30
                                    onClicked: choicesListView.currentIndex=index
                                    property Item textEdit: choiceTextEdit
                                    Rectangle {
                                        anchors.fill: parent
                                        color: choicesListView.currentIndex===index ? MMPTheme.themeSelect(MMPTheme.cFrostWhite, "#212c3b") : "transparent"
                                        radius: 4
                                        RowLayout {
                                            spacing: 10
                                            anchors {
                                                fill: parent
                                                leftMargin: 10
                                                rightMargin: 10
                                            }
                                            Text {
                                                id: choiceNumberLabel
                                                height: parent.height
                                                Layout.preferredWidth: 10
                                                Layout.alignment: Qt.AlignVCenter
                                                text: (index + 1) + "."
                                                color: MMPTheme.textColor
                                                horizontalAlignment: Text.AlignHCenter
                                                verticalAlignment: Text.AlignVCenter
                                            }
                                            TextField {
                                                id: choiceTextEdit
                                                objectName: "choiceField"
                                                text: model.choiceText
                                                maximumLength: window.form.maxChoice
                                                Layout.preferredHeight: parent.height - 5
                                                Layout.fillWidth: true
                                                Layout.alignment: Qt.AlignVCenter
                                                placeholderText: qsTr("Poll Answer")
                                                color: MMPTheme.textColor
                                                verticalAlignment: Text.AlignVCenter
                                                selectByMouse: true
                                                onFocusChanged: if (focus) choicesListView.currentIndex = index
                                                // Looked up at the press: the next row may be made later.
                                                Keys.onTabPressed: {
                                                    var next = choicesListView.itemAtIndex(index + 1)
                                                    if (next) next.textEdit.forceActiveFocus()
                                                    else backButton.forceActiveFocus()
                                                }
                                                onTextChanged: {
                                                    if (text === model.choiceText) return
                                                    choicesListModel.setProperty(index, "choiceText", text)
                                                    detailBackground.readChoices()
                                                }
                                            }
                                        }
                                    }
                                }
                            }

                            TableFooter {
                                id: tableFooterRect
                                borderColor: MMPTheme.lightBorderColor
                                RowLayout {
                                    id: buttonRow
                                    height: parent.height
                                    spacing: 0
                                    Button {
                                        id: addChoiceButton
                                        objectName: "addChoiceButton"
                                        Layout.fillHeight: true
                                        implicitWidth: 30
                                        icon.source: MMPTheme.themeSelect("/icons/buttons/ic_btn_add_light.svg","/icons/buttons/ic_btn_add_dark.svg")
                                        background: Item{}
                                        enabled: choicesListModel.count < window.form.maxChoices
                                        onClicked: {
                                            choicesListModel.append({choiceText: ""})
                                            detailBackground.readChoices()
                                        }
                                    }
                                    Rectangle {
                                        id: buttonSeparator
                                        color: MMPTheme.lightBorderColor
                                        width: 1
                                        Layout.fillHeight: true
                                    }
                                    Button {
                                        id: removeChoiceButton
                                        objectName: "removeChoiceButton"
                                        Layout.fillHeight: true
                                        implicitWidth: 30
                                        icon.source: MMPTheme.themeSelect("/icons/buttons/ic_btn_remove_light.svg","/icons/buttons/ic_btn_remove_dark.svg")
                                        background: Item{}
                                        onClicked: {
                                            choicesListModel.remove(choicesListView.currentIndex)
                                            detailBackground.readChoices()
                                        }
                                        enabled: choicesListModel.count > 0 && choicesListView.currentIndex >= 0
                                    }
                                    Rectangle {
                                        id: buttonSeparator2
                                        color: MMPTheme.lightBorderColor
                                        width: 1
                                        Layout.fillHeight: true
                                    }
                                }
                            }
                        }
                        Text {
                            Layout.alignment: Qt.AlignTop
                            text: qsTranslate("PollWizardDetailsPage", "Additional Fields:")
                            color: MMPTheme.textColor
                            visible: pollFields.length > 0
                        }
                        Text {
                            objectName: "additionalFields"
                            Layout.fillWidth: true
                            text: pollFields.map(function (field) { return field.name + ": " + field.value }).join("\n")
                            textFormat: Text.PlainText
                            color: MMPTheme.textColor
                            wrapMode: Text.Wrap
                            visible: pollFields.length > 0
                        }
                    }
                }
            }
            Button {
                id: createPollButton
                objectName: "createPollButton"
                text: qsTr("Create Poll")
                enabled: window.ready && window.requestId === 0 && detailBackground.complete
                onClicked: detailBackground.submit()
                icon.source: MMPTheme.themeSelect("/icons/buttons/ic_btn_create_light.svg", "/icons/buttons/ic_btn_create_dark.svg")
                KeyNavigation.tab: durationSpinbox
                anchors {
                    bottom: parent.bottom
                    right: parent.right
                    margins: 10
                }
            }
            Button {
                id: backButton
                objectName: "backButton"
                enabled: window.requestId === 0
                text: qsTr("Back")
                onClicked: goBack()
                Keys.onReturnPressed: goBack()
                Keys.onEnterPressed: goBack()
                function goBack() {
                    window.failureText = ""
                    stackView.pop()
                }
                icon.source: MMPTheme.themeSelect("/icons/generic/ic_chevron_left_light.svg", "/icons/generic/ic_chevron_left_dark.svg")
                KeyNavigation.tab: createPollButton
                anchors {
                    bottom: parent.bottom
                    right: createPollButton.left
                    margins: 10
                }
            }
        }
    }

    Component {
        id: projectSelectionView
        Rectangle {
            id: projectBackground
            objectName: "projectPage"
            color: MMPTheme.backgroundColor
            property var pollType: ({})
            // What the poll proposes, once the choice is complete, or null.
            readonly property var proposal: {
                if (addProjectRadioButton.checked) {
                    if (!requirementConfirmationCheckbox.checked || projectNameTextField.text.trim() === ""
                            || projectUrlTextField.text.trim() === "") return null
                    return { action: "Add", name: projectNameTextField.text, url: projectUrlTextField.text }
                }
                if (removeProjectRadioButton.checked && currentProjectsListView.currentIndex >= 0) {
                    var project = window.form.projects[currentProjectsListView.currentIndex]
                    return { action: "Remove", name: project.name, url: project.url }
                }
                return null
            }
            property Item defaultFocusItem: addProjectRadioButton

            Rectangle {
                id: projectBody
                color: MMPTheme.bodyColor
                radius: 4
                clip: true
                anchors {
                    top: parent.top
                    bottom: nextButton.top
                    left: parent.left
                    right: parent.right
                    margins: 10
                }
                ScrollView {
                    id: contentScrollView
                    anchors.fill: parent
                    clip: true
                    contentWidth: availableWidth
                    contentHeight: contentColumn.implicitHeight + 40
                    ColumnLayout {
                        id: contentColumn
                        spacing: 20
                        anchors {
                            top: parent.top
                            topMargin: 20
                            left: parent.left
                            right: parent.right
                            leftMargin: 30
                            rightMargin: 30
                        }
                        Text {
                            id: createPollTitleLabel
                            text: qsTr("Project Listing Proposal")
                            color: MMPTheme.textColor
                            font.weight: Font.DemiBold
                            font.pixelSize: 15
                            clip: true
                        }
                        Rectangle {
                            id: separator
                            height: 1
                            color: MMPTheme.separatorColor
                            Layout.fillWidth: true
                        }

                        RadioButton {
                            id: addProjectRadioButton
                            objectName: "addProjectButton"
                            text: qsTr("Add an unlisted project")
                            KeyNavigation.tab: removeProjectRadioButton
                            Keys.onReturnPressed: checked = true
                            Keys.onEnterPressed: checked = true
                            focus: true
                        }
                        RadioButton {
                            id: removeProjectRadioButton
                            objectName: "removeProjectButton"
                            text: qsTr("Remove a listed project")
                            KeyNavigation.tab: projectNameTextField
                            Keys.onReturnPressed: checked = true
                            Keys.onEnterPressed: checked = true
                        }
                        Rectangle {
                            //                        id: separator
                            height: 1
                            color: MMPTheme.separatorColor
                            Layout.fillWidth: true
                        }
                        ColumnLayout {
                            id: addProjectColumnLayout
                            visible: addProjectRadioButton.checked
                            Layout.fillWidth: true
                            Layout.preferredHeight: visible ? implicitHeight : 0    //Fixes a binding loop error
                            spacing: 20
                            Text {
                                id: proposalInfoText
                                color: MMPTheme.textColor
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                                text: qsTr("Proposals must follow community guidelines for validation. Please review the wiki and verify that the prerequisites have been fulfilled:")
                            }
                            ClickableLink {
                                id: whitelistGuidelinesLink
                                urlString: "https://gridcoin.us/wiki/whitelist-process"
                                displayString: "gridcoin.us/wiki/whitelist-process"
                            }
                            Rectangle {
                                //id: separator
                                height: 1
                                color: MMPTheme.separatorColor
                                Layout.fillWidth: true
                            }
                            RowLayout {
                                id: projectNameRow
                                spacing: 20
                                implicitHeight: projectNameTextField.implicitHeight
                                Text {
                                    id: projectNameLabel
                                    color: MMPTheme.textColor
                                    text: qsTr("Project Name:")
                                }
                                TextField {
                                    id: projectNameTextField
                                    objectName: "projectNameField"
                                    maximumLength: window.form.maxProjectName
                                    KeyNavigation.tab: projectUrlTextField
                                }
                            }
                            RowLayout {
                                spacing: 20
                                implicitHeight: projectUrlTextField.implicitHeight
                                Text {
                                    color: MMPTheme.textColor
                                    text: qsTranslate("PollWizardProjectPage", "Project URL")
                                }
                                TextField {
                                    id: projectUrlTextField
                                    objectName: "projectUrlField"
                                    maximumLength: window.form.maxProjectUrl
                                    Layout.fillWidth: true
                                    KeyNavigation.tab: requirementConfirmationCheckbox
                                }
                            }
                            CheckBox {
                                id: requirementConfirmationCheckbox
                                objectName: "criteriaCheckBox"
                                text: qsTr("This project satisfies the Gridcoin listing criteria")
                                KeyNavigation.tab: backButton
                                Keys.onEnterPressed: toggle()
                                Keys.onReturnPressed: toggle()
                            }
                        }
                        ColumnLayout {
                            id: removeProjectColumnLayout
                            visible: removeProjectRadioButton.checked
                            Layout.preferredHeight: visible ? implicitHeight : 0    //Fixes a binding loop error
                            Layout.fillWidth: true
                            spacing: 20
                            Text {
                                id: chooseProjectLabel
                                text: qsTr("Choose a project to delist:")
                                color: MMPTheme.textColor
                            }
                            Rectangle {
                                Layout.fillWidth: true
                                Layout.preferredHeight: currentProjectsListView.implicitHeight + 2
                                Layout.minimumHeight: currentProjectsListView.implicitHeight + 2
                                Layout.maximumHeight: currentProjectsListView.implicitHeight + 2
                                border.color: MMPTheme.lightBorderColor
                                color: "transparent"
                                radius: 4
                                ListView {
                                    id: currentProjectsListView
                                    objectName: "projectsList"
                                    x:1
                                    y:1
                                    width: parent.width-2
                                    implicitHeight: count*25
                                    interactive: false
                                    currentIndex: -1
                                    model: window.form.projects
                                    delegate: MouseArea {
                                        width: parent ? parent.width : 0
                                        height: 25
                                        onClicked: currentProjectsListView.currentIndex=index
                                        Rectangle {
                                            anchors.fill: parent
                                            color: currentProjectsListView.currentIndex===index ? MMPTheme.themeSelect(MMPTheme.cFrostWhite, "#212c3b") : "transparent"
                                            radius: 4
                                            Text {
                                                id: projectNameDataLabel
                                                objectName: "projectName"
                                                text: modelData.name
                                                textFormat: Text.PlainText
                                                color: MMPTheme.textColor
                                                verticalAlignment: Text.AlignVCenter
                                                anchors {
                                                    fill: parent
                                                    leftMargin: 20
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            Button {
                id: nextButton
                objectName: "nextButton"
                text: qsTr("Next")
                icon.source: MMPTheme.themeSelect("/icons/generic/ic_chevron_right_light.svg", "/icons/generic/ic_chevron_right_dark.svg")
                KeyNavigation.tab: addProjectRadioButton
                onClicked: activate()
                Keys.onEnterPressed: activate()
                Keys.onReturnPressed: activate()
                enabled: window.ready && projectBackground.proposal !== null

                function activate() {
                    if (!enabled) return
                    var pollType = projectBackground.pollType
                    var proposal = projectBackground.proposal
                    // As the Widgets wizard builds it.
                    var title = "[" + pollType.name + "] " + proposal.action + " " + proposal.name
                    var fields = !window.form.extraFields ? [] : [
                        { name: "project_name", value: proposal.name },
                        { name: "project_url", value: proposal.url }
                    ]
                    stackView.push(pollCreationDetailView, {pollType: pollType, pollTitle: title, pollFields: fields})
                }
                anchors {
                    bottom: parent.bottom
                    right: parent.right
                    margins: 10
                }
            }
            Button {
                id: backButton
                text: qsTr("Back")
                onClicked: stackView.pop()
                Keys.onReturnPressed: stackView.pop()
                Keys.onEnterPressed: stackView.pop()
                icon.source: MMPTheme.themeSelect("/icons/generic/ic_chevron_left_light.svg", "/icons/generic/ic_chevron_left_dark.svg")
                KeyNavigation.tab: nextButton
                anchors {
                    bottom: parent.bottom
                    right: nextButton.left
                    margins: 10
                }
            }
        }
    }

    Component {
        id: pollSummaryView
        Rectangle {
            objectName: "summaryPage"
            color: MMPTheme.backgroundColor
            property string pollTitle
            property string pollId

            Rectangle {
                color: MMPTheme.bodyColor
                radius: 4
                anchors {
                    fill: parent
                    margins: 10
                }
                Column {
                    spacing: 10
                    anchors {
                        top: parent.top
                        left: parent.left
                        right: parent.right
                        margins: 20
                    }
                    Text {
                        text: qsTranslate("PollWizardSummaryPage", "Poll Created")
                        color: MMPTheme.textColor
                        font.weight: Font.DemiBold
                        font.pixelSize: 15
                    }
                    Text {
                        objectName: "createdPollTitle"
                        width: parent.width
                        text: pollTitle
                        textFormat: Text.PlainText
                        color: MMPTheme.textColor
                        wrapMode: Text.Wrap
                    }
                    Text {
                        width: parent.width
                        text: qsTranslate("PollWizardSummaryPage", "The poll will activate with the next block.")
                        color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
                        wrapMode: Text.Wrap
                    }
                    Text {
                        objectName: "createdPollId"
                        width: parent.width
                        text: pollId
                        textFormat: Text.PlainText
                        color: MMPTheme.translucent(MMPTheme.textColor, 0.7)
                        wrapMode: Text.Wrap
                    }
                    Button {
                        objectName: "copyPollIdButton"
                        text: qsTranslate("PollWizardSummaryPage", "Copy ID")
                        onClicked: Clipboard.setText(pollId)
                    }
                }
            }
        }
    }
}
