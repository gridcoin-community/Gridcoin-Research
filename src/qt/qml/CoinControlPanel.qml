/*
    The coin control section of the send page: whether coin control has a part
    in the next send, Reset, and the custom change address with its label or
    what is wrong with it. Everything it shows is CoinControl's, so it survives
    a change of page. It is off while a send runs.
*/
import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import MMPTheme 1.0
import Gridcoin.Qml

Rectangle {
    id: coinControlPanel

    // The change address keeps a send from starting, or the wallet does not
    // know it.
    readonly property bool changeWarning: CoinControl.changeState === CoinControl.Empty
                                          || CoinControl.changeState === CoinControl.Invalid
                                          || CoinControl.changeState === CoinControl.Unknown

    color: MMPTheme.bodyColor
    radius: 4
    implicitHeight: panelLayout.implicitHeight + 30

    ColumnLayout {
        id: panelLayout
        anchors {
            left: parent.left
            right: parent.right
            top: parent.top
            topMargin: 15
            leftMargin: 20
            rightMargin: 20
        }
        spacing: 10

        RowLayout {
            Layout.fillWidth: true
            spacing: 10

            Text {
                text: qsTranslate("SendCoinsDialog", "Coin Control Features (Advanced)")
                color: MMPTheme.textColor
                font.pixelSize: 13
                font.weight: Font.DemiBold
            }
            Text {
                objectName: "coinControlStatus"
                text: CoinControl.active ? qsTranslate("SendCoinsDialog", "Active") : qsTranslate("SendCoinsDialog", "Inactive")
                color: CoinControl.active ? MMPTheme.highlightColor : MMPTheme.lightTextColor
                font.pixelSize: 13
            }
            Item {
                Layout.fillWidth: true
            }
            Button {
                objectName: "coinControlReset"
                text: qsTranslate("SendCoinsDialog", "Reset")
                enabled: !SendCoins.busy
                onClicked: CoinControl.reset()
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 10

            CheckBox {
                id: changeBox
                objectName: "changeAddressBox"
                text: qsTranslate("SendCoinsDialog", "custom change address")
                checked: CoinControl.changeEnabled
                enabled: !SendCoins.busy
                onCheckedChanged: {
                    if (checked !== CoinControl.changeEnabled) CoinControl.changeEnabled = checked
                }
            }
            TextField {
                id: changeField
                objectName: "changeAddressField"
                text: CoinControl.changeText
                enabled: CoinControl.changeEnabled && !SendCoins.busy
                color: CoinControl.changeState === CoinControl.Invalid
                       ? MMPTheme.cCarminePink : MMPTheme.translucent(MMPTheme.textColor, enabled ? 1 : 0.3)
                placeholderText: qsTranslate("SendCoinsDialog", "Enter a Gridcoin address (e.g. S67nL4vELWwdDVzjgtEP4MxryarTZ9a8GB)")
                placeholderTextColor: CoinControl.changeState === CoinControl.Empty
                                      ? MMPTheme.cCarminePink : MMPTheme.translucent(MMPTheme.textColor, 0.3)
                // On every edit, so Send needs no Return or focus change first.
                onTextEdited: CoinControl.changeText = text
                Layout.fillWidth: true
            }
        }

        Text {
            objectName: "changeAddressLabel"
            visible: CoinControl.changeEnabled
            text: CoinControl.changeLabelText
            textFormat: Text.PlainText
            elide: Text.ElideRight
            color: coinControlPanel.changeWarning ? MMPTheme.cCarminePink : MMPTheme.textColor
            font.pixelSize: 13
            Layout.fillWidth: true
        }
    }
}
