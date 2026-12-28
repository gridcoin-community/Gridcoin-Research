// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/test/detailedtxmodeltests.h"

#include "interfaces/wallet_coin_source.h"
#include "interfaces/wallet_tx_channel.h"
#include "interfaces/wallet_tx_record.h"
#include "qt/bitcoinunits.h"
#include "qt/detailedtxmodel.h"
#include "qt/optionsmodel.h"
#include "qt/test/interfacefakes.h"
#include "qt/transactionview.h"
#include "qt/walletmodel.h"
#include "uint256.h"

#include <QApplication>
#include <QByteArray>
#include <QClipboard>
#include <QDialog>
#include <QGuiApplication>
#include <QItemSelectionModel>
#include <QMetaObject>
#include <QString>
#include <QTableView>
#include <QTest>
#include <QTimer>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

//! More rows than the model's first read takes.
constexpr int kRows = 1000;
//! A row outside the first read.
constexpr int kFarRow = 900;

const char* const LOST = "IPC client method called after disconnect.";

uint256 HashAt(int row) { return uint256S(QString::number(row + 1).toStdString()); }
std::string AddressAt(int row) { return "address-" + QString::number(row).toStdString(); }
int64_t AmountAt(int row) { return row + 1; }

//! Labels every address.
class LabellingWallet : public qt_test::UnencryptedFakeWallet
{
public:
    bool getAddressLabel(const std::string& address, std::string& label) override
    {
        label = "label of " + address;
        return true;
    }
};

//! Serves kRows transactions, or throws m_error from getRows() while it is set.
class LosableTxSource : public qt_test::FakeWalletTxSource
{
public:
    std::string m_error;
    int m_reads{0};
    //! The model takes the epoch of its first read, and turns down the rows of
    //! a later one that has another.
    uint64_t m_epoch{0};
    //! What the next drain hands out.
    std::vector<GRC::WalletEvent> m_events;

    std::vector<GRC::WalletEvent> drainEvents(std::size_t) override { return std::exchange(m_events, {}); }

    GRC::RowsResult getRows(int, int first, int count) override
    {
        ++m_reads;
        if (!m_error.empty()) throw std::runtime_error(m_error);

        GRC::RowsResult rows;
        rows.total_accepted = kRows;
        rows.epoch = m_epoch;
        for (int row = first; row < std::min(kRows, first + count); ++row) {
            rows.records.emplace_back(HashAt(row), 1000000 - row, TransactionRecord::RecvWithAddress,
                                      AddressAt(row), 0, AmountAt(row), 0);
        }
        return rows;
    }
};

//! The model over the source. No event loop runs but that of a dialog a case
//! opens, so no timer fires outside it.
struct Fixture {
    qt_test::FakeNode node;
    qt_test::FakeSideStakeManager sidestakes;
    LabellingWallet wallet;
    LosableTxSource source;
    std::shared_ptr<interfaces::WalletCoinSource> coin_source{interfaces::MakeSyntheticCoinSource(0, 0)};
    OptionsModel options{node, sidestakes};
    WalletModel wallet_model{wallet, source, *coin_source, &options};
    DetailedTxModel model{&wallet_model};

    bool cached(int row) const
    {
        uint256 hash;
        int idx{-1};
        return model.keyAt(row, hash, idx);
    }
};

//! The text of the exception that leaves \p work, "" for none.
template <typename Work>
QString Thrown(Work&& work)
{
    try {
        work();
    } catch (const std::exception& e) {
        return QString::fromStdString(e.what());
    }
    return QString();
}

void Call(TransactionView& view, const QByteArray& slot)
{
    QMetaObject::invokeMethod(&view, slot.constData(), Qt::DirectConnection);
}

//! Calls \p slot of \p view and returns the class of the dialog it opened, ""
//! for none. The dialog's exec() would not return by itself, so a timer closes
//! every visible dialog while the call runs.
QString DialogOpenedBy(TransactionView& view, const QByteArray& slot)
{
    QString opened;
    QTimer closer;
    QObject::connect(&closer, &QTimer::timeout, [&opened] {
        for (QWidget* widget : QApplication::topLevelWidgets()) {
            auto* dialog = qobject_cast<QDialog*>(widget);
            if (!dialog || !dialog->isVisible()) continue;
            opened = QString::fromLatin1(dialog->metaObject()->className());
            dialog->reject();
        }
    });
    closer.start(10);
    Call(view, slot);
    return opened;
}

} // anonymous namespace

void DetailedTxModelTests::lostConnectionInAWindowReadIsKeptIn()
{
    for (const char* error : {"IPC client method called after disconnect.",
                              "IPC client method call interrupted by disconnect."}) {
        Fixture f;
        QCOMPARE(f.model.rowCount(), kRows);
        QVERIFY(f.cached(0));
        QVERIFY(!f.cached(kFarRow));

        f.source.m_reads = 0;
        f.source.m_error = error;
        QCOMPARE(Thrown([&] { f.model.ensureRowCached(kFarRow); }), QString());
        QCOMPARE(f.source.m_reads, 1);

        // What was shown is still there.
        QCOMPARE(f.model.rowCount(), kRows);
        QVERIFY(f.cached(0));
        QVERIFY(!f.cached(kFarRow));

        // The failed read does not block a later one.
        f.source.m_error.clear();
        f.model.ensureRowCached(kFarRow);
        QVERIFY(f.cached(kFarRow));
    }
}

void DetailedTxModelTests::lostConnectionInTheTimersReadIsKeptIn()
{
    Fixture f;
    QTimer* timer = f.model.findChild<QTimer*>();
    QVERIFY(timer);
    f.model.onViewportChanged(kFarRow, kFarRow + 20);
    QVERIFY(timer->isActive());
    timer->stop();

    f.source.m_reads = 0;
    f.source.m_error = "IPC client method called after disconnect.";
    const auto fire = [&] { QMetaObject::invokeMethod(&f.model, "onFetchTimeout", Qt::DirectConnection); };
    QCOMPARE(Thrown(fire), QString());
    QCOMPARE(f.source.m_reads, 1);
    // No further read is on its way.
    QVERIFY(!timer->isActive());

    f.source.m_error.clear();
    fire();
    QVERIFY(f.cached(kFarRow));
}

void DetailedTxModelTests::lostConnectionLeavesTheClipboard_data()
{
    QTest::addColumn<QByteArray>("slot");
    QTest::addColumn<QString>("copied");

    const QString address = QString::fromStdString(AddressAt(kFarRow));
    QTest::newRow("copyAddress") << QByteArray("copyAddress") << address;
    QTest::newRow("copyLabel") << QByteArray("copyLabel") << QStringLiteral("label of ") + address;
    QTest::newRow("copyAmount") << QByteArray("copyAmount") << BitcoinUnits::format(BitcoinUnits::BTC, AmountAt(kFarRow));
    QTest::newRow("copyTxID") << QByteArray("copyTxID") << QString::fromStdString(HashAt(kFarRow).GetHex());
}

void DetailedTxModelTests::lostConnectionLeavesTheClipboard()
{
    QFETCH(QByteArray, slot);
    QFETCH(QString, copied);

    Fixture f;
    TransactionView view;
    view.setModel(&f.wallet_model);
    QTableView* table = view.findChild<QTableView*>();
    QVERIFY(table);
    QCOMPARE(table->model()->rowCount(), kRows);

    QGuiApplication::clipboard()->setText(QStringLiteral("kept"));
    f.source.m_error = LOST;
    const auto copy = [&] { Call(view, slot); };
    QCOMPARE(Thrown([&] { table->selectRow(kFarRow); }), QString());
    QCOMPARE(table->selectionModel()->selectedRows().size(), 1);
    QCOMPARE(Thrown(copy), QString());
    QCOMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("kept"));

    f.source.m_error.clear();
    copy();
    QCOMPARE(QGuiApplication::clipboard()->text(), copied);
}

void DetailedTxModelTests::lostConnectionOpensNoDialog_data()
{
    QTest::addColumn<QByteArray>("slot");
    QTest::addColumn<QString>("dialog");

    QTest::newRow("editLabel") << QByteArray("editLabel") << QStringLiteral("EditAddressDialog");
    QTest::newRow("showDetails") << QByteArray("showDetails") << QStringLiteral("TransactionDescDialog");
}

void DetailedTxModelTests::lostConnectionOpensNoDialog()
{
    QFETCH(QByteArray, slot);
    QFETCH(QString, dialog);

    Fixture f;
    TransactionView view;
    view.setModel(&f.wallet_model);
    QTableView* table = view.findChild<QTableView*>();
    QVERIFY(table);
    table->selectRow(kFarRow);

    f.source.m_error = LOST;
    QString opened;
    QCOMPARE(Thrown([&] { opened = DialogOpenedBy(view, slot); }), QString());
    QCOMPARE(opened, QString());

    f.source.m_error.clear();
    QCOMPARE(DialogOpenedBy(view, slot), dialog);
}

void DetailedTxModelTests::lostConnectionAfterAnInsertOpensNoDialog()
{
    Fixture f;
    TransactionView view;
    view.setModel(&f.wallet_model);
    QTableView* table = view.findChild<QTableView*>();
    QVERIFY(table);

    // Select the first row after the cached ones.
    int row = 0;
    while (row < kRows && f.cached(row)) ++row;
    QVERIFY(row > 0 && row < kRows);
    table->selectRow(row);

    // The action's read first applies what the node has sent: a new row at the
    // top. The last cached row moves down to the number the action holds. Then
    // the connection is lost.
    f.source.m_events.push_back({1, 0, GRC::RowsInsertedPayload{0,
        {TransactionRecord(HashAt(kRows), 2000000, TransactionRecord::RecvWithAddress, AddressAt(kRows), 0, 1, 0)},
        GRC::VIEW_DETAILED, 0}});
    f.source.m_error = LOST;
    QString opened;
    QCOMPARE(Thrown([&] { opened = DialogOpenedBy(view, "editLabel"); }), QString());
    QCOMPARE(f.model.rowCount(), kRows + 1);
    QVERIFY(f.cached(row));
    // The row at that number is another transaction's now.
    QCOMPARE(opened, QString());
}

void DetailedTxModelTests::rejectedReadsDoNotStopTheAction()
{
    Fixture f;
    TransactionView view;
    view.setModel(&f.wallet_model);
    QTableView* table = view.findChild<QTableView*>();
    QVERIFY(table);
    table->selectRow(kFarRow);

    // The connection is there, but the model turns down every read, as it does
    // while the node's order of the rows is ahead of the one it shows. It gives
    // up after a few, and the action goes on without the row.
    f.source.m_epoch = 1;
    f.source.m_reads = 0;
    QCOMPARE(DialogOpenedBy(view, "showDetails"), QStringLiteral("TransactionDescDialog"));
    QVERIFY(f.source.m_reads > 1);
}

void DetailedTxModelTests::cachedRowIsCopiedWithoutARead()
{
    Fixture f;
    TransactionView view;
    view.setModel(&f.wallet_model);
    QTableView* table = view.findChild<QTableView*>();
    QVERIFY(table);
    table->selectRow(0);

    QGuiApplication::clipboard()->setText(QStringLiteral("replaced"));
    f.source.m_reads = 0;
    f.source.m_error = LOST;
    QCOMPARE(Thrown([&] { Call(view, "copyTxID"); }), QString());
    QCOMPARE(QGuiApplication::clipboard()->text(), QString::fromStdString(HashAt(0).GetHex()));
    QCOMPARE(f.source.m_reads, 0);
}

void DetailedTxModelTests::anotherExceptionIsPassedOn()
{
    Fixture f;
    f.source.m_error = "disk error";
    QCOMPARE(Thrown([&] { f.model.ensureRowCached(kFarRow); }), QStringLiteral("disk error"));
}
