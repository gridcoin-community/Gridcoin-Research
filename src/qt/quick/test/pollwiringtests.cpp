// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "pollwiringtests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "polltestutil.h"
#include "qmltestutil.h"
#include "settingsadaptertests.h"

#include <interfaces/voting.h>
#include <qt/guiutil.h>
#include <qt/quick/clientstatus.h>
#include <qt/quick/pollsadapter.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <util/string.h>

#include <QColor>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QEvent>
#include <QGuiApplication>
#include <QKeySequence>
#include <QList>
#include <QMetaObject>
#include <QPointer>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariant>
#include <QVariantMap>
#include <QWindow>

#include <atomic>
#include <chrono>
#include <string>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace poll_test;

const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

bool Click(QObject* button)
{
    return button && button->property("enabled").toBool() && QMetaObject::invokeMethod(button, "clicked");
}

//! The items at and below `item` that `wanted` accepts. A list's rows are no
//! QObject children of the list, so this follows the visual tree.
template <typename Wanted>
QList<QQuickItem*> Items(QQuickItem* item, const Wanted& wanted)
{
    QList<QQuickItem*> found;
    if (!item) return found;
    if (wanted(item)) found << item;
    for (QQuickItem* child : item->childItems()) found << Items(child, wanted);
    return found;
}

QQuickItem* Item(QQuickItem* root, const QString& name)
{
    return Items(root, [&name](QQuickItem* item) { return item->objectName() == name; }).value(0);
}

QString Text(QQuickItem* root, const char* name)
{
    QQuickItem* item = Item(root, QString::fromLatin1(name));
    return item ? item->property("text").toString() : QStringLiteral("<missing>");
}

//! Every text at and below `item`.
QStringList Texts(QQuickItem* item)
{
    QStringList texts;
    for (QQuickItem* text : Items(item, [](QQuickItem* i) { return i->inherits("QQuickText"); })) {
        texts << text->property("text").toString();
    }
    return texts;
}

//! The text item at or below `root` that reads `text`.
QQuickItem* Labelled(QQuickItem* root, const QString& text)
{
    return Items(root, [&text](QQuickItem* item) {
        return item->inherits("QQuickText") && item->property("text").toString() == text;
    }).value(0);
}

//! Whether the text `text` is on show at or below `root`.
bool Reads(QQuickItem* root, const QString& text)
{
    QQuickItem* item = Labelled(root, text);
    return item && item->isVisible();
}

//! Whether `shortcut` has `key` and nothing else. The list has the standard key
//! once for each of its key combinations.
bool HasKey(QObject* shortcut, QKeySequence::StandardKey key)
{
    const QVariantList keys = shortcut->property("sequences").toList();
    return !keys.isEmpty() && keys.count(static_cast<int>(key)) == keys.size();
}

//! Clicks the button at or below `root` that reads "Next".
bool ClickNext(QQuickItem* root)
{
    return Click(Items(root, [](QQuickItem* item) {
        return item->inherits("QQuickAbstractButton") && item->property("text").toString() == QStringLiteral("Next");
    }).value(0));
}

//! The root over the fakes, with the main window at a real size: offscreen it
//! is one pixel wide.
struct PollRoot
{
    PollRoot() { qApp->setQuitOnLastWindowClosed(false); }
    ~PollRoot()
    {
        fe.detachModels();
        QThreadPool::globalInstance()->waitForDone();
        qApp->setQuitOnLastWindowClosed(m_quit);
    }

    bool start()
    {
        fe.createSplash();
        fe.construct();
        if (!fe.rootObject()) return false;
        fe.attachModels(harness.bundle());
        fe.showMain(false);
        main = fe.rootObject()->property("mainWindow").value<QObject*>();
        return main && main->setProperty("width", 900) && main->setProperty("height", 700);
    }
    //! Brings the node in sync, with `polls` active, and opens the page.
    bool startWithPolls(const std::vector<interfaces::PollTableItem>& polls)
    {
        harness.voting_manager.setPolls(interfaces::ACTIVE, polls);
        harness.pushSynced();
        if (!start()) return false;
        harness.node.m_node_count = 8;
        harness.pushTip(100, QDateTime::currentSecsSinceEpoch() - 60);
        emit harness.client.numConnectionsChanged(8);
        emit harness.client.numBlocksChanged(100, 100);
        const int count = static_cast<int>(polls.size());
        return qml_test::PumpUntil([&] { return fe.provider().clientStatus().inSync(); }, qml_test::WAIT_BOUND) &&
               select("PollView.qml") && view().endsWith(QStringLiteral("PollView.qml")) && child("pollList") &&
               qml_test::PumpUntil([&] { return child("pollList")->property("count").toInt() == count && card(0); }, qml_test::WAIT_BOUND);
    }

    QObject* child(const char* name) const { return main->findChild<QObject*>(QString::fromLatin1(name)); }
    QString view() const { return child("viewLoader")->property("source").toString(); }
    bool select(const char* path)
    {
        return QMetaObject::invokeMethod(child("tabMenu"), "select",
                                         Q_ARG(QVariant, QVariant(QString::fromLatin1(path))));
    }
    static QQuickItem* row(QObject* list, int index)
    {
        QQuickItem* item = nullptr;
        // The list applies a change of its model only when it is laid out.
        QMetaObject::invokeMethod(list, "forceLayout");
        QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, item), Q_ARG(int, index));
        return item;
    }
    QQuickItem* card(int index) const { return row(child("pollList"), index); }

    //! Clicks `button` and returns the window that opens, or null.
    QQuickWindow* openBy(QObject* button)
    {
        const QWindowList before = QGuiApplication::topLevelWindows();
        if (!Click(button)) return nullptr;
        QQuickWindow* opened = nullptr;
        qml_test::PumpUntil([&] {
            for (QWindow* window : QGuiApplication::topLevelWindows()) {
                if (!before.contains(window) && window->isVisible()) opened = qobject_cast<QQuickWindow*>(window);
            }
            return opened != nullptr;
        }, qml_test::WAIT_BOUND);
        return opened;
    }
    QQuickWindow* openFromCard(int index, const char* button)
    {
        return openBy(Item(card(index), QString::fromLatin1(button)));
    }

    const bool m_quit{qApp->quitOnLastWindowClosed()};
    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe{ROOT_URL, qml_test::CountingCallbacks(disconnects)};
    QObject* main{nullptr};
};

} // namespace

void QmlPollWiringTests::detailsWindow()
{
    interfaces::PollTableItem voted = Poll("01", "Voted", FAR_END);
    voted.choices = {{"A", 1, 4}, {"B", 1, 600}, {"C", 1, 396}};
    voted.additional_fields = {{"optional", "1", false}, {"needed", "2", true}};
    interfaces::PollTableItem empty = Poll("02", "Empty", FAR_END + 1);
    empty.total_weight = 0;
    empty.choices = {{"A", 0, 0}, {"B", 0, 0}};
    empty.question.clear();
    empty.top_answer.clear();
    PollRoot root;
    QVERIFY(root.startWithPolls({voted, empty}));

    QQuickWindow* window = root.openFromCard(0, "detailsButton");
    QVERIFY(window);
    QCOMPARE(window->title(), QStringLiteral("Poll Details"));
    QQuickItem* content = window->contentItem();
    QCOMPARE(Text(content, "titleLabel"), QStringLiteral("Voted"));
    QCOMPARE(Text(content, "questionLabel"), QStringLiteral("Question of Voted"));
    QCOMPARE(Text(content, "fieldLabel0"), QStringLiteral("needed: 2"));
    QCOMPARE(Text(content, "fieldLabel1"), QStringLiteral("optional: 1"));
    QCOMPARE(Text(content, "idLabel"), QStringLiteral("Poll ID: 01"));
    QCOMPARE(Text(content, "linkLabel"), QStringLiteral("https://example.com/01"));
    QCOMPARE(Text(content, "topAnswerLabel"), QStringLiteral("Yes"));
    QVERIFY(Reads(content, GUIUtil::dateTimeStr(qint64{1700000000}) + QChar(' ') + QChar(0x2192) + QChar(' ') +
                               GUIUtil::dateTimeStr(qint64{FAR_END})));
    QVERIFY(Reads(content, QStringLiteral("Additional Fields")));
    QObject* list = Item(content, QStringLiteral("pollResultList"));
    QVERIFY(qml_test::PumpUntil([&] { return PollRoot::row(list, 2) != nullptr; }, qml_test::WAIT_BOUND));
    const QStringList labels{"B", "C", "A"};
    const QStringList weights{"600", "396", "4"};
    const QStringList percents{"60.00%", "39.60%", "0.40%"};
    // The bar is relative to the top answer, and empty below half a percent.
    const double bars[]{1.0, 0.66, 0.0};
    for (int i = 0; i < 3; ++i) {
        QQuickItem* answer = PollRoot::row(list, i);
        QCOMPARE(Text(answer, "answerLabel"), labels[i]);
        QCOMPARE(Text(answer, "answerPercent"), percents[i]);
        QCOMPARE(Texts(answer), QStringList({labels[i], QStringLiteral("Weight:"), weights[i], percents[i]}));
        QCOMPARE(Item(answer, QStringLiteral("answerBar"))->property("value").toDouble(), bars[i]);
    }

    window = root.openFromCard(1, "detailsButton");
    QVERIFY(window);
    content = window->contentItem();
    QVERIFY(!Item(content, QStringLiteral("questionLabel"))->isVisible());
    QVERIFY(!Item(content, QStringLiteral("topAnswerLabel"))->isVisible());
    QVERIFY(!Reads(content, QStringLiteral("Additional Fields")));
    list = Item(content, QStringLiteral("pollResultList"));
    QVERIFY(qml_test::PumpUntil([&] { return PollRoot::row(list, 0) != nullptr; }, qml_test::WAIT_BOUND));
    QCOMPARE(Text(PollRoot::row(list, 0), "answerPercent"), QString());
    QVERIFY(!Texts(content).join(QLatin1Char(' ')).contains(QStringLiteral("NaN"), Qt::CaseInsensitive));
}

void QmlPollWiringTests::plainText()
{
    const std::string marked = "<b>x</b><img src='y'>";
    interfaces::PollTableItem bad = Poll("01", marked, FAR_END);
    bad.question = bad.top_answer = marked;
    bad.url = "https://example.com/\"" + marked;
    bad.choices = {{marked, 1, 1000}};
    bad.additional_fields = {{marked, marked, true}};
    bad.self_voted = true;
    bad.self_vote_responses = {{0, 1}};
    interfaces::PollTableItem good = Poll("02", "Good", FAR_END + 1);
    good.url = "https://example.com/\xC3\xA4";
    PollRoot root;
    QVERIFY(root.startWithPolls({bad, good}));
    UrlRecorder recorder;
    QDesktopServices::setUrlHandler(QStringLiteral("https"), &recorder, "open");
    qml_test::ScopeExit unset([] { QDesktopServices::unsetUrlHandler(QStringLiteral("https")); });

    QQuickWindow* window = root.openFromCard(0, "detailsButton");
    QVERIFY(window);
    QVERIFY(qml_test::PumpUntil([&] { return Item(window->contentItem(), QStringLiteral("answerLabel")); }, qml_test::WAIT_BOUND));
    // The card shows the title, the top answer and the own vote; the window
    // the title, the question, the link, the top answer, a field, an answer.
    const auto is_marked = [](QQuickItem* item) {
        return item->inherits("QQuickText") && item->property("text").toString().contains(QStringLiteral("<b>x</b><img"));
    };
    const QList<QQuickItem*> on_card = Items(root.card(0), is_marked);
    const QList<QQuickItem*> in_window = Items(window->contentItem(), is_marked);
    QCOMPARE(on_card.size(), 3);
    QCOMPARE(in_window.size(), 6);
    for (QQuickItem* item : on_card + in_window) {
        QVERIFY2(item->property("textFormat").toInt() == Qt::PlainText, qPrintable(item->objectName()));
    }

    const auto click_link = [](QQuickWindow* in) {
        QQuickItem* area = Item(in->contentItem(), QStringLiteral("linkArea"));
        QTest::mouseClick(in, Qt::LeftButton, Qt::NoModifier, area->mapToScene(QPointF(5, 5)).toPoint());
        // The area's own property, not the item's.
        return area->property("enabled").toBool();
    };
    QVERIFY(!click_link(window));
    QCOMPARE(recorder.m_opened.size(), 0);
    window->close();
    window = root.openFromCard(1, "detailsButton");
    QVERIFY(window);
    QVERIFY(click_link(window));
    QCOMPARE(recorder.m_opened.size(), 1);
    QCOMPARE(QUrl(recorder.m_opened.at(0)).toEncoded(), QByteArray("https://example.com/%C3%A4"));
}

void QmlPollWiringTests::windowsOutliveThePage()
{
    for (const char* button : {"detailsButton", "voteButton", "createPollButton"}) {
        PollRoot root;
        QVERIFY(root.startWithPolls({Poll("01", "Kept")}));
        const bool create = QLatin1String(button) == QLatin1String("createPollButton");
        const QPointer<QQuickWindow> window =
            create ? root.openBy(root.child(button)) : root.openFromCard(0, button);
        QVERIFY2(window, button);

        QVariantMap poll = root.fe.provider().polls().snapshot(QStringLiteral("01"));

        // The poll goes, then the page.
        root.harness.voting_manager.setPolls(interfaces::ACTIVE, {});
        root.fe.provider().polls().tick();
        QVERIFY(qml_test::PumpUntil([&] { return root.fe.provider().polls().activeCount() == 0; }, qml_test::WAIT_BOUND));
        QVERIFY(QMetaObject::invokeMethod(root.main, "showView",
                                          Q_ARG(QVariant, QVariant(QStringLiteral("OverviewView.qml")))));
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        qmlEngine(root.main)->collectGarbage();
        // What the collector takes is destroyed by a deferred delete, which PumpFor
        // does not run.
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        qml_test::PumpFor(20ms);
        QVERIFY(!root.child("pollView"));
        QVERIFY2(window, button);

        // A changed value still reaches the window's texts.
        const QStringList before = Texts(window->contentItem());
        if (create) {
            QQuickItem* types = Items(window->contentItem(), [](QQuickItem* i) {
                return i->inherits("QQuickComboBox");
            }).value(0);
            QVERIFY(types && types->setProperty("currentIndex", 1));
        } else {
            QVERIFY2(before.contains(QStringLiteral("Kept")), button);
            // The window has the poll itself: a text alone stays when its poll goes.
            QQmlExpression title(qmlContext(window), window, QStringLiteral("poll.title"));
            QVERIFY2(title.evaluate().toString() == QStringLiteral("Kept"), button);
            poll[QStringLiteral("title")] = QStringLiteral("Changed");
            QVERIFY(window->setProperty("poll", poll));
        }
        QVERIFY2(qml_test::PumpUntil([&] { return Texts(window->contentItem()) != before; }, qml_test::WAIT_BOUND), button);

        // Nothing sends a vote or a poll yet.
        if (QLatin1String(button) != QLatin1String("detailsButton")) {
            if (create) {
                QVERIFY(ClickNext(window->contentItem()));
            } else {
                // Not with a chosen answer either.
                QQuickItem* answer = Items(window->contentItem(), [](QQuickItem* item) {
                    return item->property("checkable").toBool();
                }).value(0);
                QVERIFY(answer && answer->setProperty("checked", true));
            }
            QQuickItem* send = Item(window->contentItem(), create ? QStringLiteral("createPollButton")
                                                                  : QStringLiteral("submitVoteButton"));
            QVERIFY2(send && !send->isEnabled(), button);
        }

        // And its Close key closes it, for good.
        QObject* close_key = nullptr;
        for (QObject* object : window->findChildren<QObject*>()) {
            if (object->inherits("QQuickShortcut")) close_key = object;
        }
        QVERIFY2(close_key && HasKey(close_key, QKeySequence::Close), button);
        QVERIFY(QMetaObject::invokeMethod(close_key, "activated"));
        QVERIFY2(qml_test::PumpUntil([&] {
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            return window.isNull();
        }, qml_test::WAIT_BOUND), button);
    }
}

void QmlPollWiringTests::pageWiring()
{
    PollRoot root;
    QVERIFY(root.startWithPolls({Poll("01", "Beta", FAR_END), Poll("02", "Alpha", FAR_END + 1)}));
    PollsAdapter& polls = root.fe.provider().polls();
    const auto text = [&root](const char* name) { return root.child(name)->property("text").toString(); };
    const auto shown = [&root](const char* name) { return root.child(name)->property("visible").toBool(); };
    const auto count = [&root] { return root.child("pollList")->property("count").toInt(); };

    QCOMPARE(text("activeCount") + text("activeLabel"), QStringLiteral("2 active"));
    QVERIFY(shown("activeCount"));
    QVERIFY(!shown("completedCount"));
    QVERIFY(!shown("completedLabel"));
    QQuickItem* card = root.card(0);
    QCOMPARE(Text(card, "titleLabel"), QStringLiteral("Beta"));
    QCOMPARE(QQmlProperty::read(card, QStringLiteral("Accessible.name"), qmlContext(card)).toString(),
             Value(polls.activePolls(), 0, PollListModel::AccessibleTextRole).toString());

    QObject* find_key = nullptr;
    for (QObject* object : root.child("pollView")->findChildren<QObject*>(QString(), Qt::FindDirectChildrenOnly)) {
        if (object->inherits("QQuickShortcut")) find_key = object;
    }
    QVERIFY(find_key && HasKey(find_key, QKeySequence::Find));
    QVERIFY(QMetaObject::invokeMethod(find_key, "activated"));
    QVERIFY(root.child("searchBox")->property("focus").toBool());
    root.child("searchBox")->setProperty("text", QStringLiteral("alp"));
    QCOMPARE(polls.searchText(), QStringLiteral("alp"));
    QCOMPARE(count(), 1);
    QCOMPARE(text("activeCount"), QStringLiteral("2"));

    QVERIFY(QMetaObject::invokeMethod(root.child("sortItem6"), "triggered"));
    QCOMPARE(polls.sortColumn(), static_cast<int>(PollListModel::TotalWeight));

    // The other tab waits for Refresh.
    std::vector<interfaces::PollTableItem> completed;
    for (int i = 10; i < 22; ++i) completed.push_back(Poll(QString::number(i).toStdString(), "Alp"));
    root.harness.voting_manager.setPolls(interfaces::FINISHED, completed);
    QVERIFY(Click(root.child("completedTabButton")));
    QVERIFY(polls.completedShown());
    Settle();
    QCOMPARE(polls.completedCount(), -1);
    QCOMPARE(count(), 0);
    QVERIFY(Click(root.child("refreshButton")));
    QVERIFY(qml_test::PumpUntil([&] { return count() == 12; }, qml_test::WAIT_BOUND));
    QVERIFY(shown("completedCount"));
    QCOMPARE(text("completedCount"), QStringLiteral("12"));
    QCOMPARE(text("completedLabel"), QStringLiteral(" completed"));

    // All of it is there again after another view was on show.
    QVERIFY(root.select("OverviewView.qml"));
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QVERIFY(root.select("PollView.qml"));
    QCOMPARE(text("searchBox"), QStringLiteral("alp"));
    QVERIFY(root.child("completedTabButton")->property("current").toBool());
    QCOMPARE(count(), 12);
    QCOMPARE(polls.sortColumn(), static_cast<int>(PollListModel::TotalWeight));
    QVERIFY(Click(root.child("activeTabButton")));
    QCOMPARE(count(), 1);
}

// The front end gives Polls its test for a lost connection, and lets Polls go
// of the voting model before that model is destroyed.
void QmlPollWiringTests::frontEndAttachesAndDetaches()
{
    PollRoot root;
    QVERIFY(root.startWithPolls({Poll("01", "One")}));
    PollsAdapter& polls = root.fe.provider().polls();
    QVERIFY(qml_test::PumpUntil([&] { return !polls.busy(); }, qml_test::WAIT_BOUND));
    root.harness.voting_manager.setPollTableHook(
        [] { throw std::runtime_error("IPC client method called after disconnect."); });
    polls.tick();
    QVERIFY(qml_test::PumpUntil([&] { return root.disconnects.load() == 1; }, qml_test::WAIT_BOUND));

    root.fe.detachModels();
    // It returns false when there was no connection left to cut.
    QVERIFY(!QObject::disconnect(&root.harness.voting, nullptr, &polls, nullptr));
}

// Every value of a card beside its own label, and what a card leaves out.
void QmlPollWiringTests::cardTexts()
{
    using Weight = interfaces::PollWeightType;
    interfaces::PollTableItem soon = Poll("01", "Soon", QDateTime::currentSecsSinceEpoch() + 24 * 60 * 60);
    interfaces::PollTableItem full = Poll("02", "Full", FAR_END);
    full.total_votes = 11;
    full.total_weight = 2200;
    full.active_weight = 44000;
    full.vote_percent_avw = 5.0;
    full.top_answer = "Perhaps";
    full.validated = true;
    full.weight_type = static_cast<int>(Weight::BALANCE);
    full.self_voted = true;
    full.self_vote_responses = {{1, 33 * uint64_t{COIN}}};
    interfaces::PollTableItem invalid = Poll("03", "Invalid one", FAR_END + 1);
    invalid.active_weight = 0;
    invalid.finished = true;
    invalid.validated = false;
    invalid.weight_type = static_cast<int>(Weight::MAGNITUDE);
    invalid.self_voted = true;
    invalid.self_vote_responses = {{0, 1}};
    qt_test::FakeLatch latch;
    PollRoot root;
    qml_test::ScopeExit release([&latch] { latch.open = true; });
    QVERIFY(root.startWithPolls({soon, full, invalid}));
    QVERIFY(root.main->setProperty("height", 1000));
    QVERIFY(qml_test::PumpUntil([&] { return root.card(2) != nullptr; }, qml_test::WAIT_BOUND));
    const QAbstractItemModel* list = root.fe.provider().polls().activePolls();
    const auto remaining = [&](int row) { return Value(list, row, PollListModel::RemainingRole).toString(); };
    const auto shown = [&](int row, const char* name) {
        return Item(root.card(row), QString::fromLatin1(name))->isVisible();
    };

    const QStringList expected{
        "Full", "Stale", "Validated", "Invalid", "Expiration:", "Top Answer:",
        GUIUtil::dateTimeStr(qint64{FAR_END}), "Perhaps",
        "Active Vote Weight:", "44000", "Votes:", "11", "Total Weight:", "2200", "% of AVW:", "5.0000%",
        "Your Vote(s):", "No", "Your Vote Weight(s):", "33", "Survey", remaining(1), "Your % of AVW:", "0.0750%",
        "Balance", "Magnitude"};
    QCOMPARE(Texts(root.card(1)).mid(0, expected.size()), expected);

    QVERIFY(!shown(1, "stalePill"));
    QVERIFY(shown(1, "validatedPill"));
    QVERIFY(!shown(1, "invalidPill"));
    QVERIFY(shown(1, "voteButton"));
    QVERIFY(Reads(root.card(1), QStringLiteral("% of AVW:")));
    QVERIFY(Reads(root.card(1), QStringLiteral("Your % of AVW:")));
    QVERIFY(Reads(root.card(1), QStringLiteral("Balance")));
    QVERIFY(!Reads(root.card(1), QStringLiteral("Magnitude")));

    QVERIFY(!shown(2, "validatedPill"));
    QVERIFY(shown(2, "invalidPill"));
    QVERIFY(!shown(2, "voteButton"));
    QVERIFY(shown(2, "detailsButton"));
    QVERIFY(Reads(root.card(2), QStringLiteral("Voting finished.")));
    QVERIFY(!Reads(root.card(2), QStringLiteral("% of AVW:")));
    QVERIFY(!Reads(root.card(2), QStringLiteral("Your % of AVW:")));
    QVERIFY(!Reads(root.card(2), QStringLiteral("Balance")));
    QVERIFY(Reads(root.card(2), QStringLiteral("Magnitude")));

    // The time left is red on its last days only.
    const QColor red(QStringLiteral("#ED5144"));
    QCOMPARE(Labelled(root.card(0), remaining(0))->property("color").value<QColor>(), red);
    QVERIFY(Labelled(root.card(1), remaining(1))->property("color").value<QColor>() != red);

    // A vote marks its own card until the polls have been read again.
    root.harness.voting_manager.m_poll_table_latch = &latch;
    emit root.harness.voting.newVoteReceived(QStringLiteral("02"));
    QVERIFY(qml_test::PumpUntil([&] { return shown(1, "stalePill"); }, qml_test::WAIT_BOUND));
    QVERIFY(!shown(0, "stalePill"));
    latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return !shown(1, "stalePill"); }, qml_test::WAIT_BOUND));
}

// The page is off while the polls are not available, and says why it is empty.
void QmlPollWiringTests::pageWithoutSync()
{
    PollRoot root;
    QVERIFY(root.startWithPolls({Poll("01", "One")}));
    const auto on = [&root](const char* name) { return root.child(name)->property("enabled").toBool(); };
    const auto shown = [&root](const char* name) { return root.child(name)->property("visible").toBool(); };
    // The list tells its new count at its next layout.
    const auto empty = [&](bool wanted) {
        return qml_test::PumpUntil([&] { return shown("noPolls") == wanted; }, qml_test::WAIT_BOUND);
    };
    const auto text = [&root] { return root.child("noPollsText")->property("text").toString(); };
    const std::vector<const char*> controls{"searchBox", "activeTabButton", "completedTabButton", "refreshButton",
                                            "createPollButton", "sortButton", "pollList"};
    for (const char* name : controls) QVERIFY2(qml_test::PumpUntil([&] { return on(name); }, qml_test::WAIT_BOUND), name);
    QVERIFY(empty(false));

    root.harness.push([](interfaces::GuiStateSnapshot& next) { next.out_of_sync = true; });
    QVERIFY(root.child("pollView"));
    for (const char* name : controls) QVERIFY2(!on(name), name);
    QVERIFY(empty(true));
    QVERIFY(!shown("activeCount"));
    QCOMPARE(text(), QStringLiteral("Polls and voting are available once the wallet is synced."));

    root.harness.pushSynced();
    QVERIFY(empty(false));
    for (const char* name : controls) QVERIFY2(qml_test::PumpUntil([&] { return on(name); }, qml_test::WAIT_BOUND), name);

    root.child("searchBox")->setProperty("text", QStringLiteral("zzz"));
    QVERIFY(empty(true));
    QCOMPARE(text(), QStringLiteral("No poll matches the search."));
    root.child("searchBox")->setProperty("text", QString());
    QVERIFY(empty(false));
    QVERIFY(Click(root.child("completedTabButton")));
    QVERIFY(empty(true));
    const QString press_refresh = QStringLiteral("Press \"Refresh\" to update the list.\nThis may take several minutes.");
    QCOMPARE(text(), press_refresh);
    // A search in a list that was never read has found nothing out.
    root.child("searchBox")->setProperty("text", QStringLiteral("One"));
    QCOMPARE(text(), press_refresh);
}

void QmlPollWiringTests::refreshAndSortButtons()
{
    qt_test::FakeLatch latch;
    PollRoot root;
    qml_test::ScopeExit release([&latch] { latch.open = true; });
    QVERIFY(root.startWithPolls({Poll("01", "One")}));
    const auto can_refresh = [&root] { return root.child("refreshButton")->property("enabled").toBool(); };
    QVERIFY(qml_test::PumpUntil(can_refresh, qml_test::WAIT_BOUND));

    // While polls are available it is off only while the list on show is read.
    root.harness.voting_manager.m_poll_table_latch = &latch;
    QVERIFY(Click(root.child("refreshButton")));
    QVERIFY(!can_refresh());
    QVERIFY(Click(root.child("completedTabButton")));
    QVERIFY(can_refresh());
    QVERIFY(Click(root.child("activeTabButton")));
    QVERIFY(!can_refresh());
    latch.open = true;
    QVERIFY(qml_test::PumpUntil(can_refresh, qml_test::WAIT_BOUND));

    // The menu names every column and marks the one in use.
    QObject* menu = root.child("sortMenu");
    QVERIFY(Click(root.child("sortButton")));
    QVERIFY(qml_test::PumpUntil([&] { return menu->property("visible").toBool(); }, qml_test::WAIT_BOUND));
    const QStringList names{"Title", "Poll Type", "Duration", "Expiration", "Weight Type", "Votes", "Total Weight",
                            "% of Active Vote Weight", "Validated", "Top Answer", "Stale Results"};
    QCOMPARE(menu->property("count").toInt(), static_cast<int>(names.size()));
    const auto item = [&root](int index) { return root.child(("sortItem" + ToString(index)).c_str()); };
    const auto marked = [&](int column, const char* icon) {
        for (int i = 0; i < names.size(); ++i) {
            const QString source = QQmlProperty::read(item(i), QStringLiteral("icon.source")).toUrl().toString();
            if (i == column ? !source.contains(QLatin1String(icon)) : !source.isEmpty()) return false;
        }
        return true;
    };
    for (int i = 0; i < names.size(); ++i) QCOMPARE(item(i)->property("text").toString(), names[i]);
    QVERIFY(marked(PollListModel::Expiration, "ic_arrow_up"));
    QVERIFY(QMetaObject::invokeMethod(item(PollListModel::Expiration), "triggered"));
    QVERIFY(marked(PollListModel::Expiration, "ic_arrow_down"));
    QVERIFY(QMetaObject::invokeMethod(item(PollListModel::Title), "triggered"));
    QVERIFY(marked(PollListModel::Title, "ic_arrow_up"));
}

void QmlPollWiringTests::outOfSyncRefuses()
{
    PollRoot root;
    root.harness.pushSynced();
    QVERIFY(root.start());
    // No connections, so not in sync.
    QVERIFY(!root.fe.provider().clientStatus().inSync());
    QObject* prompt = root.child("resultPrompt");
    QVERIFY(prompt);
    const auto refused = [&] {
        const bool warned = qml_test::PumpUntil([&] { return prompt->property("visible").toBool(); }, 2s);
        const QString title = prompt->property("title").toString();
        QMetaObject::invokeMethod(prompt, "close");
        qml_test::PumpUntil([&] { return !prompt->property("visible").toBool(); }, qml_test::WAIT_BOUND);
        return warned && title == QStringLiteral("Wallet Not In Sync") &&
               root.view().endsWith(QStringLiteral("OverviewView.qml")) &&
               root.child("menuList")->property("currentIndex").toInt() == 0;
    };
    QVERIFY(root.select("PollView.qml"));
    QVERIFY(refused());

    // The overview's poll title asks for the page by the same path.
    QObject* overview = root.child("viewLoader")->property("item").value<QObject*>();
    QVERIFY(QMetaObject::invokeMethod(overview, "navigateRequested", Q_ARG(QString, QStringLiteral("PollView.qml"))));
    QVERIFY(refused());
}
