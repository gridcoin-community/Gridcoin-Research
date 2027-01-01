import QtQuick
import QtQuick.Controls
import MMPTheme 1.0
import Gridcoin.Qml

Dialog {
    id: unlockDialog
    objectName: "unlockDialog"
    title: qsTranslate("AskPassphraseDialog", "Unlock wallet")
    modal: true
    // While an answer runs, Escape cancels it (see cancel()) and the dialog
    // stays open until the answer has ended.
    closePolicy: unlockDialog.answering ? Popup.NoAutoClose : Popup.CloseOnEscape
    width: 440
    anchors.centerIn: parent

    // Whether this dialog answers the request `id`. Several windows can have
    // a dialog, and one request must open only one of them.
    property var accepts: function (id) { return true }
    // The wallet-operation request this dialog answers; 0 while none is open.
    property double requestId: 0
    // The request's text, and the failure text of the last answer.
    property string requestText: ""
    property string failureText: ""
    // An answer is running: OK waits for its result.
    property bool answering: false
    // The running answer was cancelled, and has not ended yet.
    property bool cancelling: false
    // The request was accepted or finished, so closing does not cancel it.
    property bool settled: false

    // The OK and Cancel labels reuse OptionsDialog's "&OK" and "&Cancel", as
    // WalletPromptDialog's do, and lose their mnemonic marker the same way.
    function mnemonicFree(s) {
        return s.replace(/\s*\(&([^&])\)/g, "").replace(/&(&?)/g, "$1")
    }

    // Sends the passphrase and empties the field at once: no passphrase is
    // kept in QML.
    function submit() {
        if (unlockDialog.answering || unlockDialog.requestId === 0) return
        if (WalletOps.answerUnlock(unlockDialog.requestId, passwordField.text)) unlockDialog.answering = true
        passwordField.text = ""
        // OK is disabled now, and Escape must still reach the dialog.
        passwordField.forceActiveFocus()
    }

    // Cancel and Escape. A running answer is asked to stop, which can take as
    // long as the wallet makes a wrong passphrase wait: the dialog says so, and
    // finished() closes it.
    function cancel() {
        if (!unlockDialog.answering) {
            unlockDialog.close()
            return
        }
        if (unlockDialog.cancelling) return
        unlockDialog.cancelling = true
        if (!WalletOps.cancelUnlock(unlockDialog.requestId)) unlockDialog.close()
    }

    Connections {
        target: WalletOps
        function onUnlockRequested(id, title, text) {
            if (!unlockDialog.accepts(id)) return
            unlockDialog.requestId = id
            unlockDialog.title = title
            unlockDialog.requestText = text
            unlockDialog.failureText = ""
            unlockDialog.answering = false
            unlockDialog.cancelling = false
            unlockDialog.settled = false
            unlockDialog.open()
        }
        function onUnlockFailed(id, reason, text) {
            if (id !== unlockDialog.requestId) return
            passwordField.text = ""
            unlockDialog.failureText = text
            unlockDialog.answering = false
        }
        function onUnlockAccepted(id) {
            if (id !== unlockDialog.requestId) return
            unlockDialog.settled = true
            unlockDialog.close()
        }
        function onFinished(id, result) {
            if (id !== unlockDialog.requestId) return
            unlockDialog.settled = true
            unlockDialog.close()
        }
    }

    onOpened: {
        passwordField.forceActiveFocus()
    }
    // Every close that does not settle the request cancels it: Cancel and
    // Escape with no answer running, and a closed window.
    onClosed: {
        var id = unlockDialog.requestId
        var cancel = !unlockDialog.settled && id !== 0
        passwordField.text = ""
        unlockDialog.requestId = 0
        unlockDialog.answering = false
        unlockDialog.cancelling = false
        unlockDialog.settled = false
        if (cancel) WalletOps.cancelUnlock(id)
    }

    background: Rectangle {
        id: background
        anchors.fill: parent
        color: MMPTheme.headerColor
        radius: 4
        border {
            color: MMPTheme.borderColor
            width: 1
        }
    }

    header: Label {
        text: unlockDialog.title
        font.bold: true
        padding: 15
        height: 40
        color: MMPTheme.textColor
        background: Rectangle {
            color: MMPTheme.ternaryBodyColor
            anchors.fill: parent
            radius: 4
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

    contentItem: Column {
        spacing: 10
        padding: 10
        Keys.onEscapePressed: unlockDialog.cancel()

        Text {
            id: requestLabel
            objectName: "unlockText"
            width: parent.width - 20
            text: unlockDialog.requestText
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: MMPTheme.textColor
        }

        Row {
            spacing: 20

            Text {
                id: passphraseLabel
                objectName: "unlockPassphraseLabel"
                text: qsTranslate("AskPassphraseDialog", "Enter passphrase")
                color: MMPTheme.textColor
                anchors.verticalCenter: parent.verticalCenter
            }

            TextField {
                id: passwordField
                objectName: "unlockPassphrase"
                echoMode: TextInput.Password
                width: 240
                Keys.onReturnPressed: unlockDialog.submit()
                Keys.onEnterPressed: unlockDialog.submit()
            }
        }

        Text {
            id: failureLabel
            objectName: "unlockFailure"
            width: parent.width - 20
            visible: text !== ""
            text: unlockDialog.failureText
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: MMPTheme.cCarminePink
        }

        Text {
            objectName: "unlockStatus"
            width: parent.width - 20
            visible: unlockDialog.answering
            text: unlockDialog.cancelling ? qsTranslate("AskPassphraseDialog", "Cancelling...") : qsTranslate("AskPassphraseDialog", "Checking the passphrase...")
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: MMPTheme.textColor
        }
    }

    // The buttons carry no button role, so the box neither accepts nor rejects
    // the dialog: OK keeps it open until the answer's result, and Cancel until
    // a running answer has ended.
    footer: DialogButtonBox {
        Keys.onEscapePressed: unlockDialog.cancel()
        Button {
            objectName: "unlockOk"
            text: unlockDialog.mnemonicFree(qsTranslate("OptionsDialog", "&OK"))
            enabled: !unlockDialog.answering
            onClicked: unlockDialog.submit()
        }
        Button {
            objectName: "unlockCancel"
            text: unlockDialog.mnemonicFree(qsTranslate("OptionsDialog", "&Cancel"))
            enabled: !unlockDialog.cancelling
            onClicked: unlockDialog.cancel()
        }

        background: Rectangle {
            anchors.fill: parent
            color: MMPTheme.ternaryBodyColor
            radius: 4
            anchors.margins: 1
        }
    }
}
