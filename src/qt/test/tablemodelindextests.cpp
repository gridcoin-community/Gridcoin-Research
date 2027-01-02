// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/test/tablemodelindextests.h"

#include "qt/researcher/projecttablemodel.h"
#include "qt/test/interfacefakes.h"
#include "qt/test/researcherfixture.h"
#include "qt/voting/additionalfieldstablemodel.h"
#include "qt/voting/polltablemodel.h"
#include "qt/voting/votingmodel.h"

#include <QAbstractItemModel>
#include <QFile>
#include <QIcon>
#include <QImage>
#include <QImageReader>
#include <QModelIndex>
#include <QPixmap>
#include <QString>
#include <QStringList>

#include <map>
#include <utility>
#include <vector>

namespace {
QImage Picture(const QIcon& icon) { return icon.pixmap(32, 32).toImage(); }
} // namespace

// QModelIndex::isValid() is already false for a negative row or column, so
// those cases check the pointer the index carries instead: it must be null,
// not an address computed from the model's rows.

void TableModelIndexTests::pollTableRefusesAnIndexOutsideItsRows()
{
    PollTableDataModel m;
    m.reload({PollItem{}});

    QVERIFY(m.index(0, 0, {}).isValid());
    QVERIFY(!m.index(1, 0, {}).isValid());
    QVERIFY(!m.index(0, m.columnCount({}), {}).isValid());
    QCOMPARE(m.index(-1, 0, {}).internalPointer(), nullptr);
    QCOMPARE(m.index(0, -1, {}).internalPointer(), nullptr);
    QVERIFY(!m.index(0, 0, m.index(0, 0, {})).isValid());
}

void TableModelIndexTests::additionalFieldsTableRefusesAnIndexOutsideItsRows()
{
    // setPollItem() before refresh(): the constructor does not set the poll
    // item, and refresh() reads it.
    PollItem p;
    AdditionalFieldsTableModel m;
    m.setPollItem(&p);
    m.refresh();
    QVERIFY(!m.sourceModel()->index(0, 0, {}).isValid());

    PollItem q;
    q.m_additional_field_entries.emplace_back(QStringLiteral("n"), QStringLiteral("v"), false);
    AdditionalFieldsTableModel n;
    n.setPollItem(&q);
    n.refresh();
    const QAbstractItemModel* s = n.sourceModel();
    QVERIFY(s->index(0, 0, {}).isValid());
    QVERIFY(n.rowItem(0) != nullptr);
    QVERIFY(!s->index(1, 0, {}).isValid());
    QVERIFY(!s->index(0, s->columnCount({}), {}).isValid());
    QCOMPARE(s->index(-1, 0, {}).internalPointer(), nullptr);
    QCOMPARE(s->index(0, -1, {}).internalPointer(), nullptr);
    QVERIFY(!s->index(0, 0, s->index(0, 0, {})).isValid());
}

void TableModelIndexTests::projectTableRefusesAnIndexOutsideItsRows()
{
    ProjectTableModel e(nullptr, true);
    QVERIFY(!e.index(0, 0, {}).isValid());

    qt_test::ResearcherFixture f;
    f.m_context.m_projects = {interfaces::ResearcherProjectRow{}};
    ProjectTableModel m(&f.m_model, true);
    m.refresh();
    QCOMPARE(m.rowCount({}), 1);
    QVERIFY(m.index(0, 0, {}).isValid());
    QVERIFY(!m.index(1, 0, {}).isValid());
    QVERIFY(!m.index(0, m.columnCount({}), {}).isValid());
    QCOMPARE(m.index(-1, 0, {}).internalPointer(), nullptr);
    QCOMPARE(m.index(0, -1, {}).internalPointer(), nullptr);
    QVERIFY(!m.index(0, 0, m.index(0, 0, {})).isValid());
}

void TableModelIndexTests::projectTableNamesItsStateIcons()
{
    const std::map<QString, QString> files{
        {QStringLiteral("check"), QStringLiteral(":/icons/round_green_check")},
        {QStringLiteral("warning"), QStringLiteral(":/icons/warning")},
        {QStringLiteral("cross"), QStringLiteral(":/icons/white_and_red_x")},
    };
    std::map<QString, QImage> pictures;
    for (const auto& [name, file] : files) {
        QVERIFY2(QFile::exists(file), qPrintable(file));
        pictures[name] = Picture(QIcon(file));
    }

    // The icons are SVG files. Qt reads those with a plugin, which some
    // distributions package on its own. Without it the pictures are empty, and
    // only the names are compared.
    const bool svg = QImageReader::supportedImageFormats().contains("svg");
    if (svg) {
        for (const auto& [name, picture] : pictures) QVERIFY2(!picture.isNull(), qPrintable(name));
        QVERIFY(pictures.at(QStringLiteral("check")) != pictures.at(QStringLiteral("warning")));
        QVERIFY(pictures.at(QStringLiteral("check")) != pictures.at(QStringLiteral("cross")));
        QVERIFY(pictures.at(QStringLiteral("warning")) != pictures.at(QStringLiteral("cross")));
    } else {
        qWarning("Qt has no SVG reader here: the icons' pictures are not compared");
    }

    const std::vector<std::pair<ProjectRow::WhiteListStatus, QString>> states{
        {ProjectRow::True, QStringLiteral("check")},
        {ProjectRow::Excluded, QStringLiteral("warning")},
        {ProjectRow::Manually_Greylisted, QStringLiteral("warning")},
        {ProjectRow::Automatically_Greylisted, QStringLiteral("warning")},
        {ProjectRow::False, QStringLiteral("cross")},
    };

    // One row for each state, named so that the order by name is the reverse
    // of the order given. An odd row has an error, so its Eligible cell shows
    // a text and no icon.
    std::vector<ProjectRow> rows;
    for (size_t i = 0; i < states.size(); ++i) {
        ProjectRow row;
        row.m_whitelisted = states[i].first;
        row.m_name = QString(QChar('e' - static_cast<int>(i)));
        if (i % 2 == 1) row.m_error = QStringLiteral("error");
        rows.push_back(row);
    }

    ProjectTableModel m(nullptr, false);
    m.setRows(rows);
    QCOMPARE(m.rowCount({}), static_cast<int>(states.size()));
    // Sorted by name, ascending, as the model starts.
    QCOMPARE(m.data(m.index(0, ProjectTableModel::Name, {}), Qt::DisplayRole).toString(), QStringLiteral("a"));

    for (size_t i = 0; i < states.size(); ++i) {
        const int at = static_cast<int>(states.size() - 1 - i);
        const QModelIndex listed = m.index(at, ProjectTableModel::Whitelisted, {});
        QCOMPARE(m.data(listed, ProjectTableModel::StateIconRole).toString(), states[i].second);
        const QModelIndex eligible = m.index(at, ProjectTableModel::Eligible, {});
        QCOMPARE(m.data(eligible, ProjectTableModel::StateIconRole).toString(),
                 i % 2 == 1 ? QString() : QStringLiteral("check"));
        for (int column = 0; column < m.columnCount({}); ++column) {
            const QModelIndex cell = m.index(at, column, {});
            const QVariant icon = m.data(cell, Qt::DecorationRole);
            const QString name = m.data(cell, ProjectTableModel::StateIconRole).toString();
            QCOMPARE(icon.isValid(), !name.isEmpty());
            if (svg && !name.isEmpty()) QCOMPARE(Picture(icon.value<QIcon>()), pictures.at(name));
        }
    }

    // New rows take the order the user chose.
    m.sort(ProjectTableModel::Name, Qt::DescendingOrder);
    m.setRows(std::vector<ProjectRow>(rows.rbegin(), rows.rend()));
    QCOMPARE(m.data(m.index(0, ProjectTableModel::Name, {}), Qt::DisplayRole).toString(), QStringLiteral("e"));
}

void TableModelIndexTests::projectTableMarksTheGdprControls()
{
    // Without credit the controls may keep the project from exporting the
    // user's statistics; with an error the mark would say nothing.
    std::vector<ProjectRow> rows(6);
    for (size_t i = 0; i < rows.size(); ++i) {
        rows[i].m_whitelisted = ProjectRow::True;
        rows[i].m_name = QString(QChar('a' + static_cast<int>(i)));
    }
    rows[0].m_gdpr_controls = true;
    rows[0].m_rac = 5;
    rows[1].m_gdpr_controls = true;
    rows[2].m_gdpr_controls = false;
    rows[2].m_rac = 5;
    rows[3].m_rac = 5;
    rows[4].m_gdpr_controls = true;
    rows[4].m_rac = 5;
    rows[4].m_error = QStringLiteral("error");
    rows[5].m_gdpr_controls = true;
    rows[5].m_rac = 0.5;

    ProjectTableModel m(nullptr, false);
    m.setRows(rows);
    const QStringList expected{QStringLiteral("check"), QStringLiteral("warning"), QString(), QString(), QString(),
                               QStringLiteral("check")};
    for (int row = 0; row < expected.size(); ++row) {
        const QModelIndex cell = m.index(row, ProjectTableModel::GDPRControls, {});
        QCOMPARE(m.data(cell, ProjectTableModel::StateIconRole).toString(), expected[row]);
        QCOMPARE(m.data(cell, Qt::DecorationRole).isValid(), !expected[row].isEmpty());
    }
}
