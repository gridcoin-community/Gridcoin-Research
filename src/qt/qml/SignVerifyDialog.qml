/*
    Signs a message with one of the wallet's addresses, or verifies a signature
    somebody else made: the Widgets dialog's two tabs, with its texts but for the
    tips of the close button and of the button that pastes a signature. The work
    is MessageSigner's. It lives in the main window, beside the unlock dialog,
    which opens above it when a signature needs the passphrase. The fields keep
    their content when it closes.
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MMPTheme 1.0
import Gridcoin.Qml

Dialog {
    id: signVerifyDialog
    objectName: "signVerifyDialog"

    // The tab on show.
    readonly property var currentPane: tabs.currentIndex === 1 ? verifyPane : signPane

    // Opens the Sign tab. An empty address leaves the fields as they are.
    function openSign(address) {
        signVerifyDialog.openTab(0, address)
    }

    // Opens the Verify tab, in the same way.
    function openVerify(address) {
        signVerifyDialog.openTab(1, address)
    }

    // Does nothing while one of the address pickers is open: it is above the
    // fields and has the keyboard. While a request runs, only its result may
    // change what is on show.
    function openTab(index, address) {
        if (signPane.picking || verifyPane.picking) return
        if (!MessageSigner.busy) {
            tabs.currentIndex = index
            if (address !== "") signVerifyDialog.currentPane.fill(address)
        }
        if (signVerifyDialog.visible) {
            signVerifyDialog.currentPane.takeFocus()
        } else {
            signVerifyDialog.open()
        }
    }

    title: qsTranslate("SignVerifyMessageDialog", "Signatures - Sign / Verify a Message")
    modal: true
    focus: true
    // A result always belongs to the text on show, so the dialog stays until it
    // has come. The unlock dialog has a Cancel of its own.
    closePolicy: MessageSigner.busy ? Popup.NoAutoClose : Popup.CloseOnEscape
    padding: 10
    width: 640
    height: parent ? Math.min(implicitHeight, parent.height - 40) : implicitHeight
    anchors.centerIn: parent

    onOpened: signVerifyDialog.currentPane.takeFocus()

    background: Rectangle {
        anchors.fill: parent
        color: MMPTheme.headerColor
        radius: 4
        border {
            color: MMPTheme.borderColor
            width: 1
        }
    }

    header: Label {
        text: signVerifyDialog.title
        textFormat: Text.PlainText
        font.bold: true
        padding: 15
        color: MMPTheme.textColor
        background: Rectangle {
            color: MMPTheme.ternaryBodyColor
            anchors.fill: parent
            radius: 4
            anchors.margins: 1
        }

        TipButton {
            objectName: "signVerifyClose"
            tip: qsTranslate("DiagnosticsDialog", "Close")
            icon.source: MMPTheme.themeSelect("qrc:/icons/generic/ic_close_light.svg","qrc:/icons/generic/ic_close_dark.svg")
            background: Item {}
            enabled: !MessageSigner.busy
            onClicked: signVerifyDialog.close()
            anchors {
                verticalCenter: parent.verticalCenter
                right: parent.right
                rightMargin: 10
            }
        }
    }

    // A button with a tooltip.
    component TipButton: Button {
        id: tipButton
        property string tip: ""
        ToolTip.visible: tipButton.hovered && tipButton.tip !== ""
        ToolTip.delay: 500
        ToolTip.text: tipButton.tip
    }

    component TabHead: AbstractButton {
        id: tabHead
        property bool current: false
        padding: 8
        contentItem: Text {
            text: tabHead.text
            textFormat: Text.PlainText
            font.family: MMPTheme.baseFont.family
            font.pixelSize: MMPTheme.baseFont.pixelSize
            font.weight: tabHead.current ? Font.DemiBold : Font.Medium
            color: MMPTheme.textColor
            opacity: tabHead.current || tabHead.hovered || tabHead.visualFocus ? 1 : 0.6
        }
        background: Item {
            Rectangle {
                visible: tabHead.current
                height: 2
                color: MMPTheme.highlightColor
                anchors {
                    left: parent.left
                    right: parent.right
                    bottom: parent.bottom
                }
            }
        }
    }

    // One tab: the address, the message, the signature and the buttons. On the
    // Sign tab the signature is the result; on the Verify tab it is typed.
    component MessagePane: ColumnLayout {
        id: pane

        property bool verify: false
        readonly property string prefix: pane.verify ? "verify" : "sign"
        readonly property bool picking: addressPicker.visible
        // The request this tab waits for; 0 while there is none.
        property double requestId: 0
        // The last answer, and the field it blames.
        property string statusText: ""
        property bool statusGood: false
        property bool badAddress: false
        property bool badSignature: false
        // The texts as edited() last saw them.
        property string seenAddress: ""
        property string seenMessage: ""
        property string seenSignature: ""

        // The labels are SignVerifyMessageDialog's, with the translations those
        // have. The mnemonic marker is removed, as in WalletPromptDialog.
        function mnemonicFree(s) {
            return s.replace(/\s*\(&([^&])\)/g, "").replace(/&(&?)/g, "$1")
        }

        function takeFocus() {
            if (addressField.text === "") {
                addressField.forceActiveFocus()
            } else {
                messageArea.forceActiveFocus()
            }
        }

        function fill(address) {
            addressField.text = address
            messageArea.forceActiveFocus()
        }

        function pasteAddress() {
            pane.fill(Clipboard.text())
        }

        function pickAddress() {
            addressPicker.open()
        }

        function clearStatus() {
            pane.statusText = ""
            pane.badAddress = false
            pane.badSignature = false
        }

        // A text changed, by the user or by code: the last answer, and the
        // signature made for the old text, no longer belong to it. Where Qt has
        // an input method, the message field also signals a change when it only
        // loses the focus, so the texts are compared.
        function edited() {
            var typedSignature = pane.verify ? signatureField.text : ""
            if (addressField.text === pane.seenAddress && messageArea.text === pane.seenMessage
                && typedSignature === pane.seenSignature) return
            pane.seenAddress = addressField.text
            pane.seenMessage = messageArea.text
            pane.seenSignature = typedSignature
            pane.clearStatus()
            if (!pane.verify) signatureField.text = ""
        }

        function clearAll() {
            addressField.text = ""
            messageArea.text = ""
            signatureField.text = ""
            pane.clearStatus()
            addressField.forceActiveFocus()
        }

        function start() {
            if (MessageSigner.busy) return
            pane.clearStatus()
            if (pane.verify) {
                pane.requestId = MessageSigner.verify(addressField.text, messageArea.text, signatureField.text)
            } else {
                signatureField.text = ""
                pane.requestId = MessageSigner.sign(addressField.text, messageArea.text)
            }
            // The button is disabled now, and the keyboard must stay with the
            // dialog.
            messageArea.forceActiveFocus()
        }

        Connections {
            target: MessageSigner
            function onFinished(id, outcome, text, signature) {
                if (pane.requestId === 0 || id !== pane.requestId) return
                pane.requestId = 0
                if (outcome === MessageSigner.Signed) signatureField.text = signature
                pane.badAddress = outcome === MessageSigner.BadAddress
                pane.badSignature = outcome === MessageSigner.BadSignature
                pane.statusGood = outcome === MessageSigner.Signed || outcome === MessageSigner.Verified
                pane.statusText = text
            }
        }

        AddressPicker {
            id: addressPicker
            objectName: pane.prefix + "Picker"
            parent: Overlay.overlay
            // A signature is made with an address of this wallet, and verified
            // against somebody else's.
            list: pane.verify ? AddressBook.picker : AddressBook.pickerReceiving
            onPicked: (address) => pane.fill(address)
        }

        spacing: 10

        Text {
            objectName: pane.prefix + "Info"
            text: pane.verify
                ? qsTranslate("SignVerifyMessageDialog", "Enter the signing address, message (ensure you copy line breaks, spaces, tabs, etc. exactly) and signature below to verify the message. Be careful not to read more into the signature than what is in the signed message itself, to avoid being tricked by a man-in-the-middle attack.")
                : qsTranslate("SignVerifyMessageDialog", "You can sign messages with your addresses to prove you own them. Be careful not to sign anything vague, as phishing attacks may try to trick you into signing your identity over to them. Only sign fully-detailed statements you agree to.")
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            color: MMPTheme.textColor
            Layout.fillWidth: true
        }

        RowLayout {
            spacing: 5
            Layout.fillWidth: true

            TextField {
                id: addressField
                objectName: pane.prefix + "Address"
                property string tip: pane.verify
                    ? qsTranslate("SignVerifyMessageDialog", "The address the message was signed with (e.g. Sjz75uKHzUQJnSdzvpiigEGxseKkDhQToX)")
                    : qsTranslate("SignVerifyMessageDialog", "The address to sign the message with (e.g. Sjz75uKHzUQJnSdzvpiigEGxseKkDhQToX)")
                placeholderText: qsTranslate("SignVerifyMessageDialog", "Enter a Gridcoin address (e.g. S67nL4vELWwdDVzjgtEP4MxryarTZ9a8GB)")
                color: pane.badAddress ? MMPTheme.cCarminePink : MMPTheme.textColor
                readOnly: MessageSigner.busy
                onTextChanged: pane.edited()
                ToolTip.visible: hovered
                ToolTip.delay: 500
                ToolTip.text: tip
                Layout.fillWidth: true
            }
            TipButton {
                objectName: pane.prefix + "PickAddress"
                tip: qsTranslate("SignVerifyMessageDialog", "Choose an address from the address book")
                icon.source: MMPTheme.themeSelect("qrc:/icons/buttons/ic_btn_open_menu_light.svg","qrc:/icons/buttons/ic_btn_open_menu_dark.svg")
                enabled: !MessageSigner.busy
                onClicked: pane.pickAddress()
            }
            TipButton {
                objectName: pane.prefix + "PasteAddress"
                tip: qsTranslate("SignVerifyMessageDialog", "Paste address from clipboard")
                icon.source: MMPTheme.themeSelect("qrc:/icons/buttons/ic_btn_paste_light.svg","qrc:/icons/buttons/ic_btn_paste_dark.svg")
                enabled: !MessageSigner.busy
                onClicked: pane.pasteAddress()
            }
        }

        ScrollView {
            Layout.fillWidth: true
            Layout.fillHeight: true
            Layout.preferredHeight: 160
            Layout.minimumHeight: 60

            TextArea {
                id: messageArea
                objectName: pane.prefix + "Message"
                // Widgets has no tooltip on the message to verify.
                property string tip: pane.verify ? "" : qsTranslate("SignVerifyMessageDialog", "Enter the message you want to sign here")
                // What is signed is what was typed: never read as markup.
                textFormat: TextEdit.PlainText
                wrapMode: TextEdit.Wrap
                color: MMPTheme.textColor
                readOnly: MessageSigner.busy
                onTextChanged: pane.edited()
                ToolTip.visible: hovered && tip !== ""
                ToolTip.delay: 500
                ToolTip.text: tip
            }
        }

        RowLayout {
            spacing: 5
            Layout.fillWidth: true

            TextField {
                id: signatureField
                objectName: pane.prefix + "Signature"
                placeholderText: pane.verify
                    ? qsTranslate("SignVerifyMessageDialog", "Enter Gridcoin signature")
                    : qsTranslate("SignVerifyMessageDialog", "Click \"Sign Message\" to generate signature")
                font: Qt.font({ family: Fonts.fixedFamily, pixelSize: MMPTheme.baseFont.pixelSize })
                color: pane.badSignature ? MMPTheme.cCarminePink : MMPTheme.textColor
                readOnly: !pane.verify || MessageSigner.busy
                onTextChanged: if (pane.verify) pane.edited()
                // The signature made is copied whole: a click selects all of it.
                // The field handles the press only after this signal, and that
                // places the cursor: the selection is made afterwards.
                onActiveFocusChanged: if (!pane.verify && activeFocus) selectAll()
                onReleased: if (!pane.verify) Qt.callLater(() => signatureField.selectAll())
                Layout.fillWidth: true
            }
            TipButton {
                objectName: "signCopy"
                visible: !pane.verify
                tip: qsTranslate("SignVerifyMessageDialog", "Copy the current signature to the system clipboard")
                icon.source: MMPTheme.themeSelect("qrc:/icons/generic/ic_copy_light.svg","qrc:/icons/generic/ic_copy_dark.svg")
                enabled: signatureField.text !== ""
                onClicked: Clipboard.setText(signatureField.text)
            }
            TipButton {
                objectName: "verifyPasteSignature"
                visible: pane.verify
                tip: qsTr("Paste signature from clipboard")
                icon.source: MMPTheme.themeSelect("qrc:/icons/buttons/ic_btn_paste_light.svg","qrc:/icons/buttons/ic_btn_paste_dark.svg")
                enabled: !MessageSigner.busy
                onClicked: signatureField.text = Clipboard.text()
            }
        }

        RowLayout {
            spacing: 10
            Layout.fillWidth: true

            TipButton {
                objectName: pane.prefix + "Start"
                text: pane.mnemonicFree(pane.verify ? qsTranslate("SignVerifyMessageDialog", "&Verify Message")
                                                    : qsTranslate("SignVerifyMessageDialog", "Sign &Message"))
                tip: pane.verify
                    ? qsTranslate("SignVerifyMessageDialog", "Verify the message to ensure it was signed with the specified Gridcoin address")
                    : qsTranslate("SignVerifyMessageDialog", "Sign the message to prove you own this Gridcoin address")
                icon.source: pane.verify
                    ? MMPTheme.themeSelect("qrc:/icons/buttons/ic_btn_verify_light.svg","qrc:/icons/buttons/ic_btn_verify_dark.svg")
                    : MMPTheme.themeSelect("qrc:/icons/buttons/ic_btn_sign_light.svg","qrc:/icons/buttons/ic_btn_sign_dark.svg")
                enabled: !MessageSigner.busy
                onClicked: pane.start()
            }
            TipButton {
                objectName: pane.prefix + "Clear"
                text: pane.mnemonicFree(qsTranslate("SignVerifyMessageDialog", "Clear &All"))
                tip: pane.verify
                    ? qsTranslate("SignVerifyMessageDialog", "Reset all verify message fields")
                    : qsTranslate("SignVerifyMessageDialog", "Reset all sign message fields")
                icon.source: MMPTheme.themeSelect("qrc:/icons/buttons/ic_btn_clear_all_light.svg","qrc:/icons/buttons/ic_btn_clear_all_dark.svg")
                enabled: !MessageSigner.busy
                onClicked: pane.clearAll()
            }
            Text {
                objectName: pane.prefix + "Status"
                text: pane.statusText
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                color: pane.statusGood ? MMPTheme.cDullLime : MMPTheme.cCarminePink
                Layout.fillWidth: true
            }
        }
    }

    contentItem: ColumnLayout {
        spacing: 10

        // The Widgets dialog's shortcuts, for the tab on show; there Alt+P is on
        // the Sign tab only. The address picker and the wallet's prompts, open
        // above, keep them away.
        Shortcut {
            sequence: "Alt+A"
            enabled: signVerifyDialog.visible && !MessageSigner.busy
            onActivated: signVerifyDialog.currentPane.pickAddress()
        }
        Shortcut {
            sequence: "Alt+P"
            enabled: signVerifyDialog.visible && !MessageSigner.busy
            onActivated: signVerifyDialog.currentPane.pasteAddress()
        }

        RowLayout {
            spacing: 5

            TabHead {
                objectName: "signTab"
                text: signPane.mnemonicFree(qsTranslate("SignVerifyMessageDialog", "&Sign Message"))
                current: tabs.currentIndex === 0
                enabled: !MessageSigner.busy
                onClicked: {
                    tabs.currentIndex = 0
                    signPane.takeFocus()
                }
            }
            TabHead {
                objectName: "verifyTab"
                text: verifyPane.mnemonicFree(qsTranslate("SignVerifyMessageDialog", "&Verify Message"))
                current: tabs.currentIndex === 1
                enabled: !MessageSigner.busy
                onClicked: {
                    tabs.currentIndex = 1
                    verifyPane.takeFocus()
                }
            }
        }

        StackLayout {
            id: tabs
            objectName: "signVerifyTabs"
            Layout.fillWidth: true
            Layout.fillHeight: true

            MessagePane {
                id: signPane
            }
            MessagePane {
                id: verifyPane
                verify: true
            }
        }
    }
}
