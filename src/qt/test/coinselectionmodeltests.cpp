// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "coinselectionmodeltests.h"

#include "interfaces/wallet.h"
#include "interfaces/wallet_coin_channel.h"
#include "interfaces/wallet_coin_source.h"
#include "qt/coinselectionmodel.h"
#include "qt/optionsmodel.h"
#include "qt/test/interfacefakes.h"
#include "qt/walletmodel.h"

#include <QMetaObject>
#include <QSignalSpy>
#include <QString>
#include <QTimer>

#include <cstddef>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

//! 200 coins over 20 distinct groups: enough directory rows for a group to be
//! moved from the middle to the top, small enough to stay instant.
constexpr int kCoins = 200;
constexpr int kGroups = 20;
constexpr int kMidRow = 5;

//! The model under test plus everything it borrows. The synthetic source seeds
//! synchronously in its constructor, so the directory is populated by the time
//! the model's test-seam constructor reseeds from it.
struct Fixture {
    std::shared_ptr<interfaces::WalletCoinSource> source{
        interfaces::MakeSyntheticCoinSource(kCoins, kGroups)};
    interfaces::WalletCoinControl coin_control;
    CoinSelectionModel model{*source, &coin_control, GRC::VIEW_COIN_CONTROL};
};

//! A re-slot as CoinViews publishes it: the row leaves \p from and comes back
//! at \p to, carrying its identity in the inserted group's address.
std::vector<GRC::WalletCoinEvent> reslotBatch(const std::string& address, int from, int to)
{
    GRC::CoinGroupInfo moved;
    moved.address = address;
    moved.total_amount = 1'000'000;
    moved.output_count = 10;

    std::vector<GRC::WalletCoinEvent> batch;
    batch.push_back({/*seqno=*/1, /*emit_time_us=*/0,
                     GRC::CoinGroupsRemovedPayload{GRC::VIEW_COIN_CONTROL, /*epoch=*/0, from,
                                                   /*count=*/1}});
    batch.push_back({/*seqno=*/2, /*emit_time_us=*/0,
                     GRC::CoinGroupsInsertedPayload{GRC::VIEW_COIN_CONTROL, /*epoch=*/0, to,
                                                    {moved}}});
    return batch;
}

std::vector<GRC::WalletCoinEvent> removalBatch(int position)
{
    std::vector<GRC::WalletCoinEvent> batch;
    batch.push_back({/*seqno=*/1, /*emit_time_us=*/0,
                     GRC::CoinGroupsRemovedPayload{GRC::VIEW_COIN_CONTROL, /*epoch=*/0, position,
                                                   /*count=*/1}});
    return batch;
}

//! More coins than the model's first flat read takes, and a row outside it.
constexpr int kManyCoins = 1000;
constexpr int kFarRow = 900;
const char* const LOST = "IPC client method called after disconnect.";

//! A synthetic source that throws m_error, while it is set, from the reads,
//! from unregisterView() and, unless m_reads_only is set, from the changes of
//! the view. drainEvents() throws m_drain_error instead, while that is set.
class LosableCoinSource : public qt_test::FakeCoinSource
{
public:
    explicit LosableCoinSource(int groups = kGroups) : FakeCoinSource(kManyCoins, groups) {}

    std::string m_error;
    std::string m_drain_error;
    bool m_reads_only{false};
    //! unregisterView() throws something that is not a std::exception.
    bool m_unregister_throws_int{false};
    int m_unregistered{0};
    int m_drains{0};

    void unregisterView(int view_id) override
    {
        ++m_unregistered;
        if (m_unregister_throws_int) throw 1;
        check();
        FakeCoinSource::unregisterView(view_id);
    }
    void setViewMode(int view_id, GRC::CoinViewMode mode) override
    {
        if (!m_reads_only) check();
        FakeCoinSource::setViewMode(view_id, mode);
    }
    void setViewSort(int view_id, int sort_column, int sort_order) override
    {
        if (!m_reads_only) check();
        FakeCoinSource::setViewSort(view_id, sort_column, sort_order);
    }
    GRC::CoinRowsResult getRows(int view_id, int first, int count) override
    {
        check();
        return FakeCoinSource::getRows(view_id, first, count);
    }
    GRC::CoinGroupsResult getGroups(int view_id, int first, int count) override
    {
        check();
        return FakeCoinSource::getGroups(view_id, first, count);
    }
    GRC::CoinRowsResult getGroupRows(int view_id, const std::string& group_address, int first, int count) override
    {
        check();
        return FakeCoinSource::getGroupRows(view_id, group_address, first, count);
    }
    std::vector<GRC::WalletCoinEvent> drainEvents(std::size_t max_batch) override
    {
        ++m_drains;
        if (!m_drain_error.empty()) throw std::runtime_error(m_drain_error);
        return FakeCoinSource::drainEvents(max_batch);
    }

private:
    void check() const
    {
        if (!m_error.empty()) throw std::runtime_error(m_error);
    }
};

struct LosableFixture {
    LosableCoinSource source;
    interfaces::WalletCoinControl coin_control;
    CoinSelectionModel model{source, &coin_control, GRC::VIEW_COIN_CONTROL};
};

//! The model as the coin selection window has it: under a WalletModel, whose
//! drainCoinEventQueue() it calls.
struct WalletFixture {
    qt_test::FakeNode node;
    qt_test::FakeSideStakeManager sidestakes;
    qt_test::UnencryptedFakeWallet wallet;
    qt_test::FakeWalletTxSource tx_source;
    LosableCoinSource source;
    OptionsModel options{node, sidestakes};
    WalletModel wallet_model{wallet, tx_source, source, &options};
    interfaces::WalletCoinControl coin_control;
    CoinSelectionModel model{&wallet_model, &coin_control, GRC::VIEW_COIN_CONTROL};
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

} // namespace

void CoinSelectionModelTests::reslotOfAnExpandedGroupIsReported()
{
    Fixture f;
    QCOMPARE(f.model.rowCount(QModelIndex()), kGroups);

    const QModelIndex parent = f.model.index(kMidRow, 0, QModelIndex());
    const std::string address = f.model.addressAt(parent).toStdString();
    QVERIFY(!address.empty());

    // Expand it, the way the view does: realize AND record the intent
    // (the view's expanded() signal calls noteExpanded).
    QVERIFY(f.model.canFetchMore(parent));
    f.model.fetchMore(parent);
    f.model.noteExpanded(address);
    QVERIFY(f.model.rowCount(parent) > 0);

    QList<int> reported;
    QObject::connect(&f.model, &CoinSelectionModel::groupsReslotted,
                     [&reported](const QList<int>& ids) { reported = ids; });

    f.model.applyCoinEventBatch(reslotBatch(address, kMidRow, 0));

    // The branch came back collapsed (the removal took the realized cache),
    // and the model reported exactly it for restoration.
    QCOMPARE(reported.size(), 1);
    QCOMPARE(f.model.addressAt(f.model.groupIndexForId(reported.first())).toStdString(), address);
}

void CoinSelectionModelTests::reslotOfACollapsedGroupIsNotReported()
{
    Fixture f;
    const QModelIndex parent = f.model.index(kMidRow, 0, QModelIndex());
    const std::string address = f.model.addressAt(parent).toStdString();

    bool emitted = false;
    QObject::connect(&f.model, &CoinSelectionModel::groupsReslotted,
                     [&emitted](const QList<int>&) { emitted = true; });

    // Never expanded, so there is nothing to restore.
    f.model.applyCoinEventBatch(reslotBatch(address, kMidRow, 0));
    QVERIFY(!emitted);
}

void CoinSelectionModelTests::realRemovalIsNotReported()
{
    Fixture f;
    const QModelIndex parent = f.model.index(kMidRow, 0, QModelIndex());
    QVERIFY(f.model.canFetchMore(parent));
    f.model.fetchMore(parent);
    f.model.noteExpanded(f.model.addressAt(parent).toStdString());

    bool emitted = false;
    QObject::connect(&f.model, &CoinSelectionModel::groupsReslotted,
                     [&emitted](const QList<int>&) { emitted = true; });

    // A group that emptied out is removed and does NOT come back in the batch:
    // nothing to re-expand, and no phantom index handed to the view.
    f.model.applyCoinEventBatch(removalBatch(kMidRow));
    QVERIFY(!emitted);
    QCOMPARE(f.model.rowCount(QModelIndex()), kGroups - 1);
}

void CoinSelectionModelTests::userCollapseForgetsTheExpansion()
{
    Fixture f;
    const QModelIndex parent = f.model.index(kMidRow, 0, QModelIndex());
    const std::string address = f.model.addressAt(parent).toStdString();

    QVERIFY(f.model.canFetchMore(parent));
    f.model.fetchMore(parent);
    f.model.noteExpanded(address);
    // The user collapses it (the view's deferred un-realize).
    f.model.releaseGroup(parent);

    bool emitted = false;
    QObject::connect(&f.model, &CoinSelectionModel::groupsReslotted,
                     [&emitted](const QList<int>&) { emitted = true; });

    // A later re-slot must NOT resurrect an expansion the user closed.
    f.model.applyCoinEventBatch(reslotBatch(address, kMidRow, 0));
    QVERIFY(!emitted);
}

void CoinSelectionModelTests::reportedIdResolvesToTheMovedRow()
{
    Fixture f;
    const QModelIndex parent = f.model.index(kMidRow, 0, QModelIndex());
    const std::string address = f.model.addressAt(parent).toStdString();
    QVERIFY(f.model.canFetchMore(parent));
    f.model.fetchMore(parent);
    f.model.noteExpanded(address);

    QList<int> reported;
    QObject::connect(&f.model, &CoinSelectionModel::groupsReslotted,
                     [&reported](const QList<int>& ids) { reported = ids; });

    // Move it to the head of the directory. The id is what the view resolves
    // against, precisely because the row number moved.
    f.model.applyCoinEventBatch(reslotBatch(address, kMidRow, 0));
    QCOMPARE(reported.size(), 1);

    const QModelIndex moved = f.model.groupIndexForId(reported.first());
    QVERIFY(moved.isValid());
    QCOMPARE(moved.row(), 0);
    QCOMPARE(f.model.rowCount(QModelIndex()), kGroups);
}

void CoinSelectionModelTests::lostConnectionInTheTimersReadIsKeptIn()
{
    LosableFixture f;
    f.model.setDisplayMode(GRC::CoinViewMode::Flat);
    QCOMPARE(f.model.rowCount(), kManyCoins);
    QTimer* timer = f.model.findChild<QTimer*>();
    QVERIFY(timer);
    COutPoint outpoint;
    // No event loop runs here, so the timer never fires by itself.
    const auto fetch = [&] {
        f.model.onVisibleIndexes({f.model.index(kFarRow, 0)});
        timer->stop();
        QMetaObject::invokeMethod(&f.model, "onFetchTimeout", Qt::DirectConnection);
    };

    f.source.m_error = LOST;
    QCOMPARE(Thrown(fetch), QString());
    // No further read is on its way, and what was shown is still there.
    QVERIFY(!timer->isActive());
    QCOMPARE(f.model.rowCount(), kManyCoins);
    QVERIFY(f.model.outpointAt(f.model.index(0, 0), outpoint));
    QVERIFY(!f.model.outpointAt(f.model.index(kFarRow, 0), outpoint));

    f.source.m_error.clear();
    fetch();
    QVERIFY(f.model.outpointAt(f.model.index(kFarRow, 0), outpoint));
}

void CoinSelectionModelTests::lostConnectionInAGroupReadIsKeptIn()
{
    LosableFixture f;
    const QModelIndex parent = f.model.index(kMidRow, 0);

    f.source.m_error = LOST;
    QCOMPARE(Thrown([&] { f.model.fetchMore(parent); }), QString());
    // The group is as it was before: closed, and still to be read.
    QCOMPARE(f.model.rowCount(parent), 0);
    QVERIFY(f.model.canFetchMore(parent));

    f.source.m_error.clear();
    f.model.fetchMore(parent);
    QVERIFY(f.model.rowCount(parent) > 0);
}

void CoinSelectionModelTests::lostConnectionInASortOrModeSwitchKeepsTheRows()
{
    // Lost before the call that changes the view, and between it and the read.
    for (const bool reads_only : {false, true}) {
        LosableFixture f;
        QSignalSpy begun(&f.model, &QAbstractItemModel::modelAboutToBeReset);
        QSignalSpy ended(&f.model, &QAbstractItemModel::modelReset);

        f.source.m_error = LOST;
        f.source.m_reads_only = reads_only;
        QCOMPARE(Thrown([&] { f.model.sort(CoinSelectionModel::COLUMN_LABEL, Qt::AscendingOrder); }), QString());
        QCOMPARE(Thrown([&] { f.model.setDisplayMode(GRC::CoinViewMode::Flat); }), QString());
        QCOMPARE(begun.count(), 0);
        QCOMPARE(ended.count(), 0);
        QVERIFY(f.model.displayMode() == GRC::CoinViewMode::Tree);
        QCOMPARE(f.model.rowCount(), kGroups);

        // The failed switch is not left pending for the next reset.
        f.source.m_error.clear();
        f.model.sort(CoinSelectionModel::COLUMN_AMOUNT, Qt::DescendingOrder);
        QVERIFY(f.model.displayMode() == GRC::CoinViewMode::Tree);
        f.model.setDisplayMode(GRC::CoinViewMode::Flat);
        QCOMPARE(f.model.rowCount(), kManyCoins);
        QCOMPARE(begun.count(), 2);
        QCOMPARE(ended.count(), 2);
    }
}

void CoinSelectionModelTests::lostConnectionInAResetEventKeepsTheRows()
{
    LosableFixture f;
    QSignalSpy begun(&f.model, &QAbstractItemModel::modelAboutToBeReset);
    const std::vector<GRC::WalletCoinEvent> batch{
        {/*seqno=*/1, /*emit_time_us=*/0, GRC::CoinResetPayload{GRC::VIEW_COIN_CONTROL, /*epoch=*/0}}};

    // The exception goes through to the drain that delivers the events. The
    // model must not be left inside a reset.
    f.source.m_error = LOST;
    QCOMPARE(Thrown([&] { f.model.applyCoinEventBatch(batch); }), QString::fromLatin1(LOST));
    QCOMPARE(begun.count(), 0);
    QCOMPARE(f.model.rowCount(), kGroups);

    f.source.m_error.clear();
    f.model.applyCoinEventBatch(batch);
    QCOMPARE(begun.count(), 1);
    QCOMPARE(f.model.rowCount(), kGroups);
}

void CoinSelectionModelTests::anotherExceptionIsPassedOn()
{
    LosableFixture f;
    const QString error = QStringLiteral("disk error");
    f.source.m_error = error.toStdString();
    QCOMPARE(Thrown([&] { f.model.fetchMore(f.model.index(kMidRow, 0)); }), error);
    QCOMPARE(Thrown([&] { f.model.sort(CoinSelectionModel::COLUMN_LABEL, Qt::AscendingOrder); }), error);
    QCOMPARE(Thrown([&] { f.model.setDisplayMode(GRC::CoinViewMode::Flat); }), error);
    f.source.m_error.clear(); // the destructor has a case of its own
}

void CoinSelectionModelTests::lostConnectionInTheDestructorIsKeptIn()
{
    LosableCoinSource source;
    interfaces::WalletCoinControl coin_control;
    auto model = std::make_unique<CoinSelectionModel>(source, &coin_control, GRC::VIEW_COIN_CONTROL);

    // An exception that leaves a destructor ends the process, so reaching the
    // next line is the check.
    source.m_error = LOST;
    model.reset();
    QCOMPARE(source.m_unregistered, 1);
}

void CoinSelectionModelTests::lostConnectionInTheTimersGroupReadIsKeptIn()
{
    // One group with every coin, more than the read that opens it takes.
    LosableCoinSource source(/*groups=*/1);
    interfaces::WalletCoinControl coin_control;
    CoinSelectionModel model(source, &coin_control, GRC::VIEW_COIN_CONTROL);
    const QModelIndex parent = model.index(0, 0);
    model.fetchMore(parent);
    QCOMPARE(model.rowCount(parent), kManyCoins);
    QTimer* timer = model.findChild<QTimer*>();
    QVERIFY(timer);
    COutPoint outpoint;
    const auto fetch = [&] {
        model.onVisibleIndexes({model.index(kFarRow, 0, parent)});
        timer->stop();
        QMetaObject::invokeMethod(&model, "onFetchTimeout", Qt::DirectConnection);
    };

    source.m_error = LOST;
    QCOMPARE(Thrown(fetch), QString());
    QVERIFY(!timer->isActive());
    QCOMPARE(model.rowCount(parent), kManyCoins);
    QVERIFY(model.outpointAt(model.index(0, 0, parent), outpoint));
    QVERIFY(!model.outpointAt(model.index(kFarRow, 0, parent), outpoint));

    source.m_error.clear();
    fetch();
    QVERIFY(model.outpointAt(model.index(kFarRow, 0, parent), outpoint));
}

void CoinSelectionModelTests::lostConnectionInTheDrainAfterASortOrModeSwitchIsKeptIn()
{
    WalletFixture f;
    QCOMPARE(f.model.rowCount(), kGroups);

    f.source.m_drain_error = LOST;
    f.source.m_drains = 0;
    QCOMPARE(Thrown([&] { f.model.sort(CoinSelectionModel::COLUMN_LABEL, Qt::AscendingOrder); }), QString());
    QCOMPARE(f.source.m_drains, 1);
    QCOMPARE(f.model.rowCount(), kGroups);

    // The read that came before the drain stands.
    QCOMPARE(Thrown([&] { f.model.setDisplayMode(GRC::CoinViewMode::Flat); }), QString());
    QCOMPARE(f.source.m_drains, 2);
    QVERIFY(f.model.displayMode() == GRC::CoinViewMode::Flat);
    QCOMPARE(f.model.rowCount(), kManyCoins);
}

void CoinSelectionModelTests::lostConnectionInTheDrainBeforeARowReadIsKeptIn()
{
    WalletFixture f;
    f.model.setDisplayMode(GRC::CoinViewMode::Flat);
    QCOMPARE(f.model.rowCount(), kManyCoins);
    QTimer* timer = f.model.findChild<QTimer*>();
    QVERIFY(timer);
    COutPoint outpoint;
    const auto fetch = [&] {
        f.model.onVisibleIndexes({f.model.index(kFarRow, 0)});
        timer->stop();
        QMetaObject::invokeMethod(&f.model, "onFetchTimeout", Qt::DirectConnection);
    };

    f.source.m_drain_error = LOST;
    f.source.m_drains = 0;
    QCOMPARE(Thrown(fetch), QString());
    QCOMPARE(f.source.m_drains, 1);
    QVERIFY(!timer->isActive());
    QVERIFY(!f.model.outpointAt(f.model.index(kFarRow, 0), outpoint));

    f.source.m_drain_error.clear();
    fetch();
    QVERIFY(f.model.outpointAt(f.model.index(kFarRow, 0), outpoint));
}

void CoinSelectionModelTests::nonStandardExceptionInTheDestructorIsKeptIn()
{
    LosableCoinSource source;
    interfaces::WalletCoinControl coin_control;
    auto model = std::make_unique<CoinSelectionModel>(source, &coin_control, GRC::VIEW_COIN_CONTROL);

    // As above, reaching the next line is the check.
    source.m_unregister_throws_int = true;
    model.reset();
    QCOMPARE(source.m_unregistered, 1);
}
