// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "psgtpooltests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "psgtfakes.h"
#include "qmltestutil.h"

#include <interfaces/node.h>
#include <interfaces/psgt.h>
#include <qt/bitcoinunits.h>
#include <qt/clientmodel.h>
#include <qt/optionsmodel.h>
#include <qt/psgtpooltablemodel.h>
#include <qt/quick/psgtpooladapter.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/test/modelfakes.h>

#include <QAbstractItemModel>
#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QGuiApplication>
#include <QMetaMethod>
#include <QMetaObject>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTest>
#include <QThreadPool>
#include <QUrl>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using Pool = qml_test::ScriptedPSGTPool;
using Method = Pool::Method;
using Table = PSGTPoolTableModel;
using interfaces::PSGTRelevance;
using interfaces::PSGTRemovalReason;

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

//! The first whole number a double cannot hold.
constexpr int64_t ABOVE_2P53 = 9007199254740993;

//! A pooled entry: its arrangement, the revision and the spend it holds.
interfaces::PSGTPoolRow Entry(const std::string& image, const std::string& revision, const std::string& spend = "spend",
                              PSGTRelevance relevance = PSGTRelevance::MINE_AWAITING_YOU)
{
    interfaces::PSGTPoolRow row;
    row.image_hex = image;
    row.image_address = image;
    row.revision_hex = revision;
    row.tx_hash_hex = spend;
    row.destination = "destination";
    row.in_pool = true;
    row.relevance = relevance;
    return row;
}

//! Every row the adapter shows, as "<image> <status>".
QStringList Shown(const PsgtPool& adapter)
{
    QStringList rows;
    for (int i = 0; i < adapter.rowCount(); ++i) {
        const QModelIndex index = adapter.index(i, 0);
        rows << adapter.data(index, PsgtPool::AddressRole).toString() + QLatin1Char(' ') +
                    adapter.data(index, PsgtPool::StatusTextRole).toString();
    }
    return rows;
}

//! The same of the Widgets table.
QStringList Shown(const Table& table)
{
    QStringList rows;
    for (int i = 0; i < table.rowCount(); ++i) {
        rows << table.data(table.index(i, Table::Image)).toString() + QLatin1Char(' ') +
                    table.data(table.index(i, Table::Status)).toString();
    }
    return rows;
}

//! Posts a no-op on the serial lane and pumps until it is delivered.
bool SerialProbe(QmlCallRunner& runner)
{
    auto delivered = std::make_shared<bool>(false);
    if (!runner.postSerial([] {}, [delivered] { *delivered = true; })) return false;
    return qml_test::PumpUntil([delivered] { return *delivered; }, 2s);
}

//! The models over their fakes, the scripted pool, then a front end that never
//! constructs its root, then the detach, which runs before any of them goes.
struct Harness {
    Harness() : fe(ROOT_URL, qml_test::CountingCallbacks(disconnects)) {}
    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;

    PsgtPool& adapter() { return fe.provider().psgtPool(); }
    void Attach() { adapter().attach(pool, models.client, fe.callRunner()); }
    //! The core's signal for a change, as ClientModel passes it on.
    void Change(const char* revision, ChangeType type, PSGTRemovalReason reason = PSGTRemovalReason::COMPLETED)
    {
        emit models.client.psgtPoolChanged(QString::fromLatin1(revision), static_cast<quint8>(type),
                                           type == CT_DELETED ? static_cast<int>(reason) : -1);
    }
    //! Waits until every read has been delivered, also one that a delivery
    //! posts: the lane is in order, so a probe comes back after them.
    bool Settle() { return SerialProbe(fe.callRunner()) && SerialProbe(fe.callRunner()); }
    //! Starts a read and waits until the pool holds it. It has taken its
    //! changes by then, and takes its rows when Release() lets it go.
    bool HoldRead()
    {
        latch.open = false;
        pool.hold(Method::Entries, latch);
        const int before = pool.count(Method::Entries);
        emit models.client.numBlocksChanged(1, 1);
        return qml_test::PumpUntil([&] { return pool.count(Method::Entries) == before + 1; }, 2s);
    }
    bool Release()
    {
        latch.open = true;
        return Settle();
    }

    Pool pool;
    //! For a case to hold a call with.
    qt_test::FakeLatch latch;
    qml_test::ModelHarness models;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe;
    QSignalSpy notices{&adapter(), &PsgtPool::signatureRequested};
    qml_test::ScopeExit detach{[this] {
        latch.open = true;
        fe.detachModels();
    }};
};

} // namespace

void QmlPsgtPoolTests::historyRules()
{
    const std::vector<std::pair<PSGTRemovalReason, QString>> reasons{
        {PSGTRemovalReason::EXPIRED, QStringLiteral("Expired")},
        {PSGTRemovalReason::REPLACED, QStringLiteral("Removed")},
        {PSGTRemovalReason::COMPLETED, QStringLiteral("Completed")},
        {PSGTRemovalReason::CONFLICT_MEMPOOL, QStringLiteral("Conflict")},
        {PSGTRemovalReason::CONFLICT_BLOCK, QStringLiteral("Conflict")},
        {PSGTRemovalReason::LOCAL_REMOVE, QStringLiteral("Removed")},
    };

    // The shared rules.
    Table::History history;
    for (const auto& reason : reasons) {
        history.Add(Table::MapRow(Entry("a", "r")), static_cast<int>(reason.first));
        // One row for the image, however often it leaves.
        QCOMPARE(history.Rows().size(), 1);
        QCOMPARE(Table::StatusText(history.Rows().at(0).status), reason.second);
        QVERIFY(!history.Rows().at(0).in_pool);
    }
    history.Add(Table::MapRow(Entry("other", "r", "spend", PSGTRelevance::NOT_MINE)), 0);
    QCOMPARE(history.Rows().size(), 1);

    // 21 more leave the newest 20.
    for (int i = 0; i < 21; ++i) history.Add(Table::MapRow(Entry(QStringLiteral("i%1").arg(i).toStdString(), "r")), 0);
    QCOMPARE(history.Rows().size(), 20);
    QCOMPARE(history.Rows().first().image_hex, std::string("i20"));
    QCOMPARE(history.Rows().last().image_hex, std::string("i1"));
    // An image that leaves again moves to the front.
    history.Add(Table::MapRow(Entry("i5", "r")), 0);
    QCOMPARE(history.Rows().size(), 20);
    QCOMPARE(history.Rows().first().image_hex, std::string("i5"));
    QCOMPARE(history.Rows().last().image_hex, std::string("i1"));

    // The same through the Widgets table.
    Pool pool;
    const auto other = Entry("other", "ro", "spend", PSGTRelevance::NOT_MINE);
    const auto a = Entry("a", "ra");
    const auto b = Entry("b", "rb", "spend", PSGTRelevance::MINE_AWAITING_OTHERS);
    pool.setPool({{a, b, other}});
    Table table(pool, nullptr);
    QCOMPARE(Shown(table), QStringList({"a Awaiting your signature", "b Awaiting others", "other Awaiting others"}));
    pool.setPool({{b, other}});
    table.handlePoolChanged(QStringLiteral("ra"), CT_DELETED, static_cast<int>(PSGTRemovalReason::COMPLETED));
    QCOMPARE(Shown(table), QStringList({"b Awaiting others", "other Awaiting others", "a Completed"}));
    pool.setPool({{b}});
    table.handlePoolChanged(QStringLiteral("ro"), CT_DELETED, static_cast<int>(PSGTRemovalReason::EXPIRED));
    QCOMPARE(Shown(table), QStringList({"b Awaiting others", "a Completed"}));
    pool.setPool({{}});
    table.handlePoolChanged(QStringLiteral("rb"), CT_DELETED, static_cast<int>(PSGTRemovalReason::EXPIRED));
    QCOMPARE(Shown(table), QStringList({"b Expired", "a Completed"}));
}

void QmlPsgtPoolTests::rowTexts()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::rowTexts");
    QCOMPARE(Table::AgeText(100, 97), QStringLiteral("0 second(s)"));
    QCOMPARE(Table::AgeText(100, 159), QStringLiteral("59 second(s)"));
    QCOMPARE(Table::AgeText(100, 160), QStringLiteral("1 minute(s)"));
    QCOMPARE(Table::AgeText(0, 3599), QStringLiteral("59 minute(s)"));
    QCOMPARE(Table::AgeText(0, 3600), QStringLiteral("1 hour(s)"));
    QCOMPARE(Table::AgeText(0, 86399), QStringLiteral("23 hour(s)"));
    QCOMPARE(Table::AgeText(0, 86400), QStringLiteral("1 day(s)"));

    Harness h;
    auto entry = Entry("a", "ra");
    entry.destination.clear();
    entry.amount = ABOVE_2P53;
    entry.valid_sigs = 1;
    entry.sigs_required = 2;
    entry.sigs_total = 3;
    // Half an hour from either end of its text.
    entry.time_received = QDateTime::currentSecsSinceEpoch() - 9000;
    h.pool.setPool({{entry}});
    h.Attach();
    QVERIFY(h.Settle());
    const PsgtPool& adapter = h.adapter();
    QCOMPARE(adapter.rowCount(), 1);
    const QModelIndex index = adapter.index(0, 0);
    QCOMPARE(adapter.data(index, PsgtPool::StatusTextRole).toString(), QStringLiteral("Awaiting your signature"));
    QCOMPARE(adapter.data(index, PsgtPool::DestinationRole).toString(), QStringLiteral("(nonstandard)"));
    QCOMPARE(adapter.data(index, PsgtPool::AmountTextRole).toString(),
             QStringLiteral("90~071~992.54740993 GRC").replace(QLatin1Char('~'), QChar(0x2009)));
    QCOMPARE(adapter.data(index, PsgtPool::SignaturesTextRole).toString(), QStringLiteral("1 / 2 (of 3)"));
    QCOMPARE(adapter.data(index, PsgtPool::AgeTextRole).toString(), QStringLiteral("2 hour(s)"));
    QCOMPARE(adapter.data(index, PsgtPool::AddressRole).toString(), QStringLiteral("a"));
    QVERIFY(adapter.data(index, PsgtPool::PooledRole).toBool());

    // The amount follows the display unit.
    QSignalSpy changed(&adapter, &QAbstractItemModel::dataChanged);
    QVERIFY(h.models.options.setData(h.models.options.index(OptionsModel::DisplayUnit), BitcoinUnits::mBTC, Qt::EditRole));
    QCOMPARE(changed.count(), 1);
    QCOMPARE(adapter.data(index, PsgtPool::AmountTextRole).toString(),
             BitcoinUnits::formatWithUnit(BitcoinUnits::mBTC, ABOVE_2P53));
}

void QmlPsgtPoolTests::poolStatus()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::poolStatus");
    const QString not_active = QCoreApplication::translate(
        "PSGTPoolPage", "The PSGT pool is not active yet: it activates with the block v15 network upgrade. Pending "
                        "multisig transactions will appear here once it does.");
    const QString syncing = QCoreApplication::translate(
        "PSGTPoolPage", "The PSGT pool is unavailable while this node is syncing. Pending multisig transactions will "
                        "appear here once the node has caught up with the network.");
    Harness h;
    const auto push = [&h](bool v15_enabled, bool out_of_sync) {
        h.models.push([&](interfaces::GuiStateSnapshot& next) {
            next.psgt_status.v15_enabled = v15_enabled;
            next.psgt_status.out_of_sync = out_of_sync;
            next.psgt_status.active = v15_enabled && !out_of_sync;
        });
    };
    // Pushed before the attach.
    push(true, true);
    h.Attach();
    QVERIFY(!h.adapter().active());
    QCOMPARE(h.adapter().bannerText(), syncing);

    QSignalSpy changed(&h.adapter(), &PsgtPool::poolStatusChanged);
    push(true, false);
    QCOMPARE(changed.count(), 1);
    QVERIFY(h.adapter().active());
    QCOMPARE(h.adapter().bannerText(), QString());
    push(false, false);
    QCOMPARE(changed.count(), 2);
    QVERIFY(!h.adapter().active());
    QCOMPARE(h.adapter().bannerText(), not_active);
    // The core pushes the reason that counts first.
    push(false, true);
    QCOMPARE(changed.count(), 2);
}

void QmlPsgtPoolTests::removalDuringRead()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::removalDuringRead");
    // The first read is held, and still finds the entry that has left.
    {
        Harness h;
        h.pool.hold(Method::Entries, h.latch);
        h.Attach();
        QVERIFY(qml_test::PumpUntil([&] { return h.pool.count(Method::Entries) == 1; }, 2s));
        h.Change("ra", CT_DELETED);
        h.pool.setPool({{Entry("a", "ra")}, {}});
        QVERIFY(h.Release());
        QCOMPARE(Shown(h.adapter()), QStringList({"a Completed"}));
    }
    // The read no longer finds two entries whose removal is told while it runs,
    // so its rows replace theirs before the removals are looked up.
    {
        Harness h;
        h.pool.setPool({{Entry("a", "ra"), Entry("b", "rb")}});
        h.Attach();
        QVERIFY(h.Settle());
        QVERIFY(h.HoldRead());
        h.pool.setPool({{}});
        h.Change("ra", CT_DELETED, PSGTRemovalReason::EXPIRED);
        h.Change("rb", CT_DELETED, PSGTRemovalReason::COMPLETED);
        QVERIFY(h.Release());
        QCOMPARE(Shown(h.adapter()), QStringList({"b Completed", "a Expired"}));
    }
    // Submitted, removed and submitted again before the next read.
    {
        Harness h;
        h.Attach();
        QVERIFY(h.Settle());
        QVERIFY(h.HoldRead());
        h.Change("ra", CT_NEW);
        h.Change("ra", CT_DELETED, PSGTRemovalReason::LOCAL_REMOVE);
        h.Change("ra", CT_NEW);
        h.pool.setPool({{}, {Entry("a", "ra")}});
        QVERIFY(h.Release());
        QCOMPARE(Shown(h.adapter()), QStringList({"a Awaiting your signature", "a Removed"}));
    }
}

void QmlPsgtPoolTests::removalOfAnUnreadRevision()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::removalOfAnUnreadRevision");
    // The held read finds the older revision, or nothing any more.
    for (const bool older_found : {true, false}) {
        Harness h;
        h.pool.setPool({{Entry("a", "r1"), Entry("other", "ro", "spend", PSGTRelevance::NOT_MINE)}});
        h.Attach();
        QVERIFY(h.Settle());
        QVERIFY(h.HoldRead());
        h.Change("r2", CT_UPDATED);
        h.Change("r2", CT_DELETED, PSGTRemovalReason::COMPLETED);
        if (older_found) {
            h.pool.setPool({{Entry("a", "r1")}, {}});
        } else {
            h.pool.setPool({{}});
        }
        QVERIFY(h.Release());
        QCOMPARE(Shown(h.adapter()), QStringList({"a Completed"}));

        // Another unknown removal does not take that entry again.
        h.Change("rx", CT_DELETED, PSGTRemovalReason::EXPIRED);
        QVERIFY(h.Settle());
        QCOMPARE(Shown(h.adapter()), QStringList({"a Completed"}));
    }
    // Two entries are gone: which of them the removal means is not known.
    {
        Harness h;
        h.pool.setPool({{Entry("a", "ra"), Entry("b", "rb")}, {}});
        h.Attach();
        QVERIFY(h.Settle());
        h.Change("rx", CT_DELETED);
        QVERIFY(h.Settle());
        QCOMPARE(Shown(h.adapter()), QStringList());
    }
}

void QmlPsgtPoolTests::noticePerSpend()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::noticePerSpend");
    Harness h;
    h.Attach();
    QVERIFY(h.Settle());

    h.pool.setPool({{Entry("a", "r1", "A")}});
    h.Change("r1", CT_NEW);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 1);
    QCOMPARE(h.notices.at(0).at(0).toString(), QStringLiteral("Multisig signature requested"));
    QCOMPARE(h.notices.at(0).at(1).toString(),
             QStringLiteral("A multisig transaction is waiting for your signature. Open the PSGT pool to review and sign it."));

    // A co-signer's signature on the same spend.
    h.pool.setPool({{Entry("a", "r2", "A")}});
    h.Change("r2", CT_UPDATED);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 1);
    // Another transaction in its place.
    h.pool.setPool({{Entry("a", "r3", "B")}});
    h.Change("r3", CT_UPDATED);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 2);
    // Removed, and submitted again.
    h.pool.setPool({{}});
    h.Change("r3", CT_DELETED);
    QVERIFY(h.Settle());
    h.pool.setPool({{Entry("a", "r4", "B")}});
    h.Change("r4", CT_NEW);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 3);

    // Removed, submitted again and signed by a co-signer before one read: the
    // spend is in that read's rows, and is a new request all the same.
    QVERIFY(h.HoldRead());
    h.Change("r4", CT_DELETED);
    h.Change("r5", CT_NEW);
    h.Change("r6", CT_UPDATED);
    h.pool.setPool({{Entry("a", "r4", "B")}, {Entry("a", "r6", "B")}});
    QVERIFY(h.Release());
    QCOMPARE(h.notices.count(), 4);
    // The same with the co-signer's signature in the next read.
    QVERIFY(h.HoldRead());
    h.Change("r6", CT_DELETED);
    h.Change("r7", CT_NEW);
    h.pool.setPool({{Entry("a", "r6", "B")}, {Entry("a", "r7", "B")}});
    QVERIFY(h.Release());
    QCOMPARE(h.notices.count(), 5);
    h.pool.setPool({{Entry("a", "r8", "B")}});
    h.Change("r8", CT_UPDATED);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 5);

    // The removal of one spend leaves the others remembered.
    h.pool.setPool({{Entry("a", "r8", "B"), Entry("c", "s1", "C")}});
    h.Change("s1", CT_NEW);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 6);
    h.pool.setPool({{Entry("c", "s1", "C")}});
    h.Change("r8", CT_DELETED);
    QVERIFY(h.Settle());
    h.pool.setPool({{Entry("c", "s2", "C")}});
    h.Change("s2", CT_UPDATED);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 6);
    // After the removal of a revision that was never read the notice comes
    // again: it may have been this spend that left.
    h.Change("sx", CT_DELETED);
    QVERIFY(h.Settle());
    h.pool.setPool({{Entry("c", "s3", "C")}});
    h.Change("s3", CT_UPDATED);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 7);
}

void QmlPsgtPoolTests::noticeOnlyWhenWanted()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::noticeOnlyWhenWanted");
    Harness h;
    // What is in the pool at the start is no news.
    h.pool.setPool({{Entry("a", "ra", "A")}});
    h.Attach();
    QVERIFY(h.Settle());
    QCOMPARE(h.adapter().rowCount(), 1);
    QCOMPARE(h.notices.count(), 0);

    h.pool.setPool({{Entry("b", "rb", "B", PSGTRelevance::MINE_AWAITING_OTHERS),
                     Entry("c", "rc", "C", PSGTRelevance::NOT_MINE)}});
    h.Change("rb", CT_NEW);
    h.Change("rc", CT_NEW);
    QVERIFY(h.Settle());
    QCOMPARE(h.pool.count(Method::MustSign), 2);
    QCOMPARE(h.notices.count(), 0);

    h.pool.setPool({{Entry("d", "rd", "D")}});
    h.Change("rd", CT_NEW);
    QVERIFY(h.Settle());
    QCOMPARE(h.notices.count(), 1);
}

void QmlPsgtPoolTests::oneReadAtATime()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::oneReadAtATime");
    Harness h;
    h.Attach();
    QVERIFY(h.Settle());
    QVERIFY(h.HoldRead());
    h.pool.clearLog();
    std::vector<std::string> revisions;
    for (int i = 0; i < 10; ++i) {
        revisions.push_back(QStringLiteral("r%1").arg(i).toStdString());
        h.Change(revisions.back().c_str(), CT_UPDATED);
    }
    // A removal needs no question.
    h.Change("gone", CT_DELETED);
    QVERIFY(h.Release());

    QCOMPARE(h.pool.count(Method::Entries), 1);
    std::vector<std::string> asked;
    for (const Pool::Call& call : h.pool.log()) {
        QVERIFY(call.thread != std::this_thread::get_id());
        if (call.method == Method::MustSign) asked.push_back(call.revision);
    }
    QVERIFY(asked == revisions);
    QVERIFY(h.pool.log().back().method == Method::Entries);
}

void QmlPsgtPoolTests::newBlockReadsAgain()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::newBlockReadsAgain");
    Harness h;
    h.Attach();
    QVERIFY(h.Settle());
    QCOMPARE(h.pool.count(Method::Entries), 1);
    QCOMPARE(Shown(h.adapter()), QStringList());
    h.pool.setPool({{Entry("a", "ra")}});
    emit h.models.client.numBlocksChanged(1, 1);
    QVERIFY(h.Settle());
    QCOMPARE(h.pool.count(Method::Entries), 2);
    QCOMPARE(Shown(h.adapter()), QStringList({"a Awaiting your signature"}));
}

void QmlPsgtPoolTests::detachWithCallRunning()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::detachWithCallRunning");
    Harness h;
    h.Attach();
    QVERIFY(h.Settle());
    h.pool.setPool({{Entry("a", "ra")}});
    h.pool.hold(Method::Entries, h.latch);
    h.Change("ra", CT_NEW);
    QVERIFY(qml_test::PumpUntil([&] { return h.pool.count(Method::Entries) == 2; }, 2s));

    QSignalSpy resets(&h.adapter(), &QAbstractItemModel::modelReset);
    h.adapter().detach();
    QVERIFY(h.Release());
    QCOMPARE(h.notices.count(), 0);
    QCOMPARE(resets.count(), 0);
    QCOMPARE(h.adapter().rowCount(), 0);

    // It follows nothing any more.
    h.Change("rb", CT_NEW);
    emit h.models.client.numBlocksChanged(2, 2);
    QVERIFY(h.Settle());
    QCOMPARE(h.pool.count(Method::Entries), 2);
}

void QmlPsgtPoolTests::noticeInTheRoot()
{
    qml_test::Watchdog watchdog("QmlPsgtPoolTests::noticeInTheRoot");
    // The splash window closes with the root; that must not quit the
    // application.
    const bool quit_on_last_window = QGuiApplication::quitOnLastWindowClosed();
    QGuiApplication::setQuitOnLastWindowClosed(false);
    qml_test::ScopeExit restore([quit_on_last_window] { QGuiApplication::setQuitOnLastWindowClosed(quit_on_last_window); });

    Pool pool;
    qml_test::ModelHarness models;
    models.psgt = &pool;
    // Joins the global pool, so no pooled read outlives the fakes.
    qml_test::ScopeExit reap([] { QThreadPool::globalInstance()->waitForDone(); });
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.createSplash();
    try {
        fe.construct();
    } catch (const std::exception& e) {
        qWarning().noquote() << "construct() threw:" << e.what();
    }
    QObject* root = fe.rootObject();
    QVERIFY2(root, "the root did not load");
    fe.attachModels(models.bundle());

    QCOMPARE(root->property("noticeTitle").toString(), QString());
    const QMetaMethod title_changed = root->metaObject()->method(root->metaObject()->indexOfSignal("noticeTitleChanged()"));
    QVERIFY(title_changed.isValid());
    QSignalSpy shown(root, title_changed);
    pool.setPool({{Entry("a", "ra")}});
    emit models.client.psgtPoolChanged(QStringLiteral("ra"), static_cast<quint8>(CT_NEW), -1);
    QVERIFY2(qml_test::PumpUntil([&] { return shown.count() > 0; }, 2s), "the notice was not shown");
    QCOMPARE(shown.count(), 1);
    QCOMPARE(root->property("noticeTitle").toString(), QStringLiteral("Multisig signature requested"));
    QCOMPARE(root->property("noticeText").toString(),
             QStringLiteral("A multisig transaction is waiting for your signature. Open the PSGT pool to review and sign it."));
}
