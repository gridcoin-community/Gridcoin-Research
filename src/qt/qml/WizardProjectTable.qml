/*
    The BOINC projects of ResearcherSetup.projects, in ProjectTableModel's
    columns, without the magnitude: the core reads none for this table. A click
    on a column's title sorts by it.
*/
import QtQuick
import QtQuick.Controls
import MMPTheme 1.0
import Gridcoin.Qml

Rectangle {
    id: projectTable

    // Name, eligible, whitelist, GDPR controls, magnitude, recent average
    // credit, CPID, as parts of the width. A column of width 0 is hidden. The
    // second has room for the reason a project is not eligible.
    readonly property var columnParts: [0.2, 0.25, 0.1, 0.1, 0, 0.11, 0.24]

    function columnWidth(column) {
        return Math.floor(projectTable.width * projectTable.columnParts[column])
    }

    color: MMPTheme.translucent(MMPTheme.cWhite, 0.15)
    border.color: MMPTheme.translucent(MMPTheme.cWhite, 0.4)
    radius: 4
    clip: true

    Row {
        id: headerRow
        height: 34
        Repeater {
            model: projectTable.columnParts.length
            Text {
                id: headerCell
                required property int index
                objectName: "projectHeader" + headerCell.index
                visible: projectTable.columnParts[headerCell.index] > 0
                width: projectTable.columnWidth(headerCell.index)
                height: headerRow.height
                leftPadding: 6
                text: ResearcherSetup.projects.headerData(headerCell.index, Qt.Horizontal)
                color: MMPTheme.cWhite
                font.pixelSize: 11
                font.weight: Font.Medium
                wrapMode: Text.WordWrap
                elide: Text.ElideRight
                maximumLineCount: 2
                verticalAlignment: Text.AlignVCenter
                MouseArea {
                    anchors.fill: parent
                    onClicked: ResearcherSetup.sortProjects(headerCell.index)
                }
            }
        }
    }

    TableView {
        id: tableView
        objectName: "projectTableView"
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        model: ResearcherSetup.projects
        columnWidthProvider: (column) => projectTable.columnWidth(column)
        rowHeightProvider: (row) => 24
        ScrollBar.vertical: ScrollBar {}
        onWidthChanged: tableView.forceLayout()
        anchors {
            top: headerRow.bottom
            left: parent.left
            right: parent.right
            bottom: parent.bottom
            bottomMargin: 4
        }

        delegate: Item {
            id: cell
            required property var display
            required property string stateIcon

            implicitWidth: 60
            implicitHeight: 24

            Image {
                id: cellIcon
                visible: cell.stateIcon !== ""
                source: cell.stateIcon === "check" ? "qrc:/icons/onboarding/ic_onboarding_table_yes.svg"
                      : cell.stateIcon === "warning" ? "qrc:/icons/generic/ic_alert.svg"
                      : cell.stateIcon === "cross" ? "qrc:/icons/onboarding/ic_onboarding_table_no.svg"
                      : ""
                sourceSize: Qt.size(14, 14)
                anchors {
                    left: parent.left
                    leftMargin: 6
                    verticalCenter: parent.verticalCenter
                }
            }
            Text {
                objectName: "projectCellText"
                // A cell with an icon alone has no value.
                text: cell.display === undefined || cell.display === null ? "" : String(cell.display)
                // Project names and errors come from the network and from the
                // BOINC folder.
                textFormat: Text.PlainText
                color: MMPTheme.cWhite
                font.pixelSize: 11
                elide: Text.ElideRight
                verticalAlignment: Text.AlignVCenter
                anchors {
                    left: cellIcon.visible ? cellIcon.right : parent.left
                    leftMargin: 6
                    right: parent.right
                    top: parent.top
                    bottom: parent.bottom
                }
            }
        }
    }
}
