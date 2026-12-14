// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/test/sidestakemodeltests.h"

#include "interfaces/sidestake.h"
#include "qt/sidestaketablemodel.h"
#include "qt/test/interfacefakes.h"

#include <QDateTime>
#include <QModelIndex>
#include <QString>

#include <cstdint>
#include <string>

namespace {
//! Build a value row the fake serves as if it came from the node side.
interfaces::SideStakeEntry MakeEntry(const std::string& address,
                                     double allocation_percent,
                                     const std::string& description,
                                     const std::string& status,
                                     bool mandatory)
{
    interfaces::SideStakeEntry entry;
    entry.address = address;
    entry.allocation_percent = allocation_percent;
    entry.description = description;
    entry.status = status;
    entry.is_mandatory = mandatory;
    return entry;
}

//! A value row carrying a date window and/or the remainder flag, as the
//! node-side snapshot serves one once PR-1's setters have run.
interfaces::SideStakeEntry MakeWindowedEntry(const std::string& address,
                                             int64_t start_time,
                                             int64_t end_time,
                                             bool is_remainder)
{
    interfaces::SideStakeEntry entry = MakeEntry(address, 0.0, "d", "Active", false);
    entry.start_time = start_time;
    entry.end_time = end_time;
    entry.is_remainder = is_remainder;
    return entry;
}

QVariant CellDisplay(const SideStakeTableModel& model, int row, SideStakeTableModel::ColumnIndex column)
{
    return model.data(model.index(row, column, QModelIndex()), Qt::DisplayRole);
}

QVariant CellValue(const SideStakeTableModel& model, int row, SideStakeTableModel::ColumnIndex column, int role)
{
    return model.data(model.index(row, column, QModelIndex()), role);
}

//! The model renders window cells with these exact QDateTime conversions, so
//! composing the expected strings the same way keeps the assertions independent
//! of the host timezone (dual-time: local cell, UTC tooltip).
QString ExpectedLocal(int64_t epoch)
{
    return QDateTime::fromSecsSinceEpoch(epoch).toString("yyyy-MM-dd HH:mm");
}

QString ExpectedUtc(int64_t epoch)
{
    return QDateTime::fromSecsSinceEpoch(epoch).toUTC().toString("yyyy-MM-dd HH:mm 'UTC'");
}
} // anonymous namespace

void SideStakeModelTests::emptyUntilRefresh()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_snapshot.entries.push_back(MakeEntry("addr1", 10.0, "d", "Active", false));

    SideStakeTableModel model(fake);

    // The model defers its first fetch until refresh() (the sidestake registry
    // and final chain params are not ready at construction), so it starts empty
    // and has not touched the interface.
    QCOMPARE(model.rowCount(QModelIndex()), 0);
    QCOMPARE(model.columnCount(QModelIndex()), 8);
    QCOMPARE(fake.m_entries_calls, 0);
}

void SideStakeModelTests::mapsSnapshotToTable()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_snapshot.entries.push_back(MakeEntry("mandAddr", 25.0, "mand desc", "Mandatory", true));
    fake.m_snapshot.entries.push_back(MakeEntry("localAddr", 50.5, "local desc", "Active", false));

    SideStakeTableModel model(fake);
    model.refresh();

    QCOMPARE(model.rowCount(QModelIndex()), 2);

    // Row 0 (mandatory): every column maps from the interface value row.
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::Address).toString(), QString("mandAddr"));
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::Allocation).toString(), QString("25.00%"));
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::Description).toString(), QString("mand desc"));
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::Status).toString(), QString("Mandatory"));
    QVERIFY(model.isMandatory(0));

    // Row 1 (local): allocation is formatted to two decimals; not mandatory.
    QCOMPARE(CellDisplay(model, 1, SideStakeTableModel::Allocation).toString(), QString("50.50%"));
    QVERIFY(!model.isMandatory(1));

    // Out-of-range row is not mandatory (defensive path).
    QVERIFY(!model.isMandatory(5));
}

void SideStakeModelTests::addRowDelegatesToInterface()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_edit_result.status = interfaces::SideStakeEditStatus::OK;
    fake.m_edit_result.address = "encodedAddr";
    fake.m_edit_result.local_revision = 7;

    SideStakeTableModel model(fake);
    const QString added = model.addRow("rawAddr", "42.50", "the description");

    // The model parses the allocation GUI-side and delegates to the interface
    // with the parsed value; the encoded address comes back from the interface.
    QCOMPARE(QString::fromStdString(fake.m_last_add_address), QString("rawAddr"));
    QCOMPARE(fake.m_last_add_allocation, 42.5);
    QCOMPARE(QString::fromStdString(fake.m_last_add_description), QString("the description"));
    QCOMPARE(added, QString("encodedAddr"));
    QCOMPARE(model.getEditStatus(), SideStakeTableModel::OK);

    // With the remainder and window parameters defaulted, the model issues
    // addLocal only: existing call sites pay nothing for the new fields.
    QCOMPARE(fake.m_edit_calls, 1);
    QCOMPARE(fake.m_last_start_time, (int64_t)-1);
    QCOMPARE(fake.m_last_end_time, (int64_t)-1);
    QCOMPARE(fake.m_last_remainder, -1);
}

void SideStakeModelTests::addRowInvalidAllocationSkipsInterface()
{
    qt_test::FakeSideStakeManager fake;

    SideStakeTableModel model(fake);
    const QString added = model.addRow("rawAddr", "not-a-number", "d");

    // An unparseable allocation is rejected GUI-side; the interface is not called.
    QVERIFY(added.isEmpty());
    QCOMPARE(model.getEditStatus(), SideStakeTableModel::INVALID_ALLOCATION);
    QVERIFY(fake.m_last_add_address.empty());
}

void SideStakeModelTests::removeRowDelegatesToInterface()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_snapshot.entries.push_back(MakeEntry("delAddr", 10.0, "d", "Active", false));
    fake.m_edit_result.status = interfaces::SideStakeEditStatus::OK;

    SideStakeTableModel model(fake);
    model.refresh();

    QVERIFY(model.removeRows(0, 1, QModelIndex()));
    QCOMPARE(QString::fromStdString(fake.m_last_deleted_address), QString("delAddr"));
}

void SideStakeModelTests::removeRowRefusesMandatory()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_snapshot.entries.push_back(MakeEntry("mandAddr", 25.0, "d", "Mandatory", true));
    fake.m_edit_result.status = interfaces::SideStakeEditStatus::OK;

    SideStakeTableModel model(fake);
    model.refresh();

    // A mandatory (contract) entry cannot be deleted: removeRows refuses it and
    // never reaches the interface, so no deleteLocal command is issued.
    QVERIFY(!model.removeRows(0, 1, QModelIndex()));
    QVERIFY(fake.m_last_deleted_address.empty());
}

void SideStakeModelTests::elevationRequiredStatusMaps()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_snapshot.entries.push_back(MakeEntry("localAddr", 10.0, "d", "Active", false));
    fake.m_edit_result.status = interfaces::SideStakeEditStatus::ELEVATION_REQUIRED;

    // With no options model to ask for the passphrase, the refusal is the result.
    SideStakeTableModel model(fake);
    model.refresh();

    QVERIFY(model.addRow("rawAddr", "10", "d").isEmpty());
    QCOMPARE(model.getEditStatus(), SideStakeTableModel::ELEVATION_REQUIRED);

    QVERIFY(!model.setData(model.index(0, SideStakeTableModel::Description, QModelIndex()), QString("e"), Qt::EditRole));
    QCOMPARE(model.getEditStatus(), SideStakeTableModel::ELEVATION_REQUIRED);

    QVERIFY(!model.removeRows(0, 1, QModelIndex()));
    QCOMPARE(fake.m_edit_calls, 3);
}

void SideStakeModelTests::windowColumnsDisplay()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_snapshot.entries.push_back(MakeWindowedEntry("winAddr", 1767225600, 1798761600, true));
    fake.m_snapshot.entries.push_back(MakeWindowedEntry("openAddr", 0, 0, false));

    SideStakeTableModel model(fake);
    model.refresh();

    QCOMPARE(model.columnCount(QModelIndex()), 8);

    // A remainder rule prints what it does, not its (absent) percentage, and
    // the Remainder column says "yes"; an ordinary row leaves the cell blank.
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::Allocation).toString(), QString("remaining"));
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::Remainder).toString(), QString("yes"));
    QCOMPARE(CellDisplay(model, 1, SideStakeTableModel::Remainder).toString(), QString(""));

    // Dual time: the cell renders local time and the tooltip the same instant
    // in UTC.
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::StartDate).toString(), ExpectedLocal(1767225600));
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::EndDate).toString(), ExpectedLocal(1798761600));
    QCOMPARE(CellValue(model, 0, SideStakeTableModel::StartDate, Qt::ToolTipRole).toString(),
             ExpectedUtc(1767225600));
    QCOMPARE(CellValue(model, 0, SideStakeTableModel::EndDate, Qt::ToolTipRole).toString(),
             ExpectedUtc(1798761600));

    // An unconstrained side shows an empty cell whose tooltip names what the
    // stored 0 means.
    QCOMPARE(CellDisplay(model, 1, SideStakeTableModel::StartDate).toString(), QString(""));
    QCOMPARE(CellDisplay(model, 1, SideStakeTableModel::EndDate).toString(), QString(""));
    QCOMPARE(CellValue(model, 1, SideStakeTableModel::StartDate, Qt::ToolTipRole).toString(),
             QString("from creation"));
    QCOMPARE(CellValue(model, 1, SideStakeTableModel::EndDate, Qt::ToolTipRole).toString(),
             QString("in perpetuity"));

    // EditRole hands the dialog the raw values: epoch seconds and the bool.
    QCOMPARE(CellValue(model, 0, SideStakeTableModel::StartDate, Qt::EditRole).toLongLong(),
             (qlonglong)1767225600);
    QCOMPARE(CellValue(model, 0, SideStakeTableModel::EndDate, Qt::EditRole).toLongLong(),
             (qlonglong)1798761600);
    QVERIFY(CellValue(model, 0, SideStakeTableModel::Remainder, Qt::EditRole).toBool());
    QVERIFY(!CellValue(model, 1, SideStakeTableModel::Remainder, Qt::EditRole).toBool());
}

void SideStakeModelTests::addRowWindowDelegatesToInterface()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_edit_result.status = interfaces::SideStakeEditStatus::OK;
    fake.m_edit_result.address = "encodedAddr";
    fake.m_edit_result.local_revision = 7;

    SideStakeTableModel model(fake);
    const QString added = model.addRow("rawAddr", "ignored when remainder", "d", true, 1767225600, 1798761600);

    // addLocal carries no remainder/window params, so the model chains the
    // three commands onto the encoded address the add returned. A remainder
    // add ignores the allocation text and sends 0.0.
    QCOMPARE(added, QString("encodedAddr"));
    QCOMPARE(QString::fromStdString(fake.m_last_add_address), QString("rawAddr"));
    QCOMPARE(fake.m_last_add_allocation, 0.0);
    QCOMPARE(QString::fromStdString(fake.m_last_remainder_address), QString("encodedAddr"));
    QCOMPARE(fake.m_last_remainder, 1);
    QCOMPARE(QString::fromStdString(fake.m_last_start_address), QString("encodedAddr"));
    QCOMPARE(fake.m_last_start_time, (int64_t)1767225600);
    QCOMPARE(QString::fromStdString(fake.m_last_end_address), QString("encodedAddr"));
    QCOMPARE(fake.m_last_end_time, (int64_t)1798761600);
    QCOMPARE(fake.m_edit_calls, 4);
    QCOMPARE(model.getEditStatus(), SideStakeTableModel::OK);
}

void SideStakeModelTests::addRowReversedWindowSkipsInterface()
{
    qt_test::FakeSideStakeManager fake;

    SideStakeTableModel model(fake);
    const QString added = model.addRow("rawAddr", "10", "d", false, 1798761600, 1767225600);

    // The reversed window is caught GUI-side before addLocal: the node could
    // only reject it on a follow-up command once the row already existed.
    QVERIFY(added.isEmpty());
    QCOMPARE(model.getEditStatus(), SideStakeTableModel::INVALID_WINDOW);
    QCOMPARE(fake.m_edit_calls, 0);
    QVERIFY(fake.m_last_add_address.empty());
}

void SideStakeModelTests::setDataWindowRoundTrip()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_snapshot.entries.push_back(MakeWindowedEntry("localAddr", 0, 0, false));
    fake.m_edit_result.status = interfaces::SideStakeEditStatus::OK;

    SideStakeTableModel model(fake);
    model.refresh();

    QVERIFY(model.setData(model.index(0, SideStakeTableModel::StartDate, QModelIndex()),
                          QVariant(qint64(1767225600)), Qt::EditRole));
    QVERIFY(model.setData(model.index(0, SideStakeTableModel::EndDate, QModelIndex()),
                          QVariant(qint64(1798761600)), Qt::EditRole));
    QVERIFY(model.setData(model.index(0, SideStakeTableModel::Remainder, QModelIndex()),
                          QVariant(true), Qt::EditRole));

    // Each accepted command mutates the fake's snapshot and setData refetches
    // through it: the table now shows the window and the remainder wording.
    QCOMPARE(QString::fromStdString(fake.m_last_start_address), QString("localAddr"));
    QCOMPARE(fake.m_last_start_time, (int64_t)1767225600);
    QCOMPARE(QString::fromStdString(fake.m_last_remainder_address), QString("localAddr"));
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::StartDate).toString(), ExpectedLocal(1767225600));
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::EndDate).toString(), ExpectedLocal(1798761600));
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::Allocation).toString(), QString("remaining"));
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::Remainder).toString(), QString("yes"));
}

void SideStakeModelTests::setDataWindowRefusalsMap()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_snapshot.entries.push_back(MakeWindowedEntry("localAddr", 0, 0, false));

    SideStakeTableModel model(fake);
    model.refresh();

    // A negative epoch is refused GUI-side; the interface is not called.
    QVERIFY(!model.setData(model.index(0, SideStakeTableModel::StartDate, QModelIndex()),
                           QVariant(qint64(-1)), Qt::EditRole));
    QCOMPARE(model.getEditStatus(), SideStakeTableModel::INVALID_WINDOW);
    QCOMPARE(fake.m_edit_calls, 0);

    // A node refusal maps onto the model's EditStatus for the dialog to show.
    fake.m_edit_result.status = interfaces::SideStakeEditStatus::INVALID_WINDOW;
    QVERIFY(!model.setData(model.index(0, SideStakeTableModel::EndDate, QModelIndex()),
                           QVariant(qint64(1)), Qt::EditRole));
    QCOMPARE(model.getEditStatus(), SideStakeTableModel::INVALID_WINDOW);

    fake.m_edit_result.status = interfaces::SideStakeEditStatus::DUPLICATE_REMAINDER;
    QVERIFY(!model.setData(model.index(0, SideStakeTableModel::Remainder, QModelIndex()),
                           QVariant(true), Qt::EditRole));
    QCOMPARE(model.getEditStatus(), SideStakeTableModel::DUPLICATE_REMAINDER);
}

void SideStakeModelTests::sortWindowColumnsUsesRawValues()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_snapshot.entries.push_back(MakeWindowedEntry("lateAddr", 2000, 0, false));
    fake.m_snapshot.entries.push_back(MakeWindowedEntry("earlyAddr", 1000, 0, false));
    fake.m_snapshot.entries.push_back(MakeWindowedEntry("openAddr", 0, 0, true));

    SideStakeTableModel model(fake);
    model.refresh();

    // Sorting uses the raw epoch, not the rendered local string; 0 (open)
    // sorts first ascending.
    model.sort(SideStakeTableModel::StartDate, Qt::AscendingOrder);
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::Address).toString(), QString("openAddr"));
    QCOMPARE(CellDisplay(model, 1, SideStakeTableModel::Address).toString(), QString("earlyAddr"));
    QCOMPARE(CellDisplay(model, 2, SideStakeTableModel::Address).toString(), QString("lateAddr"));

    model.sort(SideStakeTableModel::StartDate, Qt::DescendingOrder);
    QCOMPARE(CellDisplay(model, 0, SideStakeTableModel::Address).toString(), QString("lateAddr"));

    // The remainder flag sorts as a bool: the single true row lands last
    // ascending.
    model.sort(SideStakeTableModel::Remainder, Qt::AscendingOrder);
    QCOMPARE(CellDisplay(model, 2, SideStakeTableModel::Address).toString(), QString("openAddr"));
}

void SideStakeModelTests::labelColumnWithoutAddressModel()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_snapshot.entries.push_back(MakeEntry("addr1", 10.0, "d", "Active", false));
    fake.m_snapshot.entries.push_back(MakeEntry("fndAddr", 0.0, "mandatory", "Active", true));

    SideStakeTableModel model(fake);
    model.refresh();

    // The Label column sits at the end and is named (issue #3622).
    QCOMPARE(model.columnCount(QModelIndex()), 8);
    QCOMPARE(model.headerData(SideStakeTableModel::Label, Qt::Horizontal, Qt::DisplayRole).toString(),
             QString("Label"));

    // No wallet means no address table model wired: the cell renders blank,
    // and the edit refuses itself instead of reaching for a wallet.
    const QModelIndex cell = model.index(0, SideStakeTableModel::Label, QModelIndex());
    QVERIFY(model.data(cell, Qt::DisplayRole).toString().isEmpty());
    QVERIFY(model.flags(cell) & Qt::ItemIsEditable);
    QVERIFY(!model.setData(cell, QVariant(QString("charity")), Qt::EditRole));

    // A mandatory row renders the label too (labels belong to the address
    // book, not to the rule) but stays read-only like every other of its
    // columns.
    const QModelIndex mandatory = model.index(1, SideStakeTableModel::Label, QModelIndex());
    QVERIFY(!(model.flags(mandatory) & Qt::ItemIsEditable));
}

void SideStakeModelTests::rowForAddressTracksSorting()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_snapshot.entries.push_back(MakeEntry("addrB", 20.0, "d", "Active", false));
    fake.m_snapshot.entries.push_back(MakeEntry("addrA", 10.0, "d", "Active", false));

    SideStakeTableModel model(fake);
    model.refresh();

    QCOMPARE(model.rowForAddress(QString("addrB")), 0);
    QCOMPARE(model.rowForAddress(QString("addrA")), 1);

    // A refresh re-sorts the table by the last-clicked column, so a stale row
    // index can point at a different rule. The address, not the row, is the
    // handle the edit dialog resolves before every command it commits.
    model.sort(SideStakeTableModel::Allocation, Qt::AscendingOrder);
    QCOMPARE(model.rowForAddress(QString("addrB")), 1);
    QCOMPARE(model.rowForAddress(QString("addrA")), 0);

    QVERIFY(model.rowForAddress(QString("missing")) < 0);
}

void SideStakeModelTests::addRowRemainderPrecheckSkipsInterface()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_snapshot.entries.push_back(MakeWindowedEntry("firstAddr", 0, 0, true));

    SideStakeTableModel model(fake);
    model.refresh();

    const QString added = model.addRow("rawAddr", "ignored", "d", true, 0, 0);

    // The second remainder is refused from the cached snapshot before any
    // interface call: the add must not create a row on its way to a refusal
    // it could already see.
    QVERIFY(added.isEmpty());
    QCOMPARE(model.getEditStatus(), SideStakeTableModel::DUPLICATE_REMAINDER);
    QCOMPARE(fake.m_edit_calls, 0);
    QVERIFY(fake.m_last_add_address.empty());
}

void SideStakeModelTests::addRowRollsBackRefusedFollowUp()
{
    qt_test::FakeSideStakeManager fake;
    fake.m_edit_result.status = interfaces::SideStakeEditStatus::OK;
    fake.m_edit_result.address = "encodedAddr";

    // A racing transaction took the remainder after this side's last refresh:
    // the snapshot precheck passes, addLocal succeeds, and only the node sees
    // the conflict on the follow-up.
    fake.m_fail_remainder = true;

    SideStakeTableModel model(fake);
    const QString added = model.addRow("rawAddr", "ignored", "d", true, 0, 0);

    // The row added before the refusal is deleted again: no half-configured
    // rule the user never asked for stays behind, and the reported failure is
    // the follow-up's own status. addLocal, setRemainder, deleteLocal.
    QVERIFY(added.isEmpty());
    QCOMPARE(model.getEditStatus(), SideStakeTableModel::DUPLICATE_REMAINDER);
    QCOMPARE(QString::fromStdString(fake.m_last_add_address), QString("rawAddr"));
    QCOMPARE(QString::fromStdString(fake.m_last_deleted_address), QString("encodedAddr"));
    QCOMPARE(fake.m_edit_calls, 3);
}
