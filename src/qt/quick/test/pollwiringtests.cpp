// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "pollwiringtests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "polltestutil.h"
#include "qmltestutil.h"
#include "settingsadaptertests.h"

#include <amount.h>
#include <interfaces/researcher.h>
#include <interfaces/voting.h>
#include <interfaces/wallet.h>
#include <qt/guiipcworker.h>
#include <qt/guiutil.h>
#include <qt/quick/clientstatus.h>
#include <qt/quick/clipboard.h>
#include <qt/quick/pollsadapter.h>
#include <qt/quick/pollsubmitter.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/walletopgate.h>
#include <qt/test/modelfakes.h>
#include <qt/voting/votingmodel.h>
#include <util/string.h>

#include <QColor>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QEvent>
#include <QGuiApplication>
#include <QKeySequence>
#include <QList>
#include <QMetaMethod>
#include <QMetaObject>
#include <QPointer>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlExpression>
#include <QQmlProperty>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariant>
#include <QVariantMap>
#include <QWindow>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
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

//! The signal `signature` of a QML object, whose C++ type a test cannot name.
QMetaMethod SignalOf(const QObject* object, const char* signature)
{
    return object->metaObject()->method(object->metaObject()->indexOfSignal(signature));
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

//! Poll types as the core lists them, the unknown one included.
std::vector<interfaces::PollTypeMeta> CoreTypes()
{
    return {{0, "Unknown", "Never shown.", 0, {}},
            {1, "Survey", "About a survey.", 7, {}},
            {2, "Project Listing", "About a project.", 21, {"project_name", "project_url"}},
            {3, "Protocol Development", "About development.", 42, {}},
            {4, "Governance", "About governance.", 21, {}},
            {5, "Marketing", "About marketing.", 21, {}},
            {6, "Outreach", "About outreach.", 21, {}},
            {7, "Community", "About the community.", 21, {}}};
}

//! The place of a type in the create window's list, which leaves Unknown out.
int PlaceOf(interfaces::PollType type)
{
    return static_cast<int>(type) - 1;
}

//! The text item at or below `root` that reads `text`.
QQuickItem* Labelled(QQuickItem* root, const QString& text)
{
    return Items(root, [&text](QQuickItem* item) {
        return item->inherits("QQuickText") && item->property("text").toString() == text;
    }).value(0);
}

//! Whether the text item `name` below `root` takes no markup.
bool IsPlain(QQuickItem* root, const char* name)
{
    QQuickItem* item = Item(root, QString::fromLatin1(name));
    return item && item->property("textFormat").toInt() == Qt::PlainText;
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

//! The root over the fakes, with the main window at a real size: offscreen it
//! is one pixel wide.
struct PollRoot
{
    PollRoot() { qApp->setQuitOnLastWindowClosed(false); }
    ~PollRoot()
    {
        latch.open = true;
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

    //! Pumps until the vote window `window` shows its `count` answers.
    static bool answersShown(QQuickWindow* window, int count)
    {
        QObject* list = Item(window->contentItem(), QStringLiteral("voteOptionsList"));
        return list && qml_test::PumpUntil([&] {
            QQuickItem* last = row(list, count - 1);
            QQuickItem* label = last ? Item(last, QStringLiteral("voteChoiceLabel")) : nullptr;
            return label && label->width() > 0 && last->height() > 0;
        }, qml_test::WAIT_BOUND);
    }
    static QQuickItem* answer(QQuickWindow* window, int index)
    {
        return row(Item(window->contentItem(), QStringLiteral("voteOptionsList")), index);
    }
    //! Clicks the button of the answer `index`, or its text.
    static void pick(QQuickWindow* window, int index, const char* part = "voteChoiceLabel")
    {
        QQuickItem* item = Item(answer(window, index), QString::fromLatin1(part));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier,
                          item->mapToScene(QPointF(8, item->height() / 2)).toPoint());
    }
    //! The answers shown as picked.
    static QList<int> picked(QQuickWindow* window, int count)
    {
        QList<int> indexes;
        for (int i = 0; i < count; ++i) {
            if (Item(answer(window, i), QStringLiteral("voteChoice"))->property("checked").toBool()) indexes << i;
        }
        return indexes;
    }
    static QQuickItem* voteButton(QQuickWindow* window)
    {
        return Item(window->contentItem(), QStringLiteral("submitVoteButton"));
    }
    //! Opens the vote window of the card `index`, picks the first answer and
    //! presses Vote; null when a step failed.
    QQuickWindow* vote(int index)
    {
        QQuickWindow* window = openFromCard(index, "voteButton");
        if (!window || !answersShown(window, 2)) return nullptr;
        pick(window, 0);
        return Click(voteButton(window)) ? window : nullptr;
    }
    //! Closes `window` as the user does and pumps until it is destroyed.
    static bool closeForGood(QQuickWindow* window)
    {
        const QPointer<QQuickWindow> closed = window;
        window->close();
        return qml_test::PumpUntil([&] {
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            return closed.isNull();
        }, qml_test::WAIT_BOUND);
    }

    //! Brings the node in sync with one poll, the core's types and two
    //! projects, and opens the voting page.
    bool startForCreate()
    {
        harness.voting_manager.setPollTypes(CoreTypes());
        harness.voting_manager.m_poll_fee = 50 * COIN;
        harness.voting_manager.setPollResult({interfaces::VotingSubmitStatus::OK, "beef", ""});
        harness.researcher_context.m_whitelist = {{"Alpha", "https://a.example/"}, {"Beta", "https://b.example/"}};
        harness.researcher_context.m_max_project_name = 100;
        harness.researcher_context.m_max_project_url = 500;
        return startWithPolls({Poll("01", "One")});
    }
    //! The page of the create window on show, if its name is `name`.
    static QQuickItem* page(QQuickWindow* window, const char* name)
    {
        QQuickItem* stack = Items(window->contentItem(), [](QQuickItem* i) {
            return i->inherits("QQuickStackView");
        }).value(0);
        QQuickItem* current = stack ? stack->property("currentItem").value<QQuickItem*>() : nullptr;
        return current && current->objectName() == QLatin1String(name) ? current : nullptr;
    }
    static QQuickItem* waitPage(QQuickWindow* window, const char* name)
    {
        qml_test::PumpUntil([&] { return page(window, name) != nullptr; }, qml_test::WAIT_BOUND);
        return page(window, name);
    }
    static bool enabled(QQuickItem* in, const char* name)
    {
        QQuickItem* item = Item(in, QString::fromLatin1(name));
        return item && item->isEnabled();
    }
    static bool set(QQuickItem* in, const char* name, const char* property, const QVariant& value)
    {
        QQuickItem* item = Item(in, QString::fromLatin1(name));
        return item && item->setProperty(property, value);
    }
    static QVariant get(QQuickItem* in, const char* name, const char* property)
    {
        QQuickItem* item = Item(in, QString::fromLatin1(name));
        return item ? item->property(property) : QVariant();
    }
    //! Opens the create window with the page's button; null when it does not
    //! open or its types do not arrive.
    QQuickWindow* openCreate()
    {
        QQuickWindow* window = openBy(child("createPollButton"));
        if (!window || !qml_test::PumpUntil([&] { return enabled(page(window, "typePage"), "nextButton"); }, qml_test::WAIT_BOUND)) {
            return nullptr;
        }
        return window;
    }
    //! Chooses a type on the first page and goes on to the page `next`.
    static QQuickItem* choose(QQuickWindow* window, interfaces::PollType type, const char* next = "detailPage")
    {
        QQuickItem* types = page(window, "typePage");
        if (!types || !set(types, "pollTypeList", "currentIndex", PlaceOf(type))) return nullptr;
        return Click(Item(types, QStringLiteral("nextButton"))) ? waitPage(window, next) : nullptr;
    }
    //! Proposes the project `name` on the project page and goes on.
    static QQuickItem* addProject(QQuickWindow* window, QQuickItem* projects, const char* name, const char* url)
    {
        return set(projects, "addProjectButton", "checked", true) &&
                       set(projects, "projectNameField", "text", QString::fromLatin1(name)) &&
                       set(projects, "projectUrlField", "text", QString::fromLatin1(url)) &&
                       set(projects, "criteriaCheckBox", "checked", true) &&
                       Click(Item(projects, QStringLiteral("nextButton")))
                   ? waitPage(window, "detailPage")
                   : nullptr;
    }
    //! Writes the own answer `index`, once its row is there.
    static bool writeChoice(QQuickItem* details, int index, const char* text)
    {
        QObject* list = Item(details, QStringLiteral("choicesList"));
        // After a removal the view answers with its old rows until it has laid
        // out the new ones.
        const auto made = [&] {
            QQuickItem* item = row(list, index);
            return item && QQmlEngine::contextForObject(item)->contextProperty(QStringLiteral("index")).toInt() == index;
        };
        return qml_test::PumpUntil(made, qml_test::WAIT_BOUND) &&
               set(row(list, index), "choiceField", "text", QString::fromLatin1(text));
    }
    //! Writes a title and an address, all that a Yes/No/Abstain poll needs.
    static bool fill(QQuickItem* details, const char* title)
    {
        return details && set(details, "titleField", "text", QString::fromLatin1(title)) &&
               set(details, "urlField", "text", QStringLiteral("https://t.example"));
    }
    //! Clicks the row `index` of a list, without a mouse: the page may still
    //! be sliding in.
    static bool clickRow(QObject* list, int index)
    {
        QQuickItem* item = row(list, index);
        void* no_event = nullptr;
        return item &&
               QMetaObject::invokeMethod(item, "clicked", QGenericArgument("QQuickMouseEvent*", &no_event)) &&
               list->property("currentIndex").toInt() == index;
    }
    //! The button of `in` that reads "Back".
    static QQuickItem* back(QQuickItem* in)
    {
        return Items(in, [](QQuickItem* item) {
            return item->inherits("QQuickAbstractButton") &&
                   item->property("text").toString() == QStringLiteral("Back");
        }).value(0);
    }
    //! The address of the first link on a page.
    static QString link(QQuickItem* in)
    {
        QQuickItem* item = Items(in, [](QQuickItem* i) { return i->property("urlString").isValid(); }).value(0);
        return item ? item->property("urlString").toString() : QString();
    }
    //! Presses Create Poll and answers the fee question with yes.
    static bool create(QQuickWindow* window)
    {
        QObject* prompt = window->findChild<QObject*>(QStringLiteral("feePrompt"));
        return Click(Item(page(window, "detailPage"), QStringLiteral("createPollButton"))) && prompt &&
               waitShown(prompt, true) && Click(prompt->findChild<QObject*>(QStringLiteral("promptYes")));
    }
    size_t submits() const { return harness.voting_manager.pollCalls().size(); }
    bool waitForSubmits(size_t count)
    {
        return qml_test::PumpUntil([&] { return submits() == count; }, qml_test::WAIT_BOUND) && gateFree() && submits() == count;
    }

    static bool shown(QObject* popup) { return popup->property("visible").toBool(); }
    static bool waitShown(QObject* popup, bool visible)
    {
        return qml_test::PumpUntil([&] { return shown(popup) == visible; }, qml_test::WAIT_BOUND);
    }
    void lock()
    {
        wallet.setPassphrase("right");
        wallet.setLockState(true, true, false);
    }
    static bool enterPassphrase(QObject* dialog)
    {
        QObject* field = dialog->findChild<QObject*>(QStringLiteral("unlockPassphrase"));
        return field && field->setProperty("text", QStringLiteral("right")) &&
               Click(dialog->findChild<QObject*>(QStringLiteral("unlockOk")));
    }
    //! Nothing is left on the modal worker or the serial lane.
    bool settle() { return SettleCalls(worker, fe.callRunner()); }
    //! No wallet operation is open, and no call of one is left.
    bool gateFree()
    {
        return qml_test::PumpUntil([&] { return !fe.provider().walletOps().busy(); }, qml_test::WAIT_BOUND) && settle();
    }
    size_t votes() const { return harness.voting_manager.voteCalls().size(); }

    const bool m_quit{qApp->quitOnLastWindowClosed()};
    //! Its wallet needs no passphrase until a test locks it.
    qml_test::ModelHarness harness{std::make_unique<qt_test::ScriptedWallet>()};
    qt_test::ScriptedWallet& wallet{static_cast<qt_test::ScriptedWallet&>(harness.wallet())};
    qt_test::FakeLatch latch;
    GuiIpcWorker worker{GuiIpcWorker::Role::Modal};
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

    // The vote window: the title, the question, the link and the answer.
    QQuickWindow* vote = root.openFromCard(0, "voteButton");
    QVERIFY(vote);
    QVERIFY(root.answersShown(vote, 1));
    const QList<QQuickItem*> in_vote = Items(vote->contentItem(), is_marked);
    QCOMPARE(in_vote.size(), 4);
    for (QQuickItem* item : in_vote) {
        QVERIFY2(item->property("textFormat").toInt() == Qt::PlainText, qPrintable(item->objectName()));
    }
    QVERIFY(!click_link(vote));
    QCOMPARE(recorder.m_opened.size(), 1);
    QCOMPARE(QUrl(recorder.m_opened.at(0)).toEncoded(), QByteArray("https://example.com/%C3%A4"));

    // What it says of the vote is plain text too: why it failed, and the
    // answer it was sent with.
    const auto is_plain = [](QQuickItem* item) { return item->property("textFormat").toInt() == Qt::PlainText; };
    const QString marks = QString::fromStdString(marked);
    QQuickItem* content = vote->contentItem();
    root.harness.voting_manager.setVoteResult({interfaces::VotingSubmitStatus::FAILED, "", marked});
    root.pick(vote, 0);
    QVERIFY(Click(root.voteButton(vote)));
    QVERIFY(qml_test::PumpUntil([&] { return Text(content, "voteFailure") == marks; }, qml_test::WAIT_BOUND));
    QVERIFY(is_plain(Item(content, QStringLiteral("voteFailure"))));
    QCOMPARE(Text(content, "votedAnswers"), marks);
    QVERIFY(is_plain(Item(content, QStringLiteral("votedAnswers"))));

    // Its link opens the checked address, as the details window's does.
    window = root.openFromCard(1, "voteButton");
    QVERIFY(window);
    QVERIFY(root.answersShown(window, 2));
    QVERIFY(click_link(window));
    QCOMPARE(recorder.m_opened.size(), 2);
    QCOMPARE(QUrl(recorder.m_opened.at(1)).toEncoded(), QByteArray("https://example.com/%C3%A4"));
}

void QmlPollWiringTests::windowsOutliveThePage()
{
    for (const char* button : {"detailsButton", "voteButton", "createPollButton"}) {
        PollRoot root;
        root.harness.voting_manager.setPollTypes(CoreTypes());
        QVERIFY(root.startWithPolls({Poll("01", "Kept")}));
        const bool create = QLatin1String(button) == QLatin1String("createPollButton");
        const QPointer<QQuickWindow> window =
            create ? root.openBy(root.child(button)) : root.openFromCard(0, button);
        QVERIFY2(window, button);
        if (create) {
            QVERIFY(qml_test::PumpUntil([&] {
                return PollRoot::enabled(PollRoot::page(window, "typePage"), "nextButton");
            }, qml_test::WAIT_BOUND));
        }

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
    const auto top = [&root] { return root.child("pollList")->property("y").toReal(); };
    const qreal without_notice = top();

    root.harness.push([](interfaces::GuiStateSnapshot& next) { next.out_of_sync = true; });
    QVERIFY(root.child("pollView"));
    for (const char* name : controls) QVERIFY2(!on(name), name);
    // The polls stay, below a line that says they may be old.
    QVERIFY(qml_test::PumpUntil([&] { return top() > without_notice; }, qml_test::WAIT_BOUND));
    QVERIFY(!shown("noPolls"));
    QVERIFY(shown("outOfSyncNotice"));
    QVERIFY(shown("activeCount"));
    QCOMPARE(root.child("pollList")->property("count").toInt(), 1);

    root.harness.pushSynced();
    QVERIFY(qml_test::PumpUntil([&] { return top() == without_notice; }, qml_test::WAIT_BOUND));
    QVERIFY(!shown("outOfSyncNotice"));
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

    root.harness.push([](interfaces::GuiStateSnapshot& next) { next.out_of_sync = true; });
    QVERIFY(!shown("outOfSyncNotice"));
    QCOMPARE(text(), QStringLiteral("Polls and voting are available once the wallet is synced."));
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

void QmlPollWiringTests::voteWindow()
{
    using Status = interfaces::VotingSubmitStatus;
    interfaces::PollTableItem one = Poll("01", "One", FAR_END);
    one.choices = {{"A", 1, 1}, {"B", 1, 3}, {"C", 1, 2}};
    interfaces::PollTableItem many = Poll("02", "Many", FAR_END + 1);
    many.choices = one.choices;
    many.multiple_choice = true;
    PollRoot root;
    QVERIFY(root.startWithPolls({one, many}));
    root.harness.voting_manager.setVoteResult({Status::OK, "aa", ""});

    // One choice: the last one picked, by its text or its button.
    QQuickWindow* window = root.openFromCard(0, "voteButton");
    QVERIFY(window);
    QVERIFY(root.answersShown(window, 3));
    QVERIFY(!root.voteButton(window)->isEnabled());
    root.pick(window, 1);
    root.pick(window, 2, "voteChoice");
    QCOMPARE(root.picked(window, 3), QList<int>({2}));
    QVERIFY(Click(root.voteButton(window)));
    QVERIFY(qml_test::PumpUntil([&] { return root.votes() == 1; }, qml_test::WAIT_BOUND));
    QCOMPARE(root.harness.voting_manager.voteCalls()[0].poll_txid, std::string("01"));
    QVERIFY(root.harness.voting_manager.voteCalls()[0].choice_offsets == (std::vector<uint8_t>{2}));
    QVERIFY(root.closeForGood(window));

    // Many choices; the first vote fails.
    root.harness.voting_manager.setVoteResult({Status::FAILED, "", "No luck."});
    window = root.openFromCard(1, "voteButton");
    QVERIFY(window);
    QVERIFY(root.answersShown(window, 3));
    root.pick(window, 2);
    root.pick(window, 1);
    root.pick(window, 1);
    root.pick(window, 0, "voteChoice");
    QCOMPARE(root.picked(window, 3), QList<int>({0, 2}));
    QVERIFY(Click(root.voteButton(window)));
    QQuickItem* content = window->contentItem();
    QVERIFY(qml_test::PumpUntil([&] { return Text(content, "voteFailure") == QStringLiteral("No luck."); }, qml_test::WAIT_BOUND));
    QVERIFY(root.harness.voting_manager.voteCalls()[1].choice_offsets == (std::vector<uint8_t>{0, 2}));
    QCOMPARE(root.picked(window, 3), QList<int>({0, 2}));
    QVERIFY(!Item(content, QStringLiteral("voteSummary"))->isVisible());

    // The next one goes through with the same answers.
    root.harness.voting_manager.setVoteResult({Status::OK, "beef", ""});
    QVERIFY(Click(root.voteButton(window)));
    // The old failure goes at the press, not at the result.
    QCOMPARE(Text(content, "voteFailure"), QString());
    QVERIFY(qml_test::PumpUntil([&] { return Item(content, QStringLiteral("voteSummary"))->isVisible(); }, qml_test::WAIT_BOUND));
    QVERIFY(root.harness.voting_manager.voteCalls()[2].choice_offsets == (std::vector<uint8_t>{0, 2}));
    QCOMPARE(Text(content, "voteFailure"), QString());
    QCOMPARE(Text(content, "pollTitleLabel"), QStringLiteral("Many"));
    QCOMPARE(Text(content, "votedAnswers"), QStringLiteral("A\nC"));
    QCOMPARE(Text(content, "voteIdLabel"), QStringLiteral("beef"));
    QVERIFY(!root.voteButton(window)->isVisible());
    QVERIFY(Click(Item(content, QStringLiteral("copyVoteIdButton"))));
    QCOMPARE(root.fe.provider().clipboard().lastText(), QStringLiteral("beef"));
}

// The page's list is sorted, searched and read again while a vote window is
// open: the vote is for the poll and the answer the window shows.
void QmlPollWiringTests::voteAfterTheListMoved()
{
    interfaces::PollTableItem one = Poll("01", "One", FAR_END);
    one.choices = {{"A", 1, 1}, {"B", 1, 3}, {"C", 1, 2}};
    const interfaces::PollTableItem two = Poll("02", "Two", FAR_END + 1);
    PollRoot root;
    QVERIFY(root.startWithPolls({one, two}));
    PollsAdapter& polls = root.fe.provider().polls();
    QQuickWindow* window = root.openFromCard(0, "voteButton");
    QVERIFY(window);
    QVERIFY(root.answersShown(window, 3));
    root.pick(window, 1);

    // Another order, another first poll, and then the poll itself is gone.
    polls.chooseSort(PollListModel::Title);
    polls.chooseSort(PollListModel::Title);
    root.harness.voting_manager.setPolls(interfaces::ACTIVE, {Poll("03", "Zed", FAR_END - 1), two});
    polls.tick();
    QVERIFY(qml_test::PumpUntil([&] { return Ids(polls.activePolls()) == QStringList({"03", "02"}); }, qml_test::WAIT_BOUND));
    polls.setSearchText(QStringLiteral("two"));
    QCOMPARE(Ids(polls.activePolls()), QStringList({"02"}));
    qml_test::PumpFor(30ms);

    QQuickItem* content = window->contentItem();
    QCOMPARE(Text(content, "pollTitleLabel"), QStringLiteral("One"));
    QVERIFY(root.answersShown(window, 3));
    QCOMPARE(root.picked(window, 3), QList<int>({1}));
    root.harness.voting_manager.setVoteResult({interfaces::VotingSubmitStatus::OK, "beef", ""});
    QVERIFY(Click(root.voteButton(window)));
    QVERIFY(qml_test::PumpUntil([&] { return Item(content, QStringLiteral("voteSummary"))->isVisible(); }, qml_test::WAIT_BOUND));
    QVERIFY(root.gateFree());
    const auto calls = root.harness.voting_manager.voteCalls();
    QCOMPARE(calls.size(), size_t{1});
    QCOMPARE(calls[0].poll_txid, std::string("01"));
    QVERIFY(calls[0].choice_offsets == (std::vector<uint8_t>{1}));
    QCOMPARE(Text(content, "votedAnswers"), QStringLiteral("B"));

    // The one card left opens its own poll.
    QVERIFY(qml_test::PumpUntil([&] {
        return root.card(0) && Text(root.card(0), "titleLabel") == QStringLiteral("Two");
    }, qml_test::WAIT_BOUND));
    window = root.openFromCard(0, "voteButton");
    QVERIFY(window);
    QCOMPARE(Text(window->contentItem(), "pollTitleLabel"), QStringLiteral("Two"));
}

// While a vote is sent it can be neither sent again nor changed.
void QmlPollWiringTests::oneVoteAtATime()
{
    PollRoot root;
    QVERIFY(root.startWithPolls({Poll("01", "One")}));
    root.harness.voting_manager.setVoteResult({interfaces::VotingSubmitStatus::OK, "beef", ""});
    root.latch.open = false;
    root.harness.voting_manager.m_vote_latch = &root.latch;
    QQuickWindow* window = root.vote(0);
    QVERIFY(window);
    QVERIFY(qml_test::PumpUntil([&] { return root.votes() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(!root.voteButton(window)->isEnabled());
    root.pick(window, 1);
    root.pick(window, 1, "voteChoice");
    QCOMPARE(root.picked(window, 2), QList<int>({0}));
    root.latch.open = true;

    QQuickItem* content = window->contentItem();
    QVERIFY(qml_test::PumpUntil([&] { return Item(content, QStringLiteral("voteSummary"))->isVisible(); }, qml_test::WAIT_BOUND));
    QCOMPARE(Text(content, "votedAnswers"), QStringLiteral("Yes"));
    QVERIFY(root.gateFree());
    QCOMPARE(root.votes(), size_t{1});
}

// Two vote windows: each has its own prompt and its own result.
void QmlPollWiringTests::twoVoteWindows()
{
    using Status = interfaces::VotingSubmitStatus;
    PollRoot root;
    QVERIFY(root.startWithPolls({Poll("01", "One", FAR_END), Poll("02", "Two", FAR_END + 1)}));
    root.lock();
    const auto dialog = [](QQuickWindow* window) {
        return window->findChild<QObject*>(QStringLiteral("unlockDialog"));
    };
    const auto summary = [](QQuickWindow* window) {
        return Item(window->contentItem(), QStringLiteral("voteSummary"))->isVisible();
    };
    const auto failure = [](QQuickWindow* window) { return Text(window->contentItem(), "voteFailure"); };

    QQuickWindow* first = root.vote(0);
    QVERIFY(first);
    QVERIFY(root.waitShown(dialog(first), true));
    QQuickWindow* second = root.vote(1);
    QVERIFY(second);
    QVERIFY(qml_test::PumpUntil([&] { return !failure(second).isEmpty(); }, qml_test::WAIT_BOUND));
    QVERIFY(root.settle());
    const QString busy = failure(second);
    QCOMPARE(failure(first), QString());
    QVERIFY(!root.shown(dialog(second)));
    QVERIFY(root.shown(dialog(first)));

    root.harness.voting_manager.setVoteResult({Status::OK, "aa", ""});
    QVERIFY(root.enterPassphrase(dialog(first)));
    QVERIFY(qml_test::PumpUntil([&] { return summary(first); }, qml_test::WAIT_BOUND));
    QVERIFY(root.gateFree());
    QCOMPARE(root.votes(), size_t{1});
    QCOMPARE(root.harness.voting_manager.voteCalls()[0].poll_txid, std::string("01"));
    QVERIFY(!summary(second));
    QCOMPARE(failure(second), busy);

    // Now the second one's turn.
    root.harness.voting_manager.setVoteResult({Status::OK, "bb", ""});
    QVERIFY(Click(root.voteButton(second)));
    QVERIFY(root.waitShown(dialog(second), true));
    QVERIFY(!root.shown(dialog(first)));
    QVERIFY(root.enterPassphrase(dialog(second)));
    QVERIFY(qml_test::PumpUntil([&] { return summary(second); }, qml_test::WAIT_BOUND));
    QVERIFY(root.gateFree());
    QCOMPARE(root.votes(), size_t{2});
    QCOMPARE(root.harness.voting_manager.voteCalls()[1].poll_txid, std::string("02"));
    QCOMPARE(Text(second->contentItem(), "voteIdLabel"), QStringLiteral("bb"));
    QCOMPARE(Text(first->contentItem(), "voteIdLabel"), QStringLiteral("aa"));
}

void QmlPollWiringTests::noVoteAfterTheDetach()
{
    PollRoot root;
    QVERIFY(root.startWithPolls({Poll("01", "One")}));
    PollSubmitter& actions = root.fe.provider().pollActions();
    QVERIFY(actions.vote(QStringLiteral("01"), QStringLiteral("One"), {0}) != 0);
    QVERIFY(qml_test::PumpUntil([&] { return root.votes() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(root.gateFree());

    root.fe.detachModels();
    QCOMPARE(actions.vote(QStringLiteral("01"), QStringLiteral("One"), {0}), quint64{0});
    // The detach closed the call runner, so no call can follow.
    QCOMPARE(root.votes(), size_t{1});
}

void QmlPollWiringTests::promptInItsWindow()
{
    PollRoot root;
    QVERIFY(root.startWithPolls({Poll("01", "One")}));
    root.lock();
    // Looked up while no poll window, which has one of the same name, is open.
    QObject* main_dialog = root.child("unlockDialog");
    QVERIFY(main_dialog);

    QQuickWindow* window = root.vote(0);
    QVERIFY(window);
    QObject* dialog = window->findChild<QObject*>(QStringLiteral("unlockDialog"));
    QVERIFY(dialog);
    QVERIFY(root.waitShown(dialog, true));
    QVERIFY(!root.shown(main_dialog));
    QVERIFY(Click(dialog->findChild<QObject*>(QStringLiteral("unlockCancel"))));
    QVERIFY(root.waitShown(dialog, false));
    QVERIFY(root.gateFree());

    // A send's request, with the vote window still open.
    WalletOpGate& gate = root.fe.provider().walletOps();
    const quint64 id = gate.begin(CapabilityKind::Send, [](quint64) {}, [](quint64, WalletOpGate::Result) {});
    QVERIFY(id != 0);
    QVERIFY(root.waitShown(main_dialog, true));
    QVERIFY(!root.shown(dialog));
    QVERIFY(gate.cancelUnlock(id));
    QVERIFY(root.waitShown(main_dialog, false));
}

void QmlPollWiringTests::closedAtPassphrase()
{
    PollRoot root;
    QVERIFY(root.startWithPolls({Poll("01", "One")}));
    root.lock();
    QObject* main_dialog = root.child("unlockDialog");
    QObject* result_prompt = root.child("resultPrompt");
    QVERIFY(main_dialog);
    QVERIFY(result_prompt);
    QSignalSpy main_opened(main_dialog, SignalOf(main_dialog, "aboutToShow()"));
    QSignalSpy result_opened(result_prompt, SignalOf(result_prompt, "aboutToShow()"));
    QVERIFY(main_opened.isValid());
    QVERIFY(result_opened.isValid());
    // Presses Vote and returns its window once the read of the lock state is
    // held.
    const auto vote_with_read_held = [&]() -> QQuickWindow* {
        root.latch.open = false;
        root.wallet.m_read_latch = &root.latch;
        const int reads = root.wallet.lockStateCalls();
        QQuickWindow* window = root.vote(0);
        if (!qml_test::PumpUntil([&] { return root.wallet.lockStateCalls() > reads; }, qml_test::WAIT_BOUND)) return nullptr;
        return window;
    };
    const auto release_read = [&] {
        root.latch.open = true;
        root.wallet.m_read_latch = nullptr;
    };

    // (1) While the lock state is read, for a wallet that then needs the
    // passphrase and for one that does not.
    for (const bool locked : {true, false}) {
        root.wallet.setLockState(true, locked, false);
        QQuickWindow* window = vote_with_read_held();
        QVERIFY(window);
        QVERIFY(root.closeForGood(window));
        release_read();
        QVERIFY(root.gateFree());
        QCOMPARE(main_opened.count(), 0);
        QCOMPARE(root.votes(), size_t{0});
    }
    root.lock();

    // (2) With the prompt open.
    QQuickWindow* window = root.vote(0);
    QVERIFY(window);
    QVERIFY(root.waitShown(window->findChild<QObject*>(QStringLiteral("unlockDialog")), true));
    QVERIFY(root.closeForGood(window));
    QVERIFY(root.gateFree());
    QCOMPARE(root.votes(), size_t{0});

    // (3) While the passphrase is checked: the request ends with the check.
    root.latch.open = false;
    root.wallet.m_ignore_cancel = true;
    root.wallet.m_begin_latch = &root.latch;
    window = root.vote(0);
    QVERIFY(window);
    QObject* dialog = window->findChild<QObject*>(QStringLiteral("unlockDialog"));
    QVERIFY(root.waitShown(dialog, true));
    QVERIFY(root.enterPassphrase(dialog));
    QVERIFY(qml_test::PumpUntil([&] { return root.wallet.beginCalls() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(root.closeForGood(window));
    QVERIFY(qml_test::PumpUntil([&] { return root.wallet.m_saw_cancel.load(); }, qml_test::WAIT_BOUND));
    QVERIFY(root.fe.provider().walletOps().busy());
    root.latch.open = true;
    QVERIFY(root.gateFree());
    root.wallet.m_begin_latch = nullptr;
    QCOMPARE(root.votes(), size_t{0});
    QVERIFY(qml_test::PumpUntil([&] { return !root.wallet.capability(); }, qml_test::WAIT_BOUND));

    // Hidden, as with the main window to the tray, the vote goes on.
    root.lock();
    window = vote_with_read_held();
    QVERIFY(window);
    window->hide();
    qml_test::PumpFor(30ms);
    release_read();
    dialog = window->findChild<QObject*>(QStringLiteral("unlockDialog"));
    QVERIFY(root.waitShown(dialog, true));
    window->show();
    QVERIFY(root.enterPassphrase(dialog));
    QVERIFY(qml_test::PumpUntil([&] { return root.votes() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(root.gateFree());
    QCOMPARE(root.votes(), size_t{1});
    QCOMPARE(main_opened.count(), 0);
    QCOMPARE(result_opened.count(), 0);
}

void QmlPollWiringTests::closedDuringSend()
{
    using Status = interfaces::VotingSubmitStatus;
    PollRoot root;
    QVERIFY(root.startWithPolls({Poll("01", "One")}));
    QObject* prompt = root.child("resultPrompt");
    QVERIFY(prompt);
    QSignalSpy opened(prompt, SignalOf(prompt, "aboutToShow()"));
    QSignalSpy after_close(&root.fe.provider().pollActions(), &PollSubmitter::resultAfterClose);
    root.harness.voting_manager.m_vote_latch = &root.latch;

    const std::vector<interfaces::VotingSubmitResult> results{{Status::OK, "beef", ""},
                                                              {Status::FAILED, "", "No luck."}};
    int count = 0;
    for (const interfaces::VotingSubmitResult& result : results) {
        root.latch.open = false;
        root.harness.voting_manager.setVoteResult(result);
        QQuickWindow* window = root.vote(0);
        QVERIFY(window);
        ++count;
        QVERIFY(qml_test::PumpUntil([&] { return root.votes() == static_cast<size_t>(count); }, qml_test::WAIT_BOUND));
        QVERIFY(root.closeForGood(window));
        QCOMPARE(opened.count(), count - 1);
        root.latch.open = true;

        QVERIFY(root.waitShown(prompt, true));
        QCOMPARE(after_close.count(), count);
        QCOMPARE(after_close.last().at(2).toBool(), result.status != Status::OK);
        QCOMPARE(prompt->property("title").toString(), result.status == Status::OK
                                                            ? QStringLiteral("Vote Submitted")
                                                            : QStringLiteral("Your vote was not sent"));
        const QString text = prompt->property("text").toString();
        QVERIFY2(text.contains(QStringLiteral("One")), qPrintable(text));
        QVERIFY2(text.contains(QString::fromStdString(result.txid + result.error)), qPrintable(text));
        QVERIFY(QMetaObject::invokeMethod(prompt, "close"));
        QVERIFY(root.waitShown(prompt, false));
        QVERIFY(root.gateFree());
        QCOMPARE(opened.count(), count);
        QCOMPARE(root.votes(), static_cast<size_t>(count));
    }
}

void QmlPollWiringTests::typesFromCore()
{
    PollRoot root;
    QVERIFY(root.startForCreate());
    std::vector<interfaces::PollTypeMeta> types = CoreTypes();
    types[1].name = "Renamed";
    types.push_back({8, "Extra", "About the extra one.", 33, {}});
    root.harness.voting_manager.setPollTypes(types);

    QQuickWindow* window = root.openCreate();
    QVERIFY(window);
    QQuickWindow* second = root.openCreate();
    QVERIFY(second);
    QQuickItem* page = root.page(window, "typePage");
    QCOMPARE(root.get(page, "pollTypeList", "count").toInt(), static_cast<int>(types.size()) - 1);
    QCOMPARE(root.link(page), QStringLiteral("https://gridcoin.us/wiki/voting.html"));
    for (int i = 1; i < static_cast<int>(types.size()); ++i) {
        QVERIFY(root.set(page, "pollTypeList", "currentIndex", i - 1));
        QCOMPARE(root.get(page, "pollTypeList", "displayText").toString(), QString::fromStdString(types[i].name));
        QCOMPARE(Text(page, "pollTypeDescription"), QString::fromStdString(types[i].description));
        const QString days = Text(page, "pollMinDays");
        QVERIFY2(days.contains(QString::number(types[i].min_duration_days)), qPrintable(days));
    }
    QVERIFY(IsPlain(page, "pollTypeDescription"));

    // In the open list, Return takes the marked type and stays on the page.
    const int last = root.get(page, "pollTypeList", "currentIndex").toInt();
    window->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(window));
    QQuickItem* type_list = Item(page, QStringLiteral("pollTypeList"));
    QObject* popup = type_list->property("popup").value<QObject*>();
    QVERIFY(popup);
    type_list->forceActiveFocus();
    // An active window can get its focus item later (seen with Qt 6.9.3), and a
    // key that comes before that opens nothing.
    QVERIFY(qml_test::PumpUntil([&] { return type_list->hasActiveFocus(); }, qml_test::WAIT_BOUND));
    for (const auto& [arrow, index] : {std::pair{Qt::Key_Up, last - 1}, std::pair{Qt::Key_Down, last}}) {
        QTest::keyClick(window, Qt::Key_Space);
        QVERIFY(qml_test::PumpUntil([&] { return popup->property("opened").toBool(); }, qml_test::WAIT_BOUND));
        QTest::keyClick(window, arrow);
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(qml_test::PumpUntil([&] { return !popup->property("visible").toBool(); }, qml_test::WAIT_BOUND));
        QCOMPARE(root.get(page, "pollTypeList", "currentIndex").toInt(), index);
        QVERIFY(!root.page(window, "detailPage"));
    }
    // With the list closed, it goes on.
    QTest::keyClick(window, Qt::Key_Return);
    QQuickItem* details = root.waitPage(window, "detailPage");
    QVERIFY(details);
    QCOMPARE(Text(details, "chosenPollType"), QStringLiteral("Extra"));
    QVERIFY(IsPlain(details, "chosenPollType"));
    QCOMPARE(root.get(details, "durationField", "from").toInt(), 33);

    // Polls stop being available, on the last page and on the first.
    QVERIFY(root.set(details, "titleField", "text", QStringLiteral("T")));
    QVERIFY(root.set(details, "urlField", "text", QStringLiteral("https://t.example")));
    QVERIFY(root.enabled(details, "createPollButton"));
    root.harness.push([](interfaces::GuiStateSnapshot& next) { next.out_of_sync = true; });
    for (QQuickWindow* open : {window, second}) {
        QVERIFY(qml_test::PumpUntil([&] {
            return Text(open->contentItem(), "createMessage") ==
                   QStringLiteral("Polls and voting are available once the wallet is synced.");
        }, qml_test::WAIT_BOUND));
        QVERIFY(Item(open->contentItem(), QStringLiteral("createMessage"))->isVisible());
    }
    QVERIFY(!root.enabled(details, "createPollButton"));
    QVERIFY(!root.enabled(root.page(second, "typePage"), "nextButton"));
    root.harness.pushSynced();
    QVERIFY(qml_test::PumpUntil([&] { return root.enabled(details, "createPollButton"); }, qml_test::WAIT_BOUND));
    QCOMPARE(Text(window->contentItem(), "createMessage"), QString());
    QVERIFY(root.closeForGood(second));
    QVERIFY(root.closeForGood(window));

    // No types, and a read that fails at its first call and at a later one.
    const auto shows_failure = [&] {
        QQuickWindow* opened = root.openBy(root.child("createPollButton"));
        return opened && qml_test::PumpUntil([&] {
            return Text(opened->contentItem(), "createMessage").contains(QStringLiteral("could not be read"));
        }, qml_test::WAIT_BOUND) && !root.enabled(root.page(opened, "typePage"), "nextButton") && root.closeForGood(opened);
    };
    const size_t failures = qml_test::g_failed.size();
    root.harness.voting_manager.setPollTypes({});
    QVERIFY(shows_failure());
    root.harness.voting_manager.setPollTypes(types);
    root.harness.voting_manager.setPollFormHook([] { throw std::runtime_error("x"); });
    QVERIFY(shows_failure());
    root.harness.voting_manager.setPollFormHook([] { throw 1; });
    QVERIFY(shows_failure());
    root.harness.voting_manager.setPollFormHook({});
    root.harness.researcher_context.m_whitelist_hook = [] { throw std::runtime_error("x"); };
    QVERIFY(shows_failure());
    QCOMPARE(qml_test::g_failed.size(), failures);
    QCOMPARE(root.disconnects.load(), 0);
}

// A window whose read brought no types reads them again once polls are back.
void QmlPollWiringTests::typesReadAgain()
{
    PollRoot root;
    QVERIFY(root.startForCreate());
    root.harness.voting_manager.setPollTypes({});
    root.latch.open = false;
    root.harness.voting_manager.setPollFormHook([&root] { root.latch.wait(); });
    QQuickWindow* window = root.openBy(root.child("createPollButton"));
    QVERIFY(window);
    // Nothing has failed while the read is on its way.
    QCOMPARE(Text(window->contentItem(), "createMessage"), QString());
    root.latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] {
        return Text(window->contentItem(), "createMessage").contains(QStringLiteral("could not be read"));
    }, qml_test::WAIT_BOUND));
    root.harness.voting_manager.setPollTypes(CoreTypes());
    root.harness.push([](interfaces::GuiStateSnapshot& next) { next.out_of_sync = true; });
    root.harness.pushSynced();
    QVERIFY(qml_test::PumpUntil([&] { return root.enabled(root.page(window, "typePage"), "nextButton"); }, qml_test::WAIT_BOUND));
    QCOMPARE(Text(window->contentItem(), "createMessage"), QString());
}

// The front end gives PollActions its test for a lost connection.
void QmlPollWiringTests::lostConnectionReachesTheFrontEnd()
{
    PollRoot root;
    QVERIFY(root.startForCreate());
    root.harness.voting_manager.setPollFormHook(
        [] { throw std::runtime_error("IPC client method called after disconnect."); });
    QVERIFY(root.fe.provider().pollActions().readPollForm() != 0);
    QVERIFY(qml_test::PumpUntil([&] { return root.disconnects.load() == 1; }, qml_test::WAIT_BOUND));
}

void QmlPollWiringTests::limitsAndLocks()
{
    PollRoot root;
    QVERIFY(root.startForCreate());
    size_t sent = 0;
    for (const interfaces::PollTypeMeta& meta : CoreTypes()) {
        const auto type = static_cast<interfaces::PollType>(meta.type);
        if (type == interfaces::PollType::UNKNOWN) continue;
        const bool survey = type == interfaces::PollType::SURVEY;
        const bool project = type == interfaces::PollType::PROJECT;
        QQuickWindow* window = root.openCreate();
        QVERIFY2(window, meta.name.c_str());
        QQuickItem* details = root.choose(window, type, project ? "projectPage" : "detailPage");
        QVERIFY2(details, meta.name.c_str());
        if (project) details = root.addProject(window, details, "P", "https://p.example");
        QVERIFY2(details, meta.name.c_str());
        QCOMPARE(root.get(details, "durationField", "from").toInt(), meta.min_duration_days);
        QCOMPARE(root.get(details, "durationField", "value").toInt(), meta.min_duration_days);
        QCOMPARE(root.get(details, "durationField", "to").toInt(), 90);
        QVERIFY2(root.enabled(details, "weightTypeList") == survey, meta.name.c_str());
        QCOMPARE(root.get(details, "weightTypeList", "currentIndex").toInt(), survey ? 0 : 1);
        QVERIFY2(root.enabled(details, "responseTypeList") == !project, meta.name.c_str());
        QCOMPARE(root.get(details, "responseTypeList", "currentIndex").toInt(), 0);
        QVERIFY2(Reads(details, QStringLiteral("Some fields are locked for the selected poll type.")) == !survey,
                 meta.name.c_str());
        // The type chosen is the type sent.
        QVERIFY2(root.fill(details, "T"), meta.name.c_str());
        QVERIFY2(root.create(window), meta.name.c_str());
        QVERIFY2(root.waitForSubmits(++sent), meta.name.c_str());
        QCOMPARE(root.harness.voting_manager.pollCalls().back().poll.type, meta.type);
        QVERIFY(root.closeForGood(window));
    }

    QQuickWindow* window = root.openCreate();
    QVERIFY(window);
    QQuickItem* details = root.choose(window, interfaces::PollType::SURVEY);
    QVERIFY(details);
    QCOMPARE(root.get(details, "titleField", "maximumLength").toInt(), 80);
    QCOMPARE(root.get(details, "questionField", "maximumLength").toInt(), 100);
    QCOMPARE(root.get(details, "urlField", "maximumLength").toInt(), 100);

    // Yes/No/Abstain needs a title and an address, and no answers.
    const auto can_create = [&] { return root.enabled(details, "createPollButton"); };
    QVERIFY(!can_create());
    QVERIFY(root.set(details, "titleField", "text", QStringLiteral("T")));
    QVERIFY(!can_create());
    QVERIFY(root.set(details, "urlField", "text", QStringLiteral("https://t.example")));
    QVERIFY(can_create());
    QVERIFY(root.set(details, "titleField", "text", QStringLiteral("  ")));
    QVERIFY(!can_create());
    QVERIFY(root.set(details, "titleField", "text", QStringLiteral("T")));
    QVERIFY(root.set(details, "urlField", "text", QStringLiteral("  ")));
    QVERIFY(!can_create());
    QVERIFY(root.set(details, "urlField", "text", QStringLiteral("https://t.example")));

    // Own answers: 2 to 20, none of them empty.
    QObject* choices = Item(details, QStringLiteral("choicesList"));
    const auto count = [&] { return choices->property("count").toInt(); };
    QVERIFY(!Reads(details, QStringLiteral("Choices:")));
    QVERIFY(!qobject_cast<QQuickItem*>(choices)->isVisible());
    QVERIFY(root.set(details, "responseTypeList", "currentIndex", 1));
    QVERIFY(Reads(details, QStringLiteral("Choices:")));
    QVERIFY(qobject_cast<QQuickItem*>(choices)->isVisible());
    QCOMPARE(count(), 2);
    QVERIFY(!can_create());
    QVERIFY(root.writeChoice(details, 0, "A"));
    QVERIFY(root.writeChoice(details, 1, "  "));
    QVERIFY(!can_create());
    QVERIFY(root.writeChoice(details, 1, "B"));
    QVERIFY(can_create());
    QCOMPARE(root.get(root.row(choices, 0), "choiceField", "maximumLength").toInt(), 100);
    QVERIFY(Click(Item(details, QStringLiteral("removeChoiceButton"))));
    QCOMPARE(count(), 1);
    QVERIFY(!can_create());
    QQuickItem* add = Item(details, QStringLiteral("addChoiceButton"));
    for (int i = 0; i < 30 && Click(add); ++i) {
        QVERIFY(root.writeChoice(details, count() - 1, "C"));
    }
    QCOMPARE(count(), 20);
    QVERIFY(can_create());
}

// The remove button takes away the row the user clicked, and the others are
// sent in their order.
void QmlPollWiringTests::answerRows()
{
    PollRoot root;
    QVERIFY(root.startForCreate());
    QQuickWindow* window = root.openCreate();
    QVERIFY(window);
    QQuickItem* details = root.choose(window, interfaces::PollType::SURVEY);
    QVERIFY(root.fill(details, "T"));
    QVERIFY(root.set(details, "responseTypeList", "currentIndex", 2));
    QVERIFY(Click(Item(details, QStringLiteral("addChoiceButton"))));
    QVERIFY(root.writeChoice(details, 0, "A"));
    QVERIFY(root.writeChoice(details, 1, "B"));
    QVERIFY(root.writeChoice(details, 2, "C"));
    QObject* choices = Item(details, QStringLiteral("choicesList"));

    // Tab goes from answer to answer, and from the last one to Back.
    window->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(window));
    const auto has_focus = [](QQuickItem* item) {
        return item && qml_test::PumpUntil([&] { return item->hasActiveFocus(); }, qml_test::WAIT_BOUND);
    };
    QQuickItem* answer = Item(root.row(choices, 0), QStringLiteral("choiceField"));
    QVERIFY(answer);
    answer->forceActiveFocus();
    QVERIFY(has_focus(answer));
    for (const int next : {1, 2}) {
        QTest::keyClick(window, Qt::Key_Tab);
        QVERIFY(has_focus(Item(root.row(choices, next), QStringLiteral("choiceField"))));
    }
    QTest::keyClick(window, Qt::Key_Tab);
    QVERIFY(has_focus(root.back(details)));

    QVERIFY(root.clickRow(choices, 1));
    QVERIFY(Click(Item(details, QStringLiteral("removeChoiceButton"))));
    QCOMPARE(choices->property("count").toInt(), 2);
    QVERIFY(root.create(window));
    QVERIFY(root.waitForSubmits(1));
    const interfaces::PollSubmission poll = root.harness.voting_manager.pollCalls()[0].poll;
    QVERIFY(poll.choices == (std::vector<std::string>{"A", "C"}));
    QCOMPARE(poll.response_type, 3);
}

void QmlPollWiringTests::projectPoll()
{
    PollRoot root;
    QVERIFY(root.startForCreate());
    const auto next_on = [&](QQuickItem* page) { return root.enabled(page, "nextButton"); };
    size_t sent = 0;
    for (const bool v3 : {true, false}) {
        root.harness.voting_manager.m_poll_v3 = v3;

        // Add one.
        QQuickWindow* window = root.openCreate();
        QVERIFY(window);
        QVERIFY(root.harness.researcher_context.m_whitelist_thread.load() != std::thread::id());
        QVERIFY(root.harness.researcher_context.m_whitelist_thread.load() != std::this_thread::get_id());
        QQuickItem* page = root.choose(window, interfaces::PollType::PROJECT, "projectPage");
        QVERIFY(page);
        QCOMPARE(root.get(page, "projectNameField", "maximumLength").toInt(), 100);
        QCOMPARE(root.get(page, "projectUrlField", "maximumLength").toInt(), 500);
        QCOMPARE(root.link(page), QStringLiteral("https://gridcoin.us/wiki/whitelist-process"));
        QVERIFY(!next_on(page));
        QVERIFY(root.set(page, "addProjectButton", "checked", true));
        QVERIFY(root.set(page, "projectNameField", "text", QStringLiteral("New")));
        QVERIFY(root.set(page, "criteriaCheckBox", "checked", true));
        QVERIFY(!next_on(page));
        QVERIFY(root.set(page, "projectUrlField", "text", QStringLiteral("https://n.example")));
        QVERIFY(next_on(page));
        for (const char* field : {"projectNameField", "projectUrlField"}) {
            const QVariant text = root.get(page, field, "text");
            QVERIFY(root.set(page, field, "text", QStringLiteral("  ")));
            QVERIFY2(!next_on(page), field);
            QVERIFY(root.set(page, field, "text", text));
            QVERIFY2(next_on(page), field);
        }
        QVERIFY(root.set(page, "criteriaCheckBox", "checked", false));
        QVERIFY(!next_on(page));
        QQuickItem* details = root.addProject(window, page, "New", "https://n.example");
        QVERIFY(details);
        QCOMPARE(root.get(details, "titleField", "text").toString(), QStringLiteral("[Project Listing] Add New"));
        QCOMPARE(Text(details, "additionalFields"),
                 v3 ? QStringLiteral("project_name: New\nproject_url: https://n.example") : QString());
        QVERIFY(IsPlain(details, "additionalFields"));
        QVERIFY(root.set(details, "urlField", "text", QStringLiteral("https://t.example")));
        QVERIFY(root.create(window));
        QVERIFY(root.waitForSubmits(++sent));
        interfaces::PollSubmission poll = root.harness.voting_manager.pollCalls().back().poll;
        QCOMPARE(poll.type, static_cast<int>(interfaces::PollType::PROJECT));
        QCOMPARE(poll.title, std::string("[Project Listing] Add New"));
        QCOMPARE(poll.additional_fields.size(), size_t{v3 ? 2U : 0U});
        if (v3) {
            QCOMPARE(poll.additional_fields[0].name, std::string("project_name"));
            QCOMPARE(poll.additional_fields[0].value, std::string("New"));
            QCOMPARE(poll.additional_fields[1].name, std::string("project_url"));
            QCOMPARE(poll.additional_fields[1].value, std::string("https://n.example"));
            QVERIFY(poll.additional_fields[0].required && poll.additional_fields[1].required);
        }
        QVERIFY(root.closeForGood(window));

        // Remove one of the core's list.
        window = root.openCreate();
        QVERIFY(window);
        page = root.choose(window, interfaces::PollType::PROJECT, "projectPage");
        QVERIFY(page);
        QVERIFY(root.set(page, "removeProjectButton", "checked", true));
        QVERIFY(!next_on(page));
        QObject* listed = Item(page, QStringLiteral("projectsList"));
        QCOMPARE(listed->property("count").toInt(), 2);
        QVERIFY(qml_test::PumpUntil([&] { return root.row(listed, 1) != nullptr; }, qml_test::WAIT_BOUND));
        QCOMPARE(Text(root.row(listed, 0), "projectName"), QStringLiteral("Alpha"));
        QVERIFY(IsPlain(root.row(listed, 0), "projectName"));
        QVERIFY(root.clickRow(listed, 1));
        QVERIFY(next_on(page));
        QVERIFY(Click(Item(page, QStringLiteral("nextButton"))));
        details = root.waitPage(window, "detailPage");
        QVERIFY(details);
        QCOMPARE(root.get(details, "titleField", "text").toString(), QStringLiteral("[Project Listing] Remove Beta"));
        QCOMPARE(Text(details, "additionalFields"),
                 v3 ? QStringLiteral("project_name: Beta\nproject_url: https://b.example/") : QString());
        QVERIFY(root.closeForGood(window));
    }
}

void QmlPollWiringTests::submissionMatchesWidgets()
{
    PollRoot root;
    QVERIFY(root.startForCreate());
    const QString title = QStringLiteral("A title");
    const QString question = QStringLiteral("Which one?");
    const QString url = QStringLiteral("https://t.example/x");
    size_t sent = 0;
    // The places of the two lists; the Widgets wizard adds 2 and 1 to them.
    for (const int weight : {0, 1}) {
        for (const int response : {0, 1, 2}) {
            QQuickWindow* window = root.openCreate();
            QVERIFY(window);
            QQuickItem* details = root.choose(window, interfaces::PollType::SURVEY);
            QVERIFY(details);
            QVERIFY(root.set(details, "titleField", "text", title));
            QVERIFY(root.set(details, "questionField", "text", question));
            QVERIFY(root.set(details, "urlField", "text", url));
            QVERIFY(root.set(details, "durationField", "value", 30));
            QVERIFY(root.set(details, "weightTypeList", "currentIndex", weight));
            // Answers written before Yes/No/Abstain is chosen are not sent.
            QVERIFY(root.set(details, "responseTypeList", "currentIndex", 1));
            QVERIFY(root.writeChoice(details, 0, " First "));
            QVERIFY(root.writeChoice(details, 1, "Second"));
            QVERIFY(root.set(details, "responseTypeList", "currentIndex", response));
            QVERIFY(root.create(window));
            QVERIFY(root.waitForSubmits(sent + 1));
            QVERIFY(root.closeForGood(window));

            const QStringList choices = response == 0 ? QStringList() : QStringList{"First", "Second"};
            QVERIFY(root.harness.voting.sendPoll(interfaces::PollType::SURVEY, title, 30, question, url, weight + 2,
                                                 response + 1, choices).ok());
            const auto calls = root.harness.voting_manager.pollCalls();
            sent += 2;
            QCOMPARE(calls.size(), sent);
            const interfaces::PollSubmission& ours = calls[sent - 2].poll;
            const interfaces::PollSubmission& widgets = calls[sent - 1].poll;
            QCOMPARE(ours.type, widgets.type);
            QCOMPARE(ours.title, widgets.title);
            QCOMPARE(ours.duration_days, widgets.duration_days);
            QCOMPARE(ours.question, widgets.question);
            QCOMPARE(ours.url, widgets.url);
            QCOMPARE(ours.weight_type, widgets.weight_type);
            QCOMPARE(ours.response_type, widgets.response_type);
            QVERIFY(ours.choices == widgets.choices);
            QVERIFY(ours.additional_fields.empty() && widgets.additional_fields.empty());
        }
    }
}

// A number of days that is still being typed when Create Poll is pressed.
void QmlPollWiringTests::typedDaysAreSent()
{
    PollRoot root;
    QVERIFY(root.startForCreate());
    QQuickWindow* window = root.openCreate();
    QVERIFY(window);
    QQuickItem* details = root.choose(window, interfaces::PollType::SURVEY);
    QVERIFY(root.fill(details, "T"));
    window->requestActivate();
    QVERIFY(QTest::qWaitForWindowActive(window));
    QQuickItem* input = Items(Item(details, QStringLiteral("durationField")), [](QQuickItem* item) {
        return item->inherits("QQuickTextInput");
    }).value(0);
    QVERIFY(input);
    input->forceActiveFocus();
    QVERIFY(qml_test::PumpUntil([&] { return input->hasActiveFocus(); }, qml_test::WAIT_BOUND));
    QVERIFY(QMetaObject::invokeMethod(input, "selectAll"));
    QTest::keyClick(window, Qt::Key_4);
    QTest::keyClick(window, Qt::Key_5);
    QCOMPARE(input->property("text").toString(), QStringLiteral("45"));
    QVERIFY(root.create(window));
    QVERIFY(root.waitForSubmits(1));
    QCOMPARE(root.harness.voting_manager.pollCalls()[0].poll.duration_days, 45);
}

void QmlPollWiringTests::pollOutcomes()
{
    PollRoot root;
    QVERIFY(root.startForCreate());
    QQuickWindow* window = root.openCreate();
    QVERIFY(window);
    QQuickItem* content = window->contentItem();
    // The window deletes the page when a poll was created.
    const QPointer<QQuickItem> details = root.choose(window, interfaces::PollType::SURVEY);
    QVERIFY(details);
    QVERIFY(root.set(details, "titleField", "text", QStringLiteral("My poll")));
    QVERIFY(root.set(details, "questionField", "text", QStringLiteral("Q")));
    QVERIFY(root.set(details, "urlField", "text", QStringLiteral("https://t.example")));
    QVERIFY(root.set(details, "durationField", "value", 30));
    QVERIFY(root.set(details, "weightTypeList", "currentIndex", 1));
    QVERIFY(root.set(details, "responseTypeList", "currentIndex", 2));
    QVERIFY(root.writeChoice(details, 0, "A"));
    QVERIFY(root.writeChoice(details, 1, "B"));

    // "No" at the fee question: nothing is sent and nothing is said.
    QObject* prompt = window->findChild<QObject*>(QStringLiteral("feePrompt"));
    QVERIFY(prompt);
    QVERIFY(Click(Item(details, QStringLiteral("createPollButton"))));
    QVERIFY(!root.enabled(details, "createPollButton"));
    QVERIFY(!root.enabled(details, "titleField"));
    QVERIFY(root.waitShown(prompt, true));
    QVERIFY(prompt->property("text").toString().contains(QStringLiteral("50")));
    QCOMPARE(prompt->property("title").toString(), QStringLiteral("Create Poll"));
    QCOMPARE(prompt->findChild<QObject*>(QStringLiteral("promptNo"))->property("text").toString(),
             QStringLiteral("No"));
    QVERIFY(Click(prompt->findChild<QObject*>(QStringLiteral("promptNo"))));
    QVERIFY(root.waitShown(prompt, false));
    QVERIFY(root.gateFree());
    QVERIFY(root.enabled(details, "createPollButton"));
    QCOMPARE(root.submits(), size_t{0});
    QCOMPARE(Text(content, "createMessage"), QString());

    // A failure keeps every value.
    root.harness.voting_manager.setPollResult({interfaces::VotingSubmitStatus::FAILED, "", "No luck."});
    QVERIFY(root.create(window));
    QVERIFY(qml_test::PumpUntil([&] { return Text(content, "createMessage") == QStringLiteral("No luck."); }, qml_test::WAIT_BOUND));
    QVERIFY(IsPlain(content, "createMessage"));
    QCOMPARE(root.page(window, "detailPage"), details.data());
    QCOMPARE(root.get(details, "titleField", "text").toString(), QStringLiteral("My poll"));
    QCOMPARE(root.get(details, "questionField", "text").toString(), QStringLiteral("Q"));
    QCOMPARE(root.get(details, "urlField", "text").toString(), QStringLiteral("https://t.example"));
    QCOMPARE(root.get(details, "durationField", "value").toInt(), 30);
    QCOMPARE(root.get(details, "weightTypeList", "currentIndex").toInt(), 1);
    QCOMPARE(root.get(details, "responseTypeList", "currentIndex").toInt(), 2);
    QObject* choices = Item(details, QStringLiteral("choicesList"));
    QCOMPARE(root.get(root.row(choices, 0), "choiceField", "text").toString(), QStringLiteral("A"));
    QCOMPARE(root.get(root.row(choices, 1), "choiceField", "text").toString(), QStringLiteral("B"));

    // The next press sends the same poll.
    root.harness.voting_manager.setPollResult({interfaces::VotingSubmitStatus::OK, "beef", ""});
    QVERIFY(root.create(window));
    QQuickItem* summary = root.waitPage(window, "summaryPage");
    QVERIFY(summary);
    QVERIFY(root.gateFree());
    QCOMPARE(root.submits(), size_t{2});
    QCOMPARE(root.harness.voting_manager.pollCalls()[1].poll.title, std::string("My poll"));
    QCOMPARE(Text(content, "createMessage"), QString());
    QCOMPARE(Text(summary, "createdPollTitle"), QStringLiteral("My poll"));
    QVERIFY(IsPlain(summary, "createdPollTitle"));
    QCOMPARE(Text(summary, "createdPollId"), QStringLiteral("beef"));
    QVERIFY(Click(Item(summary, QStringLiteral("copyPollIdButton"))));
    QCOMPARE(root.fe.provider().clipboard().lastText(), QStringLiteral("beef"));
}

// Back is off while the poll is sent. After a failure it leads to the page
// before, and the failure's text goes.
void QmlPollWiringTests::backFromAFailure()
{
    PollRoot root;
    QVERIFY(root.startForCreate());
    QQuickWindow* window = root.openCreate();
    QVERIFY(window);
    QQuickItem* content = window->contentItem();
    const QPointer<QQuickItem> details = root.choose(window, interfaces::PollType::SURVEY);
    QVERIFY(root.fill(details, "T"));
    root.harness.voting_manager.setPollResult({interfaces::VotingSubmitStatus::FAILED, "", "No luck."});
    root.latch.open = false;
    root.harness.voting_manager.m_poll_latch = &root.latch;
    QVERIFY(root.create(window));
    QVERIFY(qml_test::PumpUntil([&] { return root.submits() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(details);
    QVERIFY(!root.back(details)->isEnabled());
    root.latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return Text(content, "createMessage") == QStringLiteral("No luck."); }, qml_test::WAIT_BOUND));

    QVERIFY(Click(root.back(details)));
    QVERIFY(root.waitPage(window, "typePage"));
    QCOMPARE(Text(content, "createMessage"), QString());
    QQuickItem* project = root.choose(window, interfaces::PollType::PROJECT, "projectPage");
    QVERIFY(project);
    QVERIFY(Click(root.back(project)));
    QVERIFY(root.waitPage(window, "typePage"));
    QVERIFY(root.gateFree());
    QCOMPARE(root.submits(), size_t{1});
}

void QmlPollWiringTests::pollAsksForThePassphrase()
{
    PollRoot root;
    QVERIFY(root.startForCreate());
    root.lock();
    // Looked up while no poll window, which has one of the same name, is open.
    QObject* main_dialog = root.child("unlockDialog");
    QVERIFY(main_dialog);
    QQuickWindow* window = root.openCreate();
    QVERIFY(window);
    QQuickItem* details = root.choose(window, interfaces::PollType::SURVEY);
    QVERIFY(root.fill(details, "T"));
    QObject* dialog = window->findChild<QObject*>(QStringLiteral("unlockDialog"));
    QVERIFY(dialog);
    QQuickWindow* other = root.openCreate();
    QVERIFY(other);
    QObject* other_dialog = other->findChild<QObject*>(QStringLiteral("unlockDialog"));
    QVERIFY(other_dialog);

    // Cancelled: nothing is sent, and the poll can be sent again.
    QVERIFY(root.create(window));
    QVERIFY(root.waitShown(dialog, true));
    QVERIFY(!root.shown(main_dialog));
    QVERIFY(!root.shown(other_dialog));
    QVERIFY(Click(dialog->findChild<QObject*>(QStringLiteral("unlockCancel"))));
    QVERIFY(root.waitShown(dialog, false));
    QVERIFY(root.gateFree());
    QCOMPARE(root.submits(), size_t{0});
    QCOMPARE(Text(window->contentItem(), "createMessage"), QString());

    // A window that is closed at its prompt sends nothing either.
    QVERIFY(root.fill(root.choose(other, interfaces::PollType::SURVEY), "O"));
    QVERIFY(root.create(other));
    QVERIFY(root.waitShown(other_dialog, true));
    QVERIFY(root.closeForGood(other));
    QVERIFY(root.gateFree());
    QCOMPARE(root.submits(), size_t{0});

    QVERIFY(root.create(window));
    QVERIFY(root.waitShown(dialog, true));
    QVERIFY(root.settle());
    QCOMPARE(root.submits(), size_t{0});
    QVERIFY(root.enterPassphrase(dialog));
    QVERIFY(root.waitForSubmits(1));
    QVERIFY(root.waitPage(window, "summaryPage"));
}

// Two create windows: neither gets the other's types, question or result.
void QmlPollWiringTests::twoCreateWindows()
{
    PollRoot root;
    QVERIFY(root.startForCreate());
    QQuickWindow* first = root.openCreate();
    QVERIFY(first);
    QQuickItem* types = root.page(first, "typePage");
    QVERIFY(root.set(types, "pollTypeList", "currentIndex", 3));
    std::vector<interfaces::PollTypeMeta> renamed = CoreTypes();
    renamed[4].name = "Renamed";
    root.harness.voting_manager.setPollTypes(renamed);
    QQuickWindow* second = root.openCreate();
    QVERIFY(second);
    QCOMPARE(root.get(types, "pollTypeList", "currentIndex").toInt(), 3);
    QCOMPARE(root.get(types, "pollTypeList", "displayText").toString(), QStringLiteral("Governance"));

    const QPointer<QQuickItem> one = root.choose(first, interfaces::PollType::SURVEY);
    const QPointer<QQuickItem> two = root.choose(second, interfaces::PollType::SURVEY);
    QVERIFY(root.fill(one, "First"));
    QVERIFY(root.fill(two, "Second"));
    QObject* asked = first->findChild<QObject*>(QStringLiteral("feePrompt"));
    QObject* not_asked = second->findChild<QObject*>(QStringLiteral("feePrompt"));
    QVERIFY(asked);
    QVERIFY(not_asked);
    QVERIFY(Click(Item(one, QStringLiteral("createPollButton"))));
    QVERIFY(root.waitShown(asked, true));
    QVERIFY(!root.shown(not_asked));

    // The second is told to wait, and the first is not disturbed.
    QVERIFY(Click(Item(two, QStringLiteral("createPollButton"))));
    const auto message = [](QQuickWindow* window) { return Text(window->contentItem(), "createMessage"); };
    QVERIFY(qml_test::PumpUntil([&] { return !message(second).isEmpty(); }, qml_test::WAIT_BOUND));
    const QString busy = message(second);
    QCOMPARE(message(first), QString());
    QVERIFY(!root.enabled(one, "createPollButton"));
    QVERIFY(root.shown(asked));

    QVERIFY(Click(asked->findChild<QObject*>(QStringLiteral("promptYes"))));
    QVERIFY(root.waitForSubmits(1));
    QCOMPARE(root.harness.voting_manager.pollCalls()[0].poll.title, std::string("First"));
    QVERIFY(root.waitPage(first, "summaryPage"));
    QCOMPARE(root.page(second, "detailPage"), two.data());
    QCOMPARE(message(second), busy);
}

void QmlPollWiringTests::pollClosedDuringSend()
{
    using Status = interfaces::VotingSubmitStatus;
    PollRoot root;
    QVERIFY(root.startForCreate());
    QObject* prompt = root.child("resultPrompt");
    QVERIFY(prompt);
    QSignalSpy opened(prompt, SignalOf(prompt, "aboutToShow()"));
    root.harness.voting_manager.m_poll_latch = &root.latch;

    struct Case
    {
        interfaces::VotingSubmitResult result;
        QString title;
        QString text;
    };
    const std::vector<Case> cases{
        {{Status::OK, "beef", ""}, QStringLiteral("Poll Created"), QStringLiteral("beef")},
        {{Status::FAILED, "", "No luck."}, QStringLiteral("Your poll was not created"), QStringLiteral("No luck.")}};
    int count = 0;
    for (const Case& want : cases) {
        root.latch.open = false;
        root.harness.voting_manager.setPollResult(want.result);
        QQuickWindow* window = root.openCreate();
        QVERIFY(window);
        QQuickItem* details = root.choose(window, interfaces::PollType::SURVEY);
        QVERIFY(details);
        QVERIFY(root.set(details, "titleField", "text", QStringLiteral("My poll")));
        QVERIFY(root.set(details, "urlField", "text", QStringLiteral("https://t.example")));
        QVERIFY(root.create(window));
        ++count;
        QVERIFY(qml_test::PumpUntil([&] { return root.submits() == static_cast<size_t>(count); }, qml_test::WAIT_BOUND));
        QVERIFY(root.closeForGood(window));
        QCOMPARE(opened.count(), count - 1);
        root.latch.open = true;

        QVERIFY(root.waitShown(prompt, true));
        QCOMPARE(prompt->property("title").toString(), want.title);
        const QString text = prompt->property("text").toString();
        QVERIFY2(text.contains(QStringLiteral("My poll")), qPrintable(text));
        QVERIFY2(text.contains(want.text), qPrintable(text));
        QVERIFY(QMetaObject::invokeMethod(prompt, "close"));
        QVERIFY(root.waitShown(prompt, false));
        QVERIFY(root.gateFree());
        QCOMPARE(opened.count(), count);
        QCOMPARE(root.submits(), static_cast<size_t>(count));
    }
}

void QmlPollWiringTests::createWindowKeepsText()
{
    PollRoot root;
    QVERIFY(root.startForCreate());
    const QPointer<QQuickWindow> window = root.openCreate();
    QVERIFY(window);
    QQuickItem* page = root.choose(window, interfaces::PollType::PROJECT, "projectPage");
    QVERIFY(page);
    QVERIFY(root.set(page, "addProjectButton", "checked", true));
    QVERIFY(root.set(page, "projectNameField", "text", QStringLiteral("Half")));

    QVERIFY(QMetaObject::invokeMethod(root.main, "showView",
                                      Q_ARG(QVariant, QVariant(QStringLiteral("OverviewView.qml")))));
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    qmlEngine(root.main)->collectGarbage();
    // What the collector takes is destroyed by a deferred delete, which PumpFor
    // does not run.
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    qml_test::PumpFor(20ms);
    QVERIFY(!root.child("pollView"));
    QVERIFY(window);

    QCOMPARE(root.page(window, "projectPage"), page);
    QCOMPARE(root.get(page, "projectNameField", "text").toString(), QStringLiteral("Half"));
    QVERIFY(root.set(page, "projectUrlField", "text", QStringLiteral("https://h.example")));
    QVERIFY(root.set(page, "criteriaCheckBox", "checked", true));
    QVERIFY(Click(Item(page, QStringLiteral("nextButton"))));
    QQuickItem* details = root.waitPage(window, "detailPage");
    QVERIFY(details);
    QCOMPARE(root.get(details, "titleField", "text").toString(), QStringLiteral("[Project Listing] Add Half"));
}

void QmlPollWiringTests::newPollNotice()
{
    PollRoot root;
    QVERIFY(root.startWithPolls({Poll("01", "One")}));
    QObject* window_manager = root.fe.rootObject();
    QCOMPARE(window_manager->property("noticeTitle").toString(), QString());
    QSignalSpy recorded(window_manager, SignalOf(window_manager, "noticeTitleChanged()"));
    emit root.harness.voting.newPollReceived();
    QCOMPARE(recorded.count(), 1);
    QCOMPARE(window_manager->property("noticeTitle").toString(), QStringLiteral("New Poll"));
    QCOMPARE(window_manager->property("noticeText").toString(),
             QStringLiteral("A new poll is available. Open Gridcoin to vote."));
}
