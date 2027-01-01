// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "polltests.h"

#include "modelharness.h"
#include "polltestutil.h"
#include "qmltestutil.h"

#include <amount.h>
#include <interfaces/voting.h>
#include <qt/bitcoinunits.h>
#include <qt/guiipcworker.h>
#include <qt/guiutil.h>
#include <qt/optionsmodel.h>
#include <qt/quick/polllistmodel.h>
#include <qt/quick/pollsadapter.h>
#include <qt/quick/pollsubmitter.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/walletopgate.h>
#include <qt/quick/walletpromptlatch.h>
#include <qt/test/modelfakes.h>
#include <qt/voting/polltablemodel.h>
#include <qt/voting/votingmodel.h>
#include <util/time.h>

#include <QAbstractItemModel>
#include <QByteArray>
#include <QDateTime>
#include <QList>
#include <QObject>
#include <QPersistentModelIndex>
#include <QSignalSpy>
#include <QSortFilterProxyModel>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QTimer>
#include <QVariant>
#include <QVariantMap>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace poll_test;

constexpr int ACTIVE = interfaces::ACTIVE;
constexpr int FINISHED = interfaces::FINISHED;

//! What a call throws once the connection to the core is gone.
const std::string LOST_CONNECTION{"IPC client method called after disconnect."};

//! An adapter over the models, with a runner that counts how each call that
//! threw was classified. The adapter's own timer does not fire within a test.
struct PollFixture
{
    PollFixture() = default;
    ~PollFixture()
    {
        latch.open = true;
        second_latch.open = true;
        QThreadPool::globalInstance()->waitForDone();
        runner.drain();
        polls.detach();
    }
    PollFixture(const PollFixture&) = delete;
    PollFixture& operator=(const PollFixture&) = delete;

    static bool IsDisconnect(const std::string& what) { return what == LOST_CONNECTION; }

    void attach() { polls.attach(harness.voting, harness.voting_manager, runner, IsDisconnect); }

    void loseSync()
    {
        harness.push([](interfaces::GuiStateSnapshot& next) { next.out_of_sync = true; });
    }

    //! The flags of the reads made so far.
    std::vector<int> reads() const
    {
        std::vector<int> flags;
        for (const auto& call : harness.voting_manager.pollTableCalls()) flags.push_back(call.flags);
        return flags;
    }
    size_t readCount() const { return harness.voting_manager.pollTableCalls().size(); }

    //! Holds the reads made from here on until `on` is opened.
    void hold(qt_test::FakeLatch& on)
    {
        on.open = false;
        harness.voting_manager.m_poll_table_latch = &on;
    }
    bool waitForReads(size_t count)
    {
        return qml_test::PumpUntil([&] { return readCount() >= count; }, qml_test::WAIT_BOUND);
    }

    qml_test::ModelHarness harness;
    qt_test::FakeLatch latch;
    qt_test::FakeLatch second_latch;
    std::atomic<int> disconnects{0};
    int failures{0};
    QmlCallRunner runner{QmlCallRunner::DisconnectPolicy{
        IsDisconnect,
        [this](const std::string&) { ++disconnects; },
        [this](std::exception_ptr) { ++failures; }}};
    PollsAdapter polls{1, std::chrono::hours(1)};
};


//! PollSubmitter over the wallet-operation gate and a locked wallet.
struct VoteFixture
{
    VoteFixture()
    {
        wallet.setPassphrase("right");
        wallet.setLockState(true, true, false);
        manager.setVoteResult({interfaces::VotingSubmitStatus::OK, "beef", ""});
        harness.pushSynced();
        gate.attach(harness.wallet_fake, runner);
        actions.attach(harness.voting, manager, harness.researcher_context, runner, PollFixture::IsDisconnect);
    }
    ~VoteFixture()
    {
        runner.drain();
        gate.detach();
        actions.detach();
    }
    VoteFixture(const VoteFixture&) = delete;
    VoteFixture& operator=(const VoteFixture&) = delete;

    quint64 vote() { return actions.vote(QStringLiteral("01"), QStringLiteral("Title"), {0, 2}); }
    quint64 create()
    {
        return actions.createPoll({{QStringLiteral("type"), 1},
                                   {QStringLiteral("title"), QStringLiteral("Title")},
                                   {QStringLiteral("days"), 21},
                                   {QStringLiteral("url"), QStringLiteral("https://example.com")}});
    }
    bool prompted(int count)
    {
        return qml_test::PumpUntil([&] { return unlock.count() >= count; }, qml_test::WAIT_BOUND) && unlock.count() == count;
    }
    bool answer(const char* text) { return gate.answerUnlock(actions.unlockId(), QString::fromLatin1(text)); }
    //! Nothing is left on the modal worker or the serial lane.
    bool settle() { return SettleCalls(worker, runner); }
    //! Pumps until `count` requests have ended and no call is left that could
    //! end one more.
    bool ended(int count)
    {
        qml_test::PumpUntil([&] { return finished.count() >= count; }, qml_test::WAIT_BOUND);
        return settle() && finished.count() == count;
    }
    PollSubmitter::Outcome outcome() const { return finished.last().at(1).value<PollSubmitter::Outcome>(); }
    QString text() const { return finished.last().at(2).toString(); }

    qml_test::ModelHarness harness{std::make_unique<qt_test::ScriptedWallet>()};
    qt_test::ScriptedWallet& wallet{static_cast<qt_test::ScriptedWallet&>(harness.wallet())};
    qt_test::QmlFakeVotingManager& manager{harness.voting_manager};
    std::atomic<int> disconnects{0};
    int failures{0};
    GuiIpcWorker worker{GuiIpcWorker::Role::Modal};
    QmlCallRunner runner{QmlCallRunner::DisconnectPolicy{
        PollFixture::IsDisconnect,
        [this](const std::string&) { ++disconnects; },
        [this](std::exception_ptr) { ++failures; }}};
    WalletPromptLatch prompt_latch;
    WalletOpGate gate{1, prompt_latch};
    PollSubmitter actions{1, gate};
    QSignalSpy unlock{&gate, &WalletOpGate::unlockRequested};
    QSignalSpy finished{&actions, &PollSubmitter::finished};
};

const QString SYNC_TEXT{QStringLiteral("Polls and voting are available once the wallet is synced.")};

} // namespace

void QmlPollTests::readsOffGuiThread()
{
    PollFixture f;
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("a1", "Active")});
    f.harness.voting_manager.setPolls(FINISHED, {Poll("f1", "Finished"), Poll("f2", "Finished too")});
    f.harness.pushSynced();
    f.attach();
    Settle();
    f.polls.setCompletedShown(true);
    f.polls.refresh();
    Settle();

    const auto calls = f.harness.voting_manager.pollTableCalls();
    QCOMPARE(calls.size(), size_t{2});
    for (const auto& call : calls) QVERIFY(call.thread != std::this_thread::get_id());
    QCOMPARE(f.reads(), (std::vector<int>{ACTIVE, FINISHED}));
    QCOMPARE(Ids(f.polls.activePolls()), QStringList({"a1"}));
    QCOMPARE(Ids(f.polls.completedPolls()).size(), 2);
    QVERIFY(Ids(f.polls.completedPolls()).contains(QStringLiteral("f2")));
}

void QmlPollTests::oneReadInFlight()
{
    PollFixture f;
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("a1", "Active")});
    f.harness.pushSynced();
    f.hold(f.latch);
    f.attach();
    QVERIFY(f.waitForReads(1));
    QVERIFY(f.polls.busy());

    emit f.harness.voting.newPollReceived();
    emit f.harness.voting.newVoteReceived(QStringLiteral("a1"));
    f.polls.tick();
    f.polls.refresh();
    emit f.harness.voting.newPollReceived();
    f.latch.open = true;
    Settle();
    QCOMPARE(f.readCount(), size_t{2});
    QVERIFY(!f.polls.busy());
    QCOMPARE(f.polls.activeCount(), 1);
}

void QmlPollTests::mappingMatchesWidgets()
{
    PollFixture f;
    interfaces::PollTableItem mapped = Poll("01", "A_title_with_marks");
    mapped.question = "What_now?";
    mapped.top_answer = "Do_nothing";
    mapped.url = "  example.com/a_b  ";
    mapped.validated = true;
    mapped.multiple_choice = true;
    mapped.additional_fields = {{"field_name", "field_value", true}, {"other", "", false}};
    mapped.choices = {{"Do_nothing", 1.5, 3}, {"Something", 0.0, 0}};
    mapped.self_voted = true;
    mapped.self_vote_responses = {{1, 5}, {0, 6}};
    interfaces::PollTableItem invalid = Poll("02", "Second");
    invalid.url = "http://example.com/";
    invalid.validated = false;
    invalid.finished = true;
    invalid.top_answer.clear();
    interfaces::PollTableItem old = Poll("03", "Third");
    old.url = "ftp://example.com/";
    old.payload_version = 2;
    const std::vector<interfaces::PollTableItem> items{mapped, invalid, old};

    f.harness.voting_manager.setPolls(ACTIVE, items);
    f.harness.pushSynced();
    const std::vector<PollItem> widgets = f.harness.voting.buildPollTable(interfaces::ACTIVE);
    QCOMPARE(widgets.size(), items.size());

    for (size_t i = 0; i < items.size(); ++i) {
        const PollItem& want = widgets[i];
        const PollRow row = PollRow::From(items[i]);
        QCOMPARE(row.id, want.m_id);
        QCOMPARE(row.version, want.m_version);
        QCOMPARE(row.type, want.m_type_str);
        QCOMPARE(row.title, want.m_title);
        QCOMPARE(row.question, want.m_question);
        QCOMPARE(row.url, want.m_url);
        QCOMPARE(QDateTime::fromSecsSinceEpoch(row.start), want.m_start_time);
        QCOMPARE(QDateTime::fromSecsSinceEpoch(row.expiration), want.m_expiration);
        QCOMPARE(row.duration, want.m_duration);
        QCOMPARE(row.weight_type, want.m_weight_type);
        QCOMPARE(row.weight_type_text, want.m_weight_type_str);
        QCOMPARE(row.top_answer, want.m_top_answer);
        QCOMPARE(row.votes, want.m_total_votes);
        QVERIFY(row.total_weight == want.m_total_weight);
        QVERIFY(row.active_weight == want.m_active_weight);
        QCOMPARE(row.percent_of_active, want.m_vote_percent_AVW);
        // Widgets holds an empty text for a poll without the rule.
        QCOMPARE(row.validated.has_value(), !want.m_validated.toString().isEmpty());
        QCOMPARE(row.validated.value_or(false), want.m_validated.toBool());
        QCOMPARE(row.finished, want.m_finished);
        QCOMPARE(row.multiple_choice, want.m_multiple_choice);
        QCOMPARE(row.fields.size(), want.m_additional_field_entries.size());
        for (size_t n = 0; n < row.fields.size(); ++n) {
            QCOMPARE(row.fields[n].name, want.m_additional_field_entries[n].m_name);
            QCOMPARE(row.fields[n].value, want.m_additional_field_entries[n].m_value);
            QCOMPARE(row.fields[n].required, want.m_additional_field_entries[n].m_required);
        }
        QCOMPARE(row.choices.size(), want.m_choices.size());
        for (size_t n = 0; n < row.choices.size(); ++n) {
            QCOMPARE(row.choices[n].label, want.m_choices[n].m_label);
            QVERIFY(row.choices[n].weight == want.m_choices[n].m_weight);
        }
        QCOMPARE(row.self_voted, want.m_self_voted);
        QCOMPARE(row.self_votes.size(), want.m_self_vote_responses.size());
        for (size_t n = 0; n < row.self_votes.size(); ++n) {
            QCOMPARE(row.self_votes[n].choice, static_cast<int>(want.m_self_vote_responses[n].m_choice_offset));
            QVERIFY(row.self_votes[n].weight == want.m_self_vote_responses[n].m_weight);
        }
    }
}

void QmlPollTests::cardRules()
{
    const auto card = [](const interfaces::PollTableItem& item, int role) {
        PollListModel model;
        model.merge({PollRow::From(item)}, {});
        return Value(&model, 0, role);
    };
    using Weight = interfaces::PollWeightType;

    // The type is shown from version 3 on.
    interfaces::PollTableItem item = Poll("01", "Title");
    QCOMPARE(card(item, PollListModel::TypeRole).toString(), QStringLiteral("Survey"));
    item.payload_version = 2;
    QCOMPARE(card(item, PollListModel::TypeRole).toString(), QString());

    // The two weight markers.
    const auto weights = [&](Weight type) {
        item.weight_type = static_cast<int>(type);
        return std::make_pair(card(item, PollListModel::BalanceRole).toBool(),
                              card(item, PollListModel::MagnitudeRole).toBool());
    };
    QVERIFY(weights(Weight::BALANCE) == std::make_pair(true, false));
    QVERIFY(weights(Weight::MAGNITUDE) == std::make_pair(false, true));
    QVERIFY(weights(Weight::BALANCE_AND_MAGNITUDE) == std::make_pair(true, true));
    QVERIFY(weights(Weight::CPID_COUNT) == std::make_pair(false, false));

    // The part of the active weight, which can be unknown.
    item.vote_percent_avw = 12.34567;
    QCOMPARE(card(item, PollListModel::PercentRole).toString(), QStringLiteral("12.3457%"));
    item.active_weight = 0;
    QCOMPARE(card(item, PollListModel::PercentRole).toString(), QString());

    // The wallet's own vote. Its weights are in units of 1/COIN, and a choice
    // the poll does not have is left out.
    QCOMPARE(card(item, PollListModel::MyVoteRole).toString(), QStringLiteral("No Vote"));
    QCOMPARE(card(item, PollListModel::MyWeightRole).toString(), QStringLiteral("N/A"));
    QCOMPARE(card(item, PollListModel::MyPercentRole).toString(), QStringLiteral("N/A"));
    item.active_weight = 4000;
    item.self_voted = true;
    item.self_vote_responses = {{0, 30 * uint64_t{COIN}}, {2, 500 * uint64_t{COIN}}, {1, 10 * uint64_t{COIN}}};
    QCOMPARE(card(item, PollListModel::MyVoteRole).toString(), QStringLiteral("Yes, No"));
    QCOMPARE(card(item, PollListModel::MyWeightRole).toString(), QStringLiteral("30, 10"));
    QCOMPARE(card(item, PollListModel::MyPercentRole).toString(), QStringLiteral("1.0000%"));
    item.active_weight = 0;
    QCOMPARE(card(item, PollListModel::MyPercentRole).toString(), QString());

    // Validated and Invalid: a poll that still runs is not called invalid.
    const auto markers = [&](std::optional<bool> validated, bool finished) {
        item.validated = validated;
        item.finished = finished;
        return std::make_pair(card(item, PollListModel::ValidRole).toBool(),
                              card(item, PollListModel::InvalidRole).toBool());
    };
    QVERIFY(markers(std::nullopt, false) == std::make_pair(false, false));
    QVERIFY(markers(std::nullopt, true) == std::make_pair(false, false));
    QVERIFY(markers(true, false) == std::make_pair(true, false));
    QVERIFY(markers(true, true) == std::make_pair(true, false));
    QVERIFY(markers(false, false) == std::make_pair(false, false));
    QVERIFY(markers(false, true) == std::make_pair(false, true));
}

void QmlPollTests::mergeKeepsPlace()
{
    PollListModel model;
    QSortFilterProxyModel view;
    view.setSourceModel(&model);
    QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
    QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
    QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
    QSignalSpy reset(&model, &QAbstractItemModel::modelReset);
    QSignalSpy view_reset(&view, &QAbstractItemModel::modelReset);
    const auto rows = [](const std::vector<interfaces::PollTableItem>& items) {
        std::vector<PollRow> out;
        for (const interfaces::PollTableItem& item : items) out.push_back(PollRow::From(item));
        return out;
    };

    model.merge(rows({Poll("a", "A"), Poll("b", "B"), Poll("c", "C")}), {});
    QCOMPARE(inserted.count(), 3);
    const QPersistentModelIndex b(model.index(1));
    const QPersistentModelIndex b_in_view(view.index(1, 0));

    // One goes, one changes, one comes, and B stays.
    interfaces::PollTableItem changed_c = Poll("c", "C");
    changed_c.total_votes = 5;
    model.merge(rows({Poll("b", "B"), changed_c, Poll("d", "D")}), {});
    QCOMPARE(removed.count(), 1);
    QCOMPARE(inserted.count(), 4);
    QCOMPARE(changed.count(), 2);
    QCOMPARE(ValueOf(&model, QStringLiteral("c"), PollListModel::VotesRole).toString(), QStringLiteral("5"));
    QCOMPARE(b.data(PollListModel::IdRole).toString(), QStringLiteral("b"));
    QCOMPARE(b_in_view.data(PollListModel::IdRole).toString(), QStringLiteral("b"));

    model.merge(rows({Poll("b", "B")}), {});
    QCOMPARE(removed.count(), 3);
    QCOMPARE(inserted.count(), 4);
    QCOMPARE(changed.count(), 3);
    QCOMPARE(Ids(&model), QStringList({"b"}));
    QVERIFY(b.isValid());
    QVERIFY(b_in_view.isValid());
    QCOMPARE(reset.count(), 0);
    QCOMPARE(view_reset.count(), 0);
}

void QmlPollTests::staleMarker()
{
    PollFixture f;
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("a", "A"), Poll("b", "B")});
    f.harness.pushSynced();
    f.attach();
    Settle();
    const auto stale = [&f](const char* id) {
        return ValueOf(f.polls.activePolls(), QString::fromLatin1(id), PollListModel::StaleRole).toBool();
    };
    QCOMPARE(f.polls.activeCount(), 2);
    QVERIFY(!stale("a"));
    QVERIFY(!stale("b"));

    // The vote marks its poll until the read it causes is delivered.
    f.hold(f.latch);
    emit f.harness.voting.newVoteReceived(QStringLiteral("b"));
    QVERIFY(!stale("a"));
    QVERIFY(stale("b"));
    f.latch.open = true;
    Settle();
    QVERIFY(!stale("b"));

    // A read that was on its way when the vote came may not have counted it.
    f.hold(f.latch);
    const size_t before = f.readCount();
    f.polls.tick();
    QVERIFY(f.waitForReads(before + 1));
    emit f.harness.voting.newVoteReceived(QStringLiteral("b"));
    f.hold(f.second_latch);
    f.latch.open = true;
    // The second read starts at the delivery of the first.
    QVERIFY(f.waitForReads(before + 2));
    QVERIFY(!stale("a"));
    QVERIFY(stale("b"));
    f.second_latch.open = true;
    Settle();
    QVERIFY(!stale("b"));

    // The same for a poll that this read is the first to find.
    f.hold(f.latch);
    const size_t held = f.readCount();
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("a", "A"), Poll("b", "B"), Poll("c", "C")});
    f.polls.tick();
    QVERIFY(f.waitForReads(held + 1));
    emit f.harness.voting.newVoteReceived(QStringLiteral("c"));
    f.hold(f.second_latch);
    f.latch.open = true;
    QVERIFY(f.waitForReads(held + 2));
    QCOMPARE(f.polls.activeCount(), 3);
    QVERIFY(stale("c"));
    f.second_latch.open = true;
    Settle();
    QVERIFY(!stale("c"));
}

void QmlPollTests::countdown()
{
    constexpr qint64 END = 1800000000;
    constexpr qint64 THREE_DAYS = 3 * 24 * 60 * 60;
    qint64 now = END - 10 * THREE_DAYS;
    PollFixture f;
    f.polls.setClock([&now] { return now; });
    interfaces::PollTableItem finished = Poll("f", "Finished by the core", END + 100);
    finished.finished = true;
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("a", "A", END), finished});
    f.harness.pushSynced();
    f.attach();
    Settle();
    QCOMPARE(f.polls.activeCount(), 2);

    const auto value = [&f](const char* id, int role) {
        return ValueOf(f.polls.activePolls(), QString::fromLatin1(id), role);
    };
    // The tick tells the time by itself: nothing has been read again when it
    // returns.
    const auto at = [&](qint64 time) {
        now = time;
        f.polls.tick();
    };
    const auto remaining = [](qint64 secs) {
        return QObject::tr("%1 remaining.").arg(GUIUtil::formatNiceTimeOffset(secs));
    };

    // The first read shows the time left, before any tick.
    QCOMPARE(value("a", PollListModel::RemainingRole).toString(), remaining(10 * THREE_DAYS));

    QSignalSpy told(f.polls.activePolls(), &QAbstractItemModel::dataChanged);
    at(END - THREE_DAYS - 1);
    // The cards show nothing new unless the list says what changed.
    QVERIFY(!told.isEmpty());
    const QList<int> roles = told.at(0).at(2).value<QList<int>>();
    for (const int role : {PollListModel::RemainingRole, PollListModel::UrgentRole, PollListModel::CanVoteRole}) {
        QVERIFY(roles.contains(role));
    }
    QCOMPARE(value("a", PollListModel::RemainingRole).toString(), remaining(THREE_DAYS + 1));
    QVERIFY(!value("a", PollListModel::UrgentRole).toBool());
    QVERIFY(value("a", PollListModel::CanVoteRole).toBool());

    // Three days are not yet urgent, as in Widgets.
    at(END - THREE_DAYS);
    QVERIFY(!value("a", PollListModel::UrgentRole).toBool());

    at(END - THREE_DAYS + 1);
    QCOMPARE(value("a", PollListModel::RemainingRole).toString(), remaining(THREE_DAYS - 1));
    QVERIFY(value("a", PollListModel::UrgentRole).toBool());

    at(END - 1);
    QCOMPARE(value("a", PollListModel::RemainingRole).toString(), remaining(1));
    QVERIFY(value("a", PollListModel::CanVoteRole).toBool());

    // The last second still counts, as in Widgets.
    at(END);
    QVERIFY(value("a", PollListModel::CanVoteRole).toBool());

    at(END + 1);
    QCOMPARE(value("a", PollListModel::RemainingRole).toString(), QStringLiteral("Voting finished."));
    QVERIFY(!value("a", PollListModel::UrgentRole).toBool());
    QVERIFY(!value("a", PollListModel::CanVoteRole).toBool());

    // The core's word counts before the clock's.
    QCOMPARE(value("f", PollListModel::RemainingRole).toString(), QStringLiteral("Voting finished."));
    QVERIFY(!value("f", PollListModel::CanVoteRole).toBool());
}

void QmlPollTests::searchAndSort()
{
    const auto poll = [](const char* id, const char* title, int64_t end, const char* type, uint32_t days,
                         const char* weight_type, uint32_t votes, uint64_t weight, double percent,
                         std::optional<bool> validated, const char* answer) {
        interfaces::PollTableItem item = Poll(id, title, FAR_END + end);
        item.question = "What about alpha?";
        item.type_str = type;
        item.duration_days = days;
        item.weight_type_str = weight_type;
        item.total_votes = votes;
        item.total_weight = weight;
        item.vote_percent_avw = percent;
        item.validated = validated;
        item.top_answer = answer;
        return item;
    };
    const std::vector<interfaces::PollTableItem> items{
        poll("1", "Beta", 300, "Survey", 30, "Balance", 10, 100, 2.5, true, "Yes"),
        poll("2", "alpha", 200, "Project", 100, "Magnitude+Balance", 9, 10, 10.0, std::nullopt, "no"),
        poll("3", "Gamma", 100, "Community", 9, "Magnitude", 100, 9, 1.0, false, "Abstain"),
    };

    PollFixture f;
    f.harness.voting_manager.setPolls(ACTIVE, items);
    f.harness.pushSynced();
    f.attach();
    Settle();
    const auto ids = [&f] { return Ids(f.polls.activePolls()).join(QString()); };

    // Soonest end first, until the user chooses.
    QCOMPARE(f.polls.sortColumn(), static_cast<int>(PollListModel::Expiration));
    QVERIFY(f.polls.sortAscending());
    QCOMPARE(ids(), QStringLiteral("321"));

    const std::vector<std::pair<int, QString>> orders{
        {PollListModel::Title, QStringLiteral("213")},
        {PollListModel::PollType, QStringLiteral("321")},
        {PollListModel::Duration, QStringLiteral("312")},
        {PollListModel::Expiration, QStringLiteral("321")},
        {PollListModel::WeightType, QStringLiteral("132")},
        {PollListModel::TotalVotes, QStringLiteral("213")},
        {PollListModel::TotalWeight, QStringLiteral("321")},
        {PollListModel::PercentOfActive, QStringLiteral("312")},
        {PollListModel::Validated, QStringLiteral("231")},
        {PollListModel::TopAnswer, QStringLiteral("321")},
    };
    for (const auto& [column, ascending] : orders) {
        const QByteArray name = PollListModel::columnNames().at(column).toUtf8();
        f.polls.chooseSort(column);
        QCOMPARE(f.polls.sortColumn(), column);
        QVERIFY2(f.polls.sortAscending(), name.constData());
        QVERIFY2(ids() == ascending, (name + ": " + ids().toUtf8()).constData());
        // Chosen again, it turns round.
        f.polls.chooseSort(column);
        QVERIFY2(!f.polls.sortAscending(), name.constData());
        QString reversed = ascending;
        std::reverse(reversed.begin(), reversed.end());
        QVERIFY2(ids() == reversed, (name + ", reversed: " + ids().toUtf8()).constData());
    }

    // Stale results: the poll voted on last, while its read is held.
    f.hold(f.latch);
    emit f.harness.voting.newVoteReceived(QStringLiteral("2"));
    f.polls.chooseSort(PollListModel::StaleResults);
    QVERIFY2(ids().endsWith(QLatin1Char('2')), qPrintable(ids()));
    f.polls.chooseSort(PollListModel::StaleResults);
    QVERIFY2(ids().startsWith(QLatin1Char('2')), qPrintable(ids()));
    f.latch.open = true;
    Settle();

    // No such column.
    f.polls.chooseSort(PollListModel::ColumnCount);
    f.polls.chooseSort(-1);
    QCOMPARE(f.polls.sortColumn(), static_cast<int>(PollListModel::StaleResults));

    // Titles only, in any case; the count is of all polls.
    f.polls.setSearchText(QStringLiteral("ALPHA"));
    QCOMPARE(ids(), QStringLiteral("2"));
    QCOMPARE(f.polls.activeCount(), 3);
    f.polls.setSearchText(QString());
    QCOMPARE(ids().size(), 3);
}

void QmlPollTests::unavailable()
{
    PollFixture f;
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("a", "A")});
    f.attach();
    f.polls.refresh();
    f.polls.tick();
    Settle();
    QVERIFY(!f.polls.available());
    QCOMPARE(f.readCount(), size_t{0});
    QCOMPARE(f.polls.activePolls()->rowCount(), 0);
    QCOMPARE(f.polls.activeCount(), -1);

    // The sync makes them available, and that alone reads them once.
    f.harness.pushSynced();
    Settle();
    QVERIFY(f.polls.available());
    QCOMPARE(f.reads(), (std::vector<int>{ACTIVE}));
    QCOMPARE(f.polls.activeCount(), 1);

    // The sync is lost during a read: the list stays as it was.
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("a", "A"), Poll("b", "B")});
    QSignalSpy inserted(f.polls.activePolls(), &QAbstractItemModel::rowsInserted);
    f.hold(f.latch);
    f.polls.tick();
    QVERIFY(f.waitForReads(2));
    f.loseSync();
    QVERIFY(!f.polls.available());
    QCOMPARE(Ids(f.polls.activePolls()), QStringList{QStringLiteral("a")});
    f.latch.open = true;
    Settle();
    QCOMPARE(inserted.count(), 0);
    QCOMPARE(f.polls.activeCount(), 1);
    QCOMPARE(f.readCount(), size_t{2});

    f.harness.pushSynced();
    Settle();
    QCOMPARE(f.readCount(), size_t{3});
    QCOMPARE(f.polls.activeCount(), 2);

    // Lost and back within one read: one more read, and the polls appear.
    f.hold(f.latch);
    f.polls.tick();
    QVERIFY(f.waitForReads(4));
    f.loseSync();
    f.harness.pushSynced();
    f.latch.open = true;
    Settle();
    QCOMPARE(f.readCount(), size_t{5});
    QCOMPARE(f.polls.activeCount(), 2);
}

void QmlPollTests::completedWaits()
{
    PollFixture f;
    f.harness.voting_manager.setPolls(FINISHED, {Poll("f", "F")});
    f.harness.pushSynced();
    f.attach();
    Settle();
    QCOMPARE(f.reads(), (std::vector<int>{ACTIVE}));

    f.polls.setCompletedShown(true);
    Settle();
    QCOMPARE(f.reads(), (std::vector<int>{ACTIVE}));
    QCOMPARE(f.polls.completedCount(), -1);

    // Every automatic trigger reads the active polls, whatever is on show.
    const std::vector<std::function<void()>> triggers{
        [&f] { emit f.harness.voting.newPollReceived(); },
        [&f] { emit f.harness.voting.newVoteReceived(QStringLiteral("f")); },
        [&f] { f.polls.tick(); },
        [&f] {
            f.loseSync();
            f.harness.pushSynced();
        },
    };
    std::vector<int> expected{ACTIVE};
    for (const auto& trigger : triggers) {
        trigger();
        Settle();
        expected.push_back(ACTIVE);
        QCOMPARE(f.reads(), expected);
    }

    f.polls.refresh();
    Settle();
    expected.push_back(FINISHED);
    QCOMPARE(f.reads(), expected);
    QCOMPARE(f.polls.completedCount(), 1);
}

// What the active list does, the completed one does too.
void QmlPollTests::completedList()
{
    PollFixture f;
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("3", "Other"), Poll("4", "al.so")});
    f.harness.voting_manager.setPolls(FINISHED, {Poll("1", "Beta"), Poll("2", "al.pha")});
    f.harness.pushSynced();
    f.attach();
    Settle();
    f.polls.setCompletedShown(true);
    f.polls.refresh();
    Settle();
    const auto ids = [](const QAbstractItemModel* list) { return Ids(list).join(QString()); };
    const auto stale = [&f](const char* id) {
        return ValueOf(f.polls.completedPolls(), QString::fromLatin1(id), PollListModel::StaleRole).toBool();
    };

    f.polls.chooseSort(PollListModel::Title);
    QCOMPARE(ids(f.polls.completedPolls()), QStringLiteral("21"));
    f.polls.chooseSort(PollListModel::Title);
    QCOMPARE(ids(f.polls.completedPolls()), QStringLiteral("12"));

    // The search is for the text itself, in both lists.
    f.polls.setSearchText(QStringLiteral("AL.P"));
    QCOMPARE(ids(f.polls.completedPolls()), QStringLiteral("2"));
    QCOMPARE(ids(f.polls.activePolls()), QString());
    f.polls.setSearchText(QStringLiteral("."));
    QCOMPARE(ids(f.polls.completedPolls()), QStringLiteral("2"));
    QCOMPARE(ids(f.polls.activePolls()), QStringLiteral("4"));
    f.polls.setSearchText(QString());

    // Only Refresh reads the vote's result.
    emit f.harness.voting.newVoteReceived(QStringLiteral("1"));
    Settle();
    QVERIFY(stale("1"));
    QVERIFY(!stale("2"));
    f.polls.refresh();
    Settle();
    QVERIFY(!stale("1"));

    // A vote during that read may have come too late for it.
    f.hold(f.latch);
    const size_t before = f.readCount();
    f.polls.refresh();
    QVERIFY(f.waitForReads(before + 1));
    emit f.harness.voting.newVoteReceived(QStringLiteral("2"));
    f.latch.open = true;
    Settle();
    QVERIFY(stale("2"));
    f.polls.refresh();
    Settle();
    QVERIFY(!stale("2"));

    // They stay while the wallet has no sync, and need no Refresh afterwards.
    f.loseSync();
    QCOMPARE(f.polls.completedPolls()->rowCount(), 2);
    f.harness.pushSynced();
    Settle();
    QCOMPARE(f.polls.completedPolls()->rowCount(), 2);
    QCOMPARE(f.polls.completedCount(), 2);
}

// The timer reads again and again while attached, and nothing does afterwards.
void QmlPollTests::timerReads()
{
    PollFixture f;
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("a", "A")});
    f.harness.pushSynced();
    int asked{0};
    PollsAdapter polls{1, 20ms};
    qml_test::ScopeExit stop([&] {
        polls.detach();
        QThreadPool::globalInstance()->waitForDone();
        f.runner.drain();
    });
    polls.attach(f.harness.voting, f.harness.voting_manager, f.runner, PollFixture::IsDisconnect);
    QVERIFY(f.waitForReads(4));

    polls.detach();
    QThreadPool::globalInstance()->waitForDone();
    const size_t reads = f.readCount();
    emit f.harness.voting.newPollReceived();
    emit f.harness.voting.newVoteReceived(QStringLiteral("a"));
    polls.refresh();
    polls.tick();
    // Each tick asks for the time. A timer started now with twice the adapter's
    // span fires after the adapter's would have, had it been left running.
    polls.setClock([&asked] { ++asked; return qint64{0}; });
    bool passed = false;
    QTimer::singleShot(40ms, Qt::PreciseTimer, &f.polls, [&passed] { passed = true; });
    QVERIFY(qml_test::PumpUntil([&passed] { return passed; }, qml_test::WAIT_BOUND));
    Settle();
    QCOMPARE(asked, 0);
    QCOMPARE(f.readCount(), reads);
}

void QmlPollTests::detachDropsRead()
{
    PollFixture f;
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("a", "A")});
    f.harness.pushSynced();
    f.attach();
    Settle();

    QSignalSpy counts(&f.polls, &PollsAdapter::countsChanged);
    QSignalSpy busy(&f.polls, &PollsAdapter::busyChanged);
    QSignalSpy inserted(f.polls.activePolls(), &QAbstractItemModel::rowsInserted);

    // Detached and attached again while a read is held: the new attach starts
    // empty and takes nothing from that read.
    f.hold(f.latch);
    const size_t before = f.readCount();
    f.polls.tick();
    QVERIFY(f.waitForReads(before + 1));
    f.polls.detach();
    f.hold(f.second_latch);
    f.attach();
    QCOMPARE(f.polls.activeCount(), -1);
    QVERIFY(f.polls.busy());
    QVERIFY(f.waitForReads(before + 2));
    counts.clear();
    busy.clear();
    inserted.clear();
    f.latch.open = true;
    // Only the second read, which is held, is left on the pool: the first has
    // ended, and what it delivers is queued.
    QVERIFY(qml_test::PumpUntil([] { return QThreadPool::globalInstance()->activeThreadCount() == 1; }, qml_test::WAIT_BOUND));
    qml_test::PumpFor(10ms);
    QCOMPARE(counts.count(), 0);
    QCOMPARE(busy.count(), 0);
    QCOMPARE(inserted.count(), 0);
    f.second_latch.open = true;
    Settle();
    QCOMPARE(f.polls.activeCount(), 1);
    QVERIFY(!f.polls.busy());

    // Nothing is left of the first attach: a new poll causes one read.
    const size_t settled = f.readCount();
    emit f.harness.voting.newPollReceived();
    Settle();
    QCOMPARE(f.readCount(), settled + 1);
}

// A poll that ended is still in the active list, as it was last read there,
// when Refresh finds it among the completed ones. Its card on the completed tab
// and the window that card opens show the same result.
void QmlPollTests::detailsOfAnEndedPoll()
{
    PollFixture f;
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("a", "A")});
    f.harness.pushSynced();
    f.attach();
    Settle();

    interfaces::PollTableItem ended = Poll("a", "A");
    ended.finished = true;
    ended.top_answer = "No";
    ended.total_weight = 5000;
    ended.choices = {{"Yes", 3.0, 750}, {"No", 9.0, 4250}};
    f.harness.voting_manager.setPolls(ACTIVE, {});
    f.harness.voting_manager.setPolls(FINISHED, {ended});
    f.polls.setCompletedShown(true);
    f.polls.refresh();
    Settle();

    QCOMPARE(ValueOf(f.polls.completedPolls(), QStringLiteral("a"), PollListModel::TopAnswerRole).toString(),
             QStringLiteral("No"));
    const QVariantMap details = f.polls.snapshot(QStringLiteral("a"));
    QCOMPARE(details.value(QStringLiteral("topAnswer")).toString(), QStringLiteral("No"));
    const QVariantMap most = details.value(QStringLiteral("choices")).toList().value(0).toMap();
    QCOMPARE(most.value(QStringLiteral("weightText")).toString(), QStringLiteral("4250"));

    // The active tab still shows it as it was read there.
    f.polls.setCompletedShown(false);
    QCOMPARE(ValueOf(f.polls.activePolls(), QStringLiteral("a"), PollListModel::TopAnswerRole).toString(),
             QStringLiteral("Yes"));
    QCOMPARE(f.polls.snapshot(QStringLiteral("a")).value(QStringLiteral("topAnswer")).toString(), QStringLiteral("Yes"));
}

void QmlPollTests::lostConnection()
{
    PollFixture f;
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("a", "A")});
    f.harness.pushSynced();
    f.attach();
    Settle();

    f.harness.voting_manager.setPollTableHook([] { throw std::runtime_error(LOST_CONNECTION); });
    f.polls.tick();
    Settle();
    QCOMPARE(f.disconnects.load(), 1);
    QCOMPARE(f.failures, 0);
    QCOMPARE(Ids(f.polls.activePolls()), QStringList({"a"}));
}

void QmlPollTests::readFailureKeepsList()
{
    const std::vector<std::function<void()>> throwers{
        [] { throw std::runtime_error("disk error"); },
        [] { throw 1; },
    };
    PollFixture f;
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("a", "A")});
    f.harness.pushSynced();
    f.attach();
    Settle();
    for (const auto& thrower : throwers) {
        f.harness.voting_manager.setPollTableHook(thrower);
        const size_t before = f.readCount();
        f.polls.tick();
        Settle();
        QCOMPARE(f.readCount(), before + 1);
        QCOMPARE(f.failures, 0);
        QCOMPARE(f.disconnects.load(), 0);
        QCOMPARE(Ids(f.polls.activePolls()), QStringList({"a"}));
        QVERIFY(!f.polls.busy());

        f.harness.voting_manager.setPollTableHook({});
        f.polls.tick();
        Settle();
        QCOMPARE(f.readCount(), before + 2);
    }
}

void QmlPollTests::rowText()
{
    interfaces::PollTableItem old = Poll("02", "Old one");
    old.payload_version = 2;
    interfaces::PollTableItem unanswered = Poll("03", "Unanswered 100%1");
    unanswered.top_answer.clear();
    PollFixture f;
    f.harness.voting_manager.setPolls(ACTIVE, {Poll("01", "New one"), old, unanswered});
    f.harness.pushSynced();
    f.attach();
    Settle();

    // The Widgets table's summary of each row, by title.
    PollTableModel table;
    table.setModel(&f.harness.voting);
    table.setPollFilterFlags(interfaces::ACTIVE);
    table.refresh();
    QVERIFY(qml_test::PumpUntil([&table] { return table.rowCount() == 3; }, qml_test::WAIT_BOUND));
    std::map<QString, QString> widgets;
    for (int row = 0; row < 3; ++row) {
        const QModelIndex index = table.index(row, PollTableModel::Title);
        widgets[index.data().toString()] = index.data(Qt::AccessibleTextRole).toString();
    }
    table.setModel(nullptr);

    for (int row = 0; row < 3; ++row) {
        const QString title = Value(f.polls.activePolls(), row, PollListModel::TitleRole).toString();
        const QString text = Value(f.polls.activePolls(), row, PollListModel::AccessibleTextRole).toString();
        QVERIFY2(text.contains(title), qPrintable(text));
        QCOMPARE(text, widgets[title]);
    }
}

void QmlPollTests::voteAsksFirst()
{
    using Method = qt_test::ScriptedWallet::Method;
    VoteFixture f;
    std::optional<CapabilityKind> held;
    f.manager.setVoteHook([&] {
        held = f.wallet.capability();
        f.wallet.recordOp();
    });
    QSignalSpy refused(&f.gate, &WalletOpGate::unlockFailed);

    const quint64 id = f.vote();
    QVERIFY(id != 0);
    QCOMPARE(f.actions.requestId(), id);
    QVERIFY(f.prompted(1));
    QCOMPARE(f.unlock.at(0).at(0).toULongLong(), f.actions.unlockId());
    QVERIFY(f.answer("wrong"));
    QVERIFY(qml_test::PumpUntil([&] { return refused.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(f.settle());
    QCOMPARE(f.manager.voteCalls().size(), size_t{0});
    QVERIFY(f.answer("right"));
    QVERIFY(f.ended(1));
    QCOMPARE(f.finished.at(0).at(0).toULongLong(), id);
    QCOMPARE(f.outcome(), PollSubmitter::Sent);
    QCOMPARE(f.actions.requestId(), quint64{0});

    const auto calls = f.manager.voteCalls();
    QCOMPARE(calls.size(), size_t{1});
    QCOMPARE(calls[0].poll_txid, std::string("01"));
    QVERIFY(calls[0].choice_offsets == (std::vector<uint8_t>{0, 2}));

    // The capability covers the call, is one for a contract, and has ended.
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.endCalls() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(held == CapabilityKind::Contract);
    QVERIFY(!f.wallet.capability());
    std::vector<Method> order;
    for (const auto& call : f.wallet.log()) {
        if (call.method == Method::BeginElevation) QVERIFY(call.kind == CapabilityKind::Contract);
        if (call.method == Method::EndElevation) QVERIFY(call.thread == calls[0].thread);
        if (call.method != Method::GetLockState) order.push_back(call.method);
    }
    QVERIFY(order == (std::vector<Method>{Method::BeginElevation, Method::BeginElevation, Method::Op,
                                          Method::EndElevation}));
    QVERIFY(calls[0].thread != std::this_thread::get_id());
}

void QmlPollTests::voteOutcomes()
{
    using Status = interfaces::VotingSubmitStatus;
    VoteFixture f;
    f.wallet.setLockState(false, false, false);
    struct Case
    {
        interfaces::VotingSubmitResult result;
        PollSubmitter::Outcome outcome;
        QString text;
        QString txid;
    };
    const std::vector<Case> cases{
        {{Status::OK, "beef", ""}, PollSubmitter::Sent, QString(), QStringLiteral("beef")},
        {{Status::POLL_NOT_FOUND, "", ""}, PollSubmitter::Failed, QStringLiteral("Poll not found."), QString()},
        {{Status::POLL_LOAD_FAILED, "", ""}, PollSubmitter::Failed, QStringLiteral("Failed to load poll from disk"),
         QString()},
        {{Status::FAILED, "", "No weight."}, PollSubmitter::Failed, QStringLiteral("No weight."), QString()},
    };
    int count = 0;
    for (const Case& want : cases) {
        f.manager.setVoteResult(want.result);
        QVERIFY(f.vote() != 0);
        QVERIFY(f.ended(++count));
        QCOMPARE(f.outcome(), want.outcome);
        QCOMPARE(f.text(), want.text);
        QCOMPARE(f.finished.last().at(3).toString(), want.txid);
    }
    QCOMPARE(f.unlock.count(), 0);
    const size_t sent = f.manager.voteCalls().size();
    QCOMPARE(sent, cases.size());

    // No such answer, or none.
    QCOMPARE(f.actions.vote(QStringLiteral("01"), QString(), {}), quint64{0});
    QCOMPARE(f.actions.vote(QStringLiteral("01"), QString(), {256}), quint64{0});
    QCOMPARE(f.actions.vote(QStringLiteral("01"), QString(), {-1}), quint64{0});

    // A cancelled prompt.
    f.wallet.setLockState(true, true, false);
    QVERIFY(f.vote() != 0);
    QVERIFY(f.prompted(1));
    // A second vote does not disturb the first.
    const quint64 second = f.vote();
    QVERIFY(f.ended(++count));
    QCOMPARE(f.finished.last().at(0).toULongLong(), second);
    QCOMPARE(f.outcome(), PollSubmitter::Busy);
    // Nor does the close of the second one's window.
    f.actions.windowClosed(second);
    qml_test::PumpFor(30ms);
    QVERIFY(f.actions.requestId() != 0);
    QVERIFY(f.gate.cancelUnlock(f.actions.unlockId()));
    QVERIFY(f.ended(++count));
    QCOMPARE(f.outcome(), PollSubmitter::Aborted);
    QCOMPARE(f.text(), QString());

    // Another prompt of the module holds the latch.
    QVERIFY(f.prompt_latch.tryAcquire(WalletPromptLatch::Owner::Security));
    QVERIFY(f.vote() != 0);
    QCOMPARE(f.finished.count(), count);
    QVERIFY(f.ended(++count));
    QCOMPARE(f.outcome(), PollSubmitter::Busy);
    QVERIFY(!f.text().isEmpty());
    QCOMPARE(f.actions.requestId(), quint64{0});
    f.prompt_latch.release(WalletPromptLatch::Owner::Security);
    QCOMPARE(f.manager.voteCalls().size(), sent);
}

void QmlPollTests::lockedAgain()
{
    VoteFixture f;
    const std::string locked = "Please unlock the wallet.";
    f.manager.setVoteResult({interfaces::VotingSubmitStatus::FAILED, "", locked});
    for (int round = 1; round <= 2; ++round) {
        QVERIFY(f.vote() != 0);
        QVERIFY(f.prompted(round));
        QVERIFY(f.answer("right"));
        QVERIFY(f.ended(round));
        QCOMPARE(f.outcome(), PollSubmitter::Failed);
        QCOMPARE(f.text(), QString::fromStdString(locked));
        // Nothing is sent again, and nothing asked, until the next press.
        QCOMPARE(f.manager.voteCalls().size(), static_cast<size_t>(round));
        QCOMPARE(f.unlock.count(), round);
    }
}

void QmlPollTests::syncLostBeforeSubmit()
{
    VoteFixture f;
    QVERIFY(f.vote() != 0);
    QVERIFY(f.prompted(1));
    f.harness.push([](interfaces::GuiStateSnapshot& next) { next.out_of_sync = true; });
    QVERIFY(f.answer("right"));
    QVERIFY(f.ended(1));
    QCOMPARE(f.manager.voteCalls().size(), size_t{0});
    QCOMPARE(f.outcome(), PollSubmitter::Failed);
    QCOMPARE(f.text(), SYNC_TEXT);
    QVERIFY(qml_test::PumpUntil([&] { return f.wallet.endCalls() == 1; }, qml_test::WAIT_BOUND));

    // Not available at the press: the wallet is not asked either.
    QSignalSpy gate_used(&f.gate, &WalletOpGate::busyChanged);
    QVERIFY(f.vote() != 0);
    QVERIFY(f.ended(2));
    QCOMPARE(gate_used.count(), 0);
    QCOMPARE(f.unlock.count(), 1);
    QCOMPARE(f.manager.voteCalls().size(), size_t{0});
    QCOMPARE(f.outcome(), PollSubmitter::Failed);
    QCOMPARE(f.text(), SYNC_TEXT);
}

void QmlPollTests::lostDuringSend()
{
    VoteFixture f;
    f.wallet.setLockState(false, false, false);
    f.manager.setVoteHook([] { throw std::runtime_error(LOST_CONNECTION); });
    QSignalSpy after_close(&f.actions, &PollSubmitter::resultAfterClose);
    const quint64 id = f.vote();
    QVERIFY(id != 0);
    QVERIFY(qml_test::PumpUntil([&] { return f.disconnects.load() == 1; }, qml_test::WAIT_BOUND));
    f.actions.windowClosed(id);
    QVERIFY(f.settle());
    // The vote may have been sent, so nothing says that it failed.
    QCOMPARE(f.finished.count(), 0);
    QCOMPARE(after_close.count(), 0);
    QCOMPARE(f.manager.voteCalls().size(), size_t{1});
    QCOMPARE(f.failures, 0);
}

void QmlPollTests::feeBeforeSubmit()
{
    qt_test::FakeLatch latch;
    VoteFixture f;
    qml_test::ScopeExit open([&] { latch.open = true; });
    f.manager.setPollResult({interfaces::VotingSubmitStatus::OK, "beef", ""});
    f.manager.m_poll_fee = 50 * COIN;
    f.manager.m_fee_latch = &latch;
    QSignalSpy asked(&f.actions, &PollSubmitter::feeConfirmationRequested);
    QSignalSpy gate_used(&f.gate, &WalletOpGate::busyChanged);
    const auto fee_read = [&](int count) {
        return qml_test::PumpUntil([&] { return f.manager.m_fee_calls == count; }, qml_test::WAIT_BOUND);
    };
    const auto was_asked = [&](int count) {
        qml_test::PumpUntil([&] { return asked.count() >= count; }, qml_test::WAIT_BOUND);
        return asked.count() == count;
    };
    const auto submits = [&] { return static_cast<int>(f.manager.pollCalls().size()); };

    // The fee, then the question; "No" ends it there.
    const quint64 refused = f.create();
    QVERIFY(refused != 0);
    QCOMPARE(f.actions.requestId(), refused);
    QVERIFY(fee_read(1));
    qml_test::PumpFor(30ms);
    QCOMPARE(asked.count(), 0);
    QVERIFY(!f.actions.confirmFee(refused, true));
    latch.open = true;
    QVERIFY(was_asked(1));
    QCOMPARE(asked.at(0).at(0).toULongLong(), refused);
    QCOMPARE(asked.at(0).at(1).toString(), QStringLiteral("Create Poll"));
    const QString text = asked.at(0).at(2).toString();
    QVERIFY2(text.contains(BitcoinUnits::formatWithUnit(BitcoinUnits::BTC, 50 * COIN)), qPrintable(text));
    QVERIFY(f.settle());
    QCOMPARE(submits(), 0);
    QVERIFY(f.actions.confirmFee(refused, false));
    QVERIFY(f.ended(1));
    QCOMPARE(f.outcome(), PollSubmitter::Aborted);
    QCOMPARE(submits(), 0);
    QCOMPARE(gate_used.count(), 0);

    // "Yes" asks for the wallet, and then sends once.
    const quint64 sent = f.create();
    QVERIFY(was_asked(2));
    QCOMPARE(gate_used.count(), 0);
    QVERIFY(f.actions.confirmFee(sent, true));
    QVERIFY(!f.actions.confirmFee(sent, true));
    QVERIFY(f.prompted(1));
    QVERIFY(f.settle());
    QCOMPARE(submits(), 0);
    QVERIFY(f.answer("right"));
    QVERIFY(f.ended(2));
    QCOMPARE(f.outcome(), PollSubmitter::Sent);
    QCOMPARE(f.finished.last().at(3).toString(), QStringLiteral("beef"));
    QCOMPARE(submits(), 1);
    QVERIFY(f.manager.pollCalls()[0].thread != std::this_thread::get_id());
    const int gate_uses = gate_used.count();

    // The window is closed while the fee is read: a second request starts at
    // once, and only its own fee is asked about.
    latch.open = false;
    const quint64 closed = f.create();
    QVERIFY(fee_read(3));
    f.actions.windowClosed(closed);
    QCOMPARE(f.finished.count(), 3);
    QCOMPARE(f.outcome(), PollSubmitter::Aborted);
    const quint64 second = f.create();
    QCOMPARE(f.actions.requestId(), second);
    latch.open = true;
    QVERIFY(was_asked(3));
    QCOMPARE(asked.at(2).at(0).toULongLong(), second);

    // And at the question.
    f.actions.windowClosed(second);
    QVERIFY(f.ended(4));
    QCOMPARE(f.outcome(), PollSubmitter::Aborted);
    QVERIFY(!f.actions.confirmFee(second, true));
    QCOMPARE(gate_used.count(), gate_uses);
    QCOMPARE(submits(), 1);

    // Another prompt takes the latch between the question and "Yes".
    const quint64 busy = f.create();
    QVERIFY(was_asked(4));
    QVERIFY(f.prompt_latch.tryAcquire(WalletPromptLatch::Owner::Security));
    QVERIFY(f.actions.confirmFee(busy, true));
    QVERIFY(f.ended(5));
    QCOMPARE(f.outcome(), PollSubmitter::Busy);
    QVERIFY(!f.text().isEmpty());
    QCOMPARE(f.actions.requestId(), quint64{0});
    f.prompt_latch.release(WalletPromptLatch::Owner::Security);
    const quint64 again = f.create();
    QVERIFY(was_asked(5));
    QVERIFY(f.actions.confirmFee(again, true));
    QVERIFY(f.prompted(2));
    QVERIFY(f.answer("right"));
    QVERIFY(f.ended(6));
    QCOMPARE(f.outcome(), PollSubmitter::Sent);
    QCOMPARE(submits(), 2);

    // A fee that cannot be read is not asked about.
    f.manager.setPollFormHook([] { throw std::runtime_error("x"); });
    QVERIFY(f.create() != 0);
    QVERIFY(f.ended(7));
    QCOMPARE(f.outcome(), PollSubmitter::Failed);
    QVERIFY(!f.text().isEmpty());
    QCOMPARE(f.failures, 0);
    f.manager.setPollFormHook({});

    // Not available at the press: the fee is not read either.
    const int fees = f.manager.m_fee_calls;
    f.harness.push([](interfaces::GuiStateSnapshot& next) { next.out_of_sync = true; });
    QVERIFY(f.create() != 0);
    QVERIFY(f.ended(8));
    QCOMPARE(f.outcome(), PollSubmitter::Failed);
    QCOMPARE(f.text(), SYNC_TEXT);
    QCOMPARE(f.manager.m_fee_calls.load(), fees);
    QCOMPARE(asked.count(), 5);
    QCOMPARE(submits(), 2);
}

// The window learns that nothing was read, and only after the call returned.
void QmlPollTests::formWaitsForTheSync()
{
    VoteFixture f;
    f.manager.setPollTypes({{static_cast<int>(interfaces::PollType::SURVEY), "Survey", "About it.", 7, {}}});
    QSignalSpy read(&f.actions, &PollSubmitter::pollFormRead);
    const auto types = [&] {
        return static_cast<int>(read.last().at(1).toMap().value(QStringLiteral("types")).toList().size());
    };

    f.harness.push([](interfaces::GuiStateSnapshot& next) { next.out_of_sync = true; });
    const quint64 early = f.actions.readPollForm();
    QVERIFY(early != 0);
    QCOMPARE(read.count(), 0);
    QVERIFY(qml_test::PumpUntil([&] { return read.count() == 1; }, qml_test::WAIT_BOUND));
    QCOMPARE(read.last().at(0).toULongLong(), early);
    QCOMPARE(types(), 0);
    QVERIFY(f.settle());
    QCOMPARE(read.count(), 1);
    QVERIFY(f.harness.researcher_context.m_whitelist_thread.load() == std::thread::id());

    f.harness.pushSynced();
    QVERIFY(f.actions.readPollForm() != 0);
    QVERIFY(qml_test::PumpUntil([&] { return read.count() == 2; }, qml_test::WAIT_BOUND));
    QCOMPARE(types(), 1);
}

// The runner answers a lost connection, as in every other read: the window is
// told neither of a read nor of a failure.
void QmlPollTests::connectionLostBeforeThePoll()
{
    for (const bool fee : {false, true}) {
        VoteFixture f;
        f.manager.setPollFormHook([] { throw std::runtime_error(LOST_CONNECTION); });
        QSignalSpy read(&f.actions, &PollSubmitter::pollFormRead);
        QSignalSpy asked(&f.actions, &PollSubmitter::feeConfirmationRequested);
        QVERIFY((fee ? f.create() : f.actions.readPollForm()) != 0);
        QVERIFY(qml_test::PumpUntil([&] { return f.disconnects.load() == 1; }, qml_test::WAIT_BOUND));
        QVERIFY(f.settle());
        QCOMPARE(read.count(), 0);
        QCOMPARE(asked.count(), 0);
        QCOMPARE(f.finished.count(), 0);
        QCOMPARE(f.failures, 0);
    }
}

// While the fee question of one poll is open, neither a second poll nor a vote
// takes its place; and a detach there ends it without a word.
void QmlPollTests::oneRequestAtTheFee()
{
    VoteFixture f;
    f.manager.setPollResult({interfaces::VotingSubmitStatus::OK, "beef", ""});
    QSignalSpy asked(&f.actions, &PollSubmitter::feeConfirmationRequested);
    QSignalSpy after_close(&f.actions, &PollSubmitter::resultAfterClose);
    const quint64 first = f.create();
    QVERIFY(qml_test::PumpUntil([&] { return asked.count() == 1; }, qml_test::WAIT_BOUND));

    const quint64 second = f.create();
    QVERIFY(f.ended(1));
    QCOMPARE(f.finished.last().at(0).toULongLong(), second);
    QCOMPARE(f.outcome(), PollSubmitter::Busy);
    const quint64 vote = f.vote();
    QVERIFY(f.ended(2));
    QCOMPARE(f.finished.last().at(0).toULongLong(), vote);
    QCOMPARE(f.outcome(), PollSubmitter::Busy);
    QCOMPARE(f.actions.requestId(), first);
    QCOMPARE(asked.count(), 1);

    QVERIFY(f.actions.confirmFee(first, true));
    QVERIFY(f.prompted(1));
    QVERIFY(f.answer("right"));
    QVERIFY(f.ended(3));
    QCOMPARE(f.finished.last().at(0).toULongLong(), first);
    QCOMPARE(f.outcome(), PollSubmitter::Sent);
    QCOMPARE(f.manager.pollCalls().size(), size_t{1});
    QCOMPARE(f.manager.voteCalls().size(), size_t{0});

    const quint64 cut_off = f.create();
    QVERIFY(qml_test::PumpUntil([&] { return asked.count() == 2; }, qml_test::WAIT_BOUND));
    f.actions.detach();
    QVERIFY(!f.actions.confirmFee(cut_off, true));
    QCOMPARE(f.create(), quint64{0});
    QCOMPARE(f.actions.readPollForm(), quint64{0});
    QVERIFY(f.settle());
    QCOMPARE(f.finished.count(), 3);
    QCOMPARE(after_close.count(), 0);
    QCOMPARE(asked.count(), 2);
    QCOMPARE(f.unlock.count(), 1);
    QCOMPARE(f.manager.pollCalls().size(), size_t{1});
}

// The front end goes away while the passphrase is asked for: the answer sends
// nothing, and nothing is told afterwards.
void QmlPollTests::detachedMidway()
{
    {
        VoteFixture f;
        QSignalSpy after_close(&f.actions, &PollSubmitter::resultAfterClose);
        QVERIFY(f.vote() != 0);
        QVERIFY(f.prompted(1));
        const quint64 prompt = f.actions.unlockId();
        f.actions.detach();
        QCOMPARE(f.actions.requestId(), quint64{0});
        QVERIFY(f.gate.answerUnlock(prompt, QStringLiteral("right")));
        QVERIFY(qml_test::PumpUntil([&] { return !f.gate.busy(); }, qml_test::WAIT_BOUND));
        QVERIFY(f.settle());
        QCOMPARE(f.manager.voteCalls().size(), size_t{0});
        QCOMPARE(f.finished.count(), 0);
        QCOMPARE(after_close.count(), 0);
        QCOMPARE(f.failures, 0);
        QCOMPARE(f.vote(), quint64{0});
    }

    // A refusal that was on its way when the front end went.
    VoteFixture f;
    f.harness.push([](interfaces::GuiStateSnapshot& next) { next.out_of_sync = true; });
    QVERIFY(f.vote() != 0);
    f.actions.detach();
    qml_test::PumpFor(30ms);
    QCOMPARE(f.finished.count(), 0);
}

void QmlPollTests::notices()
{
    constexpr int64_t NOW = 1800000000;
    constexpr int64_t EIGHT_HOURS = 8 * 60 * 60;
    qml_test::ScopeExit real_time([] { SetMockTime(int64_t{0}); });
    const auto expiring = [](const char* titles) {
        return QStringLiteral("The following poll(s) are about to expire:\n%1\nOpen Gridcoin to vote.")
            .arg(QString::fromLatin1(titles));
    };
    const auto setDisabled = [](PollFixture& f, bool disabled) {
        f.harness.options.setData(f.harness.options.index(OptionsModel::DisablePollNotifications), disabled,
                                  Qt::EditRole);
    };

    // The rule, with the default of eight hours.
    {
        SetMockTime(NOW);
        PollFixture f;
        interfaces::PollTableItem ended = Poll("3", "Ended", NOW + 60);
        ended.finished = true;
        interfaces::PollTableItem voted = Poll("4", "Voted", NOW + 60);
        voted.self_voted = true;
        f.harness.voting_manager.setPolls(ACTIVE, {Poll("1", "<b>A & B</b>", NOW + EIGHT_HOURS),
                                                   Poll("2", "Later", NOW + EIGHT_HOURS + 1), ended, voted});
        f.harness.pushSynced();
        QSignalSpy notice(&f.polls, &PollsAdapter::notice);
        f.attach();
        Settle();

        setDisabled(f, true);
        f.polls.tick();
        emit f.harness.voting.newPollReceived();
        Settle();
        QCOMPARE(notice.count(), 0);

        // Enabled again, the poll has not been named yet; then it has.
        setDisabled(f, false);
        f.polls.tick();
        Settle();
        QCOMPARE(notice.count(), 1);
        QCOMPARE(notice.at(0).at(0).toString(), QStringLiteral("Poll(s) about to expire"));
        QCOMPARE(notice.at(0).at(1).toString(), expiring("<b>A & B</b>"));
        f.polls.tick();
        Settle();
        QCOMPARE(notice.count(), 1);

        emit f.harness.voting.newPollReceived();
        Settle();
        QCOMPARE(notice.count(), 2);
        QCOMPARE(notice.at(1).at(0).toString(), QStringLiteral("New Poll"));
        QCOMPARE(notice.at(1).at(1).toString(), QStringLiteral("A new poll is available. Open Gridcoin to vote."));
    }

    // The time the user has set.
    {
        SetMockTime(NOW);
        PollFixture f;
        f.harness.options.setData(f.harness.options.index(OptionsModel::PollExpireNotification), 24.0, Qt::EditRole);
        f.harness.voting_manager.setPolls(ACTIVE, {Poll("1", "In a day", NOW + 3 * EIGHT_HOURS),
                                                   Poll("2", "Later", NOW + 3 * EIGHT_HOURS + 1)});
        f.harness.pushSynced();
        QSignalSpy notice(&f.polls, &PollsAdapter::notice);
        f.attach();
        Settle();
        f.polls.tick();
        Settle();
        QCOMPARE(notice.count(), 1);
        QCOMPARE(notice.at(0).at(1).toString(), expiring("In a day"));
    }

    // With the completed polls on show, a poll the tick's read finds.
    {
        SetMockTime(NOW);
        PollFixture f;
        f.harness.pushSynced();
        QSignalSpy notice(&f.polls, &PollsAdapter::notice);
        f.attach();
        Settle();
        f.polls.setCompletedShown(true);
        f.harness.voting_manager.setPolls(ACTIVE, {Poll("1", "Found", NOW + 60)});
        f.polls.tick();
        Settle();
        QCOMPARE(notice.count(), 1);
        QCOMPARE(notice.at(0).at(1).toString(), expiring("Found"));
    }

    // A poll that is held already does not wait for the tick's read.
    {
        SetMockTime(NOW);
        PollFixture f;
        f.harness.voting_manager.setPolls(ACTIVE, {Poll("1", "Held", NOW + EIGHT_HOURS + 60)});
        f.harness.pushSynced();
        QSignalSpy notice(&f.polls, &PollsAdapter::notice);
        f.attach();
        Settle();
        f.hold(f.latch);
        SetMockTime(NOW + 60);
        f.polls.tick();
        QCOMPARE(notice.count(), 1);
        QCOMPARE(notice.at(0).at(1).toString(), expiring("Held"));
        f.latch.open = true;
        Settle();
        QCOMPARE(notice.count(), 1);
    }

    // The tick comes during a read that does not find the poll yet: the read
    // after it does.
    {
        SetMockTime(NOW);
        std::atomic<int> calls{0};
        PollFixture f;
        f.harness.pushSynced();
        QSignalSpy notice(&f.polls, &PollsAdapter::notice);
        f.attach();
        Settle();
        f.harness.voting_manager.setPollTableHook([&] {
            if (++calls == 2) f.harness.voting_manager.setPolls(ACTIVE, {Poll("1", "Found", NOW + 60)});
        });
        f.hold(f.latch);
        const size_t before = f.readCount();
        f.polls.refresh();
        QVERIFY(f.waitForReads(before + 1));
        f.polls.tick();
        f.latch.open = true;
        Settle();
        QCOMPARE(calls.load(), 2);
        QCOMPARE(notice.count(), 1);
        QCOMPARE(notice.at(0).at(1).toString(), expiring("Found"));
    }

    // The completed polls are read and delivered first: the active polls of
    // that tick are still judged.
    {
        SetMockTime(NOW);
        PollFixture f;
        f.harness.pushSynced();
        QSignalSpy notice(&f.polls, &PollsAdapter::notice);
        f.attach();
        Settle();
        f.harness.voting_manager.setPolls(ACTIVE, {Poll("1", "Found", NOW + 60)});
        f.hold(f.latch);
        const size_t before = f.readCount();
        f.polls.tick();
        QVERIFY(f.waitForReads(before + 1));
        f.harness.voting_manager.m_poll_table_latch = nullptr;
        f.polls.setCompletedShown(true);
        f.polls.refresh();
        QVERIFY(qml_test::PumpUntil([&] { return f.polls.completedCount() == 0; }, qml_test::WAIT_BOUND));
        QCOMPARE(notice.count(), 0);
        f.latch.open = true;
        Settle();
        QCOMPARE(notice.count(), 1);
        QCOMPARE(notice.at(0).at(1).toString(), expiring("Found"));
    }

    // The tick's read fails: the next one that works judges the polls.
    {
        SetMockTime(NOW);
        PollFixture f;
        f.harness.pushSynced();
        QSignalSpy notice(&f.polls, &PollsAdapter::notice);
        f.attach();
        Settle();
        f.harness.voting_manager.setPolls(ACTIVE, {Poll("1", "Found", NOW + 60)});
        f.harness.voting_manager.setPollTableHook([] { throw std::runtime_error("disk error"); });
        f.polls.tick();
        Settle();
        QCOMPARE(notice.count(), 0);
        f.harness.voting_manager.setPollTableHook({});
        f.polls.refresh();
        Settle();
        QCOMPARE(notice.count(), 1);
        QCOMPARE(notice.at(0).at(1).toString(), expiring("Found"));
    }

    // Nothing is told once detached; attached again, a new poll is told once.
    {
        SetMockTime(NOW);
        PollFixture f;
        f.harness.voting_manager.setPolls(ACTIVE, {Poll("1", "Soon", NOW + 60)});
        f.harness.pushSynced();
        QSignalSpy notice(&f.polls, &PollsAdapter::notice);
        f.attach();
        Settle();
        f.polls.detach();
        emit f.harness.voting.newPollReceived();
        f.polls.tick();
        Settle();
        QCOMPARE(notice.count(), 0);
        f.attach();
        emit f.harness.voting.newPollReceived();
        Settle();
        QCOMPARE(notice.count(), 1);
    }
}
