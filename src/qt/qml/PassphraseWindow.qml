/*
    The wallet's passphrase window: encrypting the wallet, changing its
    passphrase or unlocking it for staking, and, for an encryption, the
    confirmation that follows. SecurityHost.qml creates one instance for
    each Security.passphraseRequested, shows it, and hides and destroys it
    when that request finishes. While an answer's call runs the window says
    so and stays: Cancel asks the call to stop, "Quit Gridcoin" quits, and a
    quit that waits for a passphrase change is shown with a way out. No
    passphrase is kept in QML: an answer takes the fields' text straight to
    Security, and the fields are cleared in the same function.
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Window
import MMPTheme 1.0
import Gridcoin.Qml

Window {
    id: passphraseWindow
    objectName: "passphraseWindow"

    // The request this window answers and what it is for; SecurityHost sets
    // both before it shows the window.
    property var requestId: 0
    property int op: Security.Encrypt
    // The encryption's confirmation is shown instead of the fields.
    property bool confirming: false
    // The last answer's failure (a Security.Failure), or -1.
    property int failureReason: -1

    flags: Qt.Dialog | Qt.CustomizeWindowHint | Qt.WindowTitleHint | Qt.WindowCloseButtonHint
    modality: Qt.ApplicationModal
    title: passphraseWindow.confirming ? qsTranslate("AskPassphraseDialog", "Confirm wallet encryption") : passphraseWindow.promptTitle(passphraseWindow.op)
    width: 460
    height: content.implicitHeight
    minimumWidth: 400
    minimumHeight: content.implicitHeight
    color: MMPTheme.headerColor

    // Readies the window for the request `id`; SecurityHost then shows it and
    // calls focusFirstField().
    function prepare(id, operation) {
        passphraseWindow.requestId = id
        passphraseWindow.op = operation
        passphraseWindow.confirming = false
        passphraseWindow.failureReason = -1
        // Ticked whenever the prompt opens, as the Widgets unlock dialog does.
        stakingBox.checked = true
        clearFields()
    }

    // Shows the encryption's confirmation, with Cancel focused.
    function showConfirmation() {
        passphraseWindow.confirming = true
        confirmCancelButton.forceActiveFocus()
    }

    function clearFields() {
        oldField.text = ""
        newField.text = ""
        repeatField.text = ""
    }

    function focusFirstField() {
        if (passphraseWindow.op === Security.Encrypt) {
            newField.forceActiveFocus()
        } else {
            oldField.forceActiveFocus()
        }
    }

    // Sends the fields' text and empties the fields before it returns.
    function submit() {
        if (Security.inFlight || passphraseWindow.confirming) return
        passphraseWindow.failureReason = -1
        if (passphraseWindow.op === Security.Encrypt) {
            Security.answerEncrypt(passphraseWindow.requestId, newField.text, repeatField.text)
        } else if (passphraseWindow.op === Security.ChangePassphrase) {
            Security.answerChangePassphrase(passphraseWindow.requestId, oldField.text, newField.text, repeatField.text)
        } else {
            Security.answerUnlock(passphraseWindow.requestId, oldField.text, stakingBox.checked)
        }
        clearFields()
    }

    // Cancel. A running call is asked to stop, which can take as long as the
    // wallet makes a wrong passphrase wait: the window says so, and closes when
    // the call has returned. After an unlock that throws it stays until the
    // application goes.
    function cancel() {
        if (Security.inFlight) {
            Security.cancel(passphraseWindow.requestId)
        } else {
            passphraseWindow.close()
        }
    }

    // Cancel reuses OptionsDialog's "&Cancel" without its mnemonic marker, as
    // WalletPromptDialog.qml does.
    function mnemonicFree(s) {
        return s.replace(/\s*\(&([^&])\)/g, "").replace(/&(&?)/g, "$1")
    }

    // AskPassphraseDialog's window titles and texts, in its context.
    function promptTitle(operation) {
        if (operation === Security.Encrypt) return qsTranslate("AskPassphraseDialog", "Encrypt wallet")
        if (operation === Security.ChangePassphrase) return qsTranslate("AskPassphraseDialog", "Change passphrase")
        return qsTranslate("AskPassphraseDialog", "Unlock wallet")
    }

    function promptText(operation) {
        if (operation === Security.Encrypt) return qsTranslate("AskPassphraseDialog", "Enter the new passphrase to the wallet.<br/>Please use a passphrase of <b>ten or more random characters</b>, or <b>eight or more words</b>.")
        if (operation === Security.ChangePassphrase) return qsTranslate("AskPassphraseDialog", "Enter the old and new passphrase to the wallet.")
        return qsTranslate("AskPassphraseDialog", "Enter your wallet passphrase to unlock the wallet. It stays unlocked until you lock it again.")
    }

    function statusMessage() {
        if (Security.cancelling) return qsTranslate("AskPassphraseDialog", "Cancelling...")
        if (passphraseWindow.op === Security.ChangePassphrase) return qsTranslate("AskPassphraseDialog", "Changing the passphrase...")
        return qsTranslate("AskPassphraseDialog", "Checking the passphrase...")
    }

    // AskPassphraseDialog's failure texts, in its context.
    function failureMessage(reason) {
        switch (reason) {
        case Security.Empty:
            return qsTr("Enter a passphrase.")
        case Security.Mismatch:
            return qsTranslate("AskPassphraseDialog", "The supplied passphrases do not match.")
        case Security.WrongPassphrase:
            return qsTranslate("AskPassphraseDialog", "The passphrase entered for the wallet decryption was incorrect.")
        case Security.WrongPassphraseNul:
            if (passphraseWindow.op === Security.ChangePassphrase) {
                return qsTranslate("AskPassphraseDialog", "The old passphrase entered for the wallet decryption is incorrect. It contains a null character (ie - a zero byte). If the passphrase was set with a version of this software prior to 5.4.6, please try again with only the characters up to — but not including — the first null character.")
            }
            return qsTranslate("AskPassphraseDialog", "The passphrase entered for the wallet decryption is incorrect. It contains a null character (ie - a zero byte). If the passphrase was set with a version of this software prior to 5.4.6, please try again with only the characters up to — but not including — the first null character. If this is successful, please set a new passphrase to avoid this issue in the future.")
        }
        return ""
    }

    // The fields are cleared on every result of this window's own request; a
    // result for another id leaves them as they were typed.
    Connections {
        target: Security
        function onPassphraseFailed(id, reason) {
            if (id !== passphraseWindow.requestId) return
            passphraseWindow.failureReason = reason
            clearFields()
        }
        function onFinished(id, result, message) {
            if (id !== passphraseWindow.requestId) return
            clearFields()
        }
    }

    // The user's close cancels. While the answer's call runs the window then
    // stays until the result, and once the wallet was encrypted a close is
    // refused until the notice opens. After a quit was made every close is
    // accepted.
    onClosing: (close) => {
        if (!Shell.quitRequested && (Security.inFlight || Security.encrypting)) {
            close.accepted = false
            if (Security.inFlight && !Security.quitHeld) Security.cancel(passphraseWindow.requestId)
            return
        }
        clearFields()
        Security.cancel(passphraseWindow.requestId)
    }

    // Escape does what Cancel does, and nothing while a quit waits for a
    // passphrase change: the window then only offers "Close now".
    Shortcut {
        sequences: [StandardKey.Cancel]
        enabled: !Security.quitHeld
        onActivated: passphraseWindow.cancel()
    }

    Rectangle {
        id: background
        anchors.fill: parent
        color: MMPTheme.headerColor
        border {
            color: MMPTheme.borderColor
            width: 1
        }
    }

    Column {
        id: content
        width: parent.width

        Label {
            id: header
            width: parent.width
            text: passphraseWindow.title
            textFormat: Text.PlainText
            font.bold: true
            padding: 15
            height: 40
            elide: Text.ElideRight
            color: MMPTheme.textColor
            background: Rectangle {
                color: MMPTheme.ternaryBodyColor
                anchors.fill: parent
                anchors.margins: 1
            }
            Rectangle {
                anchors {
                    left: parent.left
                    right: parent.right
                    bottom: parent.bottom
                }
                height: 1
                color: MMPTheme.borderColor
            }
        }

        // The tree has one logo, the white one, so the band behind it is
        // what the theme picks.
        Rectangle {
            id: logoBand
            width: parent.width
            height: 60
            color: MMPTheme.themeSelect(MMPTheme.cViolentViolet, MMPTheme.cSpaceBlack)
            Image {
                source: "qrc:/icons/logos/ic_logo_app_gradient_white.svg"
                anchors.centerIn: parent
                width: parent.width - 40
                height: parent.height - 20
                sourceSize: Qt.size(width, height)
                fillMode: Image.PreserveAspectFit
            }
        }

        // The passphrase fields.
        Column {
            id: formPage
            objectName: "formPage"
            visible: !passphraseWindow.confirming && !Security.quitHeld
            width: parent.width
            padding: 15
            spacing: 10

            Text {
                width: parent.width - 30
                text: passphraseWindow.promptText(passphraseWindow.op)
                textFormat: Text.StyledText
                wrapMode: Text.Wrap
                color: MMPTheme.textColor
            }

            Column {
                visible: passphraseWindow.op !== Security.Encrypt
                width: parent.width - 30
                spacing: 4
                Text {
                    text: qsTranslate("AskPassphraseDialog", "Enter passphrase")
                    color: MMPTheme.textColor
                }
                TextField {
                    id: oldField
                    objectName: "oldField"
                    width: parent.width
                    echoMode: TextInput.Password
                    maximumLength: 1024
                    inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText | Qt.ImhNoAutoUppercase
                    enabled: !Security.inFlight
                    Keys.onReturnPressed: passphraseWindow.submit()
                    Keys.onEnterPressed: passphraseWindow.submit()
                }
            }

            Column {
                visible: passphraseWindow.op !== Security.UnlockStaking
                width: parent.width - 30
                spacing: 4
                Text {
                    text: qsTranslate("AskPassphraseDialog", "New passphrase")
                    color: MMPTheme.textColor
                }
                TextField {
                    id: newField
                    objectName: "newField"
                    width: parent.width
                    echoMode: TextInput.Password
                    maximumLength: 1024
                    inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText | Qt.ImhNoAutoUppercase
                    enabled: !Security.inFlight
                    Keys.onReturnPressed: passphraseWindow.submit()
                    Keys.onEnterPressed: passphraseWindow.submit()
                }
                Text {
                    text: qsTranslate("AskPassphraseDialog", "Repeat new passphrase")
                    color: MMPTheme.textColor
                }
                TextField {
                    id: repeatField
                    objectName: "repeatField"
                    width: parent.width
                    echoMode: TextInput.Password
                    maximumLength: 1024
                    inputMethodHints: Qt.ImhSensitiveData | Qt.ImhNoPredictiveText | Qt.ImhNoAutoUppercase
                    enabled: !Security.inFlight
                    Keys.onReturnPressed: passphraseWindow.submit()
                    Keys.onEnterPressed: passphraseWindow.submit()
                }
            }

            CheckBox {
                id: stakingBox
                objectName: "stakingBox"
                visible: passphraseWindow.op === Security.UnlockStaking
                checked: true
                enabled: !Security.inFlight
                text: qsTranslate("AskPassphraseDialog", "For staking only")
            }

            Text {
                id: capsLockText
                objectName: "capsLockText"
                width: parent.width - 30
                visible: Security.capsLockOn
                text: qsTranslate("AskPassphraseDialog", "Warning: The Caps Lock key is on!")
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: MMPTheme.cCarminePink
            }

            Text {
                id: failureText
                objectName: "failureText"
                width: parent.width - 30
                visible: text !== ""
                text: passphraseWindow.failureMessage(passphraseWindow.failureReason)
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: MMPTheme.cCarminePink
            }

            Text {
                id: statusText
                objectName: "statusText"
                width: parent.width - 30
                visible: Security.inFlight
                text: passphraseWindow.statusMessage()
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: MMPTheme.textColor
            }

            Row {
                spacing: 10
                anchors.right: parent.right
                anchors.rightMargin: 15

                BusyIndicator {
                    id: busyIndicator
                    objectName: "busyIndicator"
                    running: Security.inFlight
                    width: 32
                    height: 32
                }
                // The window is application-modal, so the main window's close
                // is out of reach while a call runs.
                Button {
                    id: quitButton
                    objectName: "quitButton"
                    text: qsTr("Quit Gridcoin")
                    visible: Security.inFlight
                    onClicked: Shell.requestQuit()
                }
                Button {
                    id: okButton
                    objectName: "okButton"
                    text: passphraseWindow.op === Security.Encrypt ? qsTr("Encrypt")
                          : passphraseWindow.op === Security.ChangePassphrase ? qsTr("Save")
                          : qsTr("Unlock")
                    enabled: !Security.inFlight
                             && (passphraseWindow.op === Security.Encrypt ? newField.text !== "" && repeatField.text !== ""
                                 : passphraseWindow.op === Security.ChangePassphrase ? oldField.text !== "" && newField.text !== "" && repeatField.text !== ""
                                 : oldField.text !== "")
                    onClicked: passphraseWindow.submit()
                }
                Button {
                    id: cancelButton
                    objectName: "cancelButton"
                    text: passphraseWindow.mnemonicFree(qsTranslate("OptionsDialog", "&Cancel"))
                    enabled: !Security.cancelling
                    onClicked: passphraseWindow.cancel()
                }
            }
        }

        // The user asked to quit while a passphrase change runs: the quit
        // waits for the result, unless the user would rather not.
        Column {
            id: heldPage
            objectName: "heldPage"
            visible: Security.quitHeld
            width: parent.width
            padding: 15
            spacing: 15

            Text {
                objectName: "heldText"
                width: parent.width - 30
                text: qsTr("Gridcoin closes when the core has answered. The passphrase may already be changed.")
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: MMPTheme.textColor
            }

            Button {
                id: closeNowButton
                objectName: "closeNowButton"
                anchors.right: parent.right
                anchors.rightMargin: 15
                text: qsTr("Close now")
                // Not Shell.requestQuit(), which would be held again.
                onClicked: Security.quitNow()
            }
        }

        // The encryption's confirmation, as AskPassphraseDialog asks it. It
        // stays, disabled, from the encryption until its notice opens.
        Column {
            id: confirmPage
            objectName: "confirmPage"
            visible: passphraseWindow.confirming
            width: parent.width
            padding: 15
            spacing: 15

            Text {
                width: parent.width - 30
                text: qsTranslate("AskPassphraseDialog", "Warning: If you encrypt your wallet and lose your passphrase, you will <b>LOSE ALL OF YOUR COINS</b>!") + "<br><br>" + qsTranslate("AskPassphraseDialog", "Are you sure you wish to encrypt your wallet?")
                textFormat: Text.StyledText
                wrapMode: Text.Wrap
                color: MMPTheme.textColor
            }

            Row {
                spacing: 10
                anchors.right: parent.right
                anchors.rightMargin: 15

                Button {
                    id: confirmYesButton
                    objectName: "confirmYesButton"
                    text: qsTr("Yes")
                    enabled: !Security.encrypting
                    onClicked: {
                        // Call directly, never deferred: a quit already queued would run first; doc/qml-module-api.md § 5.
                        Security.confirmEncrypt(passphraseWindow.requestId, true)
                    }
                }
                Button {
                    id: confirmCancelButton
                    objectName: "confirmCancelButton"
                    text: passphraseWindow.mnemonicFree(qsTranslate("OptionsDialog", "&Cancel"))
                    enabled: !Security.encrypting
                    onClicked: Security.confirmEncrypt(passphraseWindow.requestId, false)
                    Keys.onReturnPressed: Security.confirmEncrypt(passphraseWindow.requestId, false)
                    Keys.onEnterPressed: Security.confirmEncrypt(passphraseWindow.requestId, false)
                }
            }
        }
    }
}
