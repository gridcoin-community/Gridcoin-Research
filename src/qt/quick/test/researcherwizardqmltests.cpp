// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "researcherwizardqmltests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"

#include <interfaces/researcher.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/researchersetup.h>

#include <QAbstractItemModel>
#include <QCoreApplication>
#include <QDebug>
#include <QGuiApplication>
#include <QPointF>
#include <QPointer>
#include <QQuickItem>
#include <QQuickWindow>
#include <QString>
#include <QStringList>
#include <QTest>
#include <QThreadPool>
#include <QUrl>
#include <QVariant>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <exception>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

using Setup = ResearcherSetup;

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

//! Every message Qt's message handler receives while CollectMessage is
//! installed; the previous handler still gets each message.
QStringList g_messages;
QtMessageHandler g_previous_handler = nullptr;

void CollectMessage(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    g_messages << message;
    if (g_previous_handler) g_previous_handler(type, context, message);
}

//! The item named `name` in the visual tree under `item`, itself included. A
//! view's delegates and a stack's pages are not all QObject children.
QQuickItem* FindItem(QQuickItem* item, const QString& name)
{
    if (!item) return nullptr;
    if (item->objectName() == name) return item;
    for (QQuickItem* child : item->childItems()) {
        if (QQuickItem* found = FindItem(child, name)) return found;
    }
    return nullptr;
}

//! Collects what the cells of the help page's table under `item` show, in their
//! order: the file name of an icon, or a text.
void CollectTableCells(QQuickItem* item, QStringList& cells)
{
    if (!item) return;
    if (!item->property("isText").isValid()) {
        for (QQuickItem* child : item->childItems()) CollectTableCells(child, cells);
        return;
    }
    for (QQuickItem* child : item->childItems()) {
        if (!child->isVisible()) continue;
        const QVariant source = child->property("source");
        cells << (source.isValid() ? source.toUrl().fileName() : child->property("text").toString());
    }
}

//! The first item named `name` under `item` whose text is `text`.
QQuickItem* FindText(QQuickItem* item, const QString& name, const QString& text)
{
    if (!item) return nullptr;
    if (item->objectName() == name && item->property("text").toString() == text) return item;
    for (QQuickItem* child : item->childItems()) {
        if (QQuickItem* found = FindText(child, name, text)) return found;
    }
    return nullptr;
}

//! The file name of the picture beside `item`.
QString PictureBeside(QQuickItem* item)
{
    if (!item || !item->parentItem()) return QString();
    for (QQuickItem* child : item->parentItem()->childItems()) {
        const QVariant source = child->property("source");
        if (source.isValid() && child->isVisible()) return source.toUrl().fileName();
    }
    return QString();
}

//! Collects the state icons of the project table's cells under `item`, and
//! what is wrong with a picture that does not belong to its state.
void CollectStateIcons(QQuickItem* item, QStringList& states, QStringList& wrong)
{
    if (!item || !item->isVisible()) return;
    const QVariant state = item->property("stateIcon");
    if (!state.isValid()) {
        for (QQuickItem* child : item->childItems()) CollectStateIcons(child, states, wrong);
        return;
    }
    const QString name = state.toString();
    if (name.isEmpty()) return;
    states << name;
    const QString picture = name == QLatin1String("check")     ? QStringLiteral("ic_onboarding_table_yes.svg")
                            : name == QLatin1String("warning") ? QStringLiteral("ic_alert.svg")
                                                               : QStringLiteral("ic_onboarding_table_no.svg");
    bool shown = false;
    for (QQuickItem* child : item->childItems()) {
        const QVariant source = child->property("source");
        if (source.isValid() && child->isVisible() && source.toUrl().fileName() == picture) shown = true;
    }
    if (!shown) wrong << name + QStringLiteral(" is not shown as ") + picture;
}

//! The whole front end over the models, with the wizard's window open.
struct Wizard {
    //! Holds a call a hook makes wait on it; opened before the teardown.
    qml_test::Latch gate;
    const bool old_quit{qApp->quitOnLastWindowClosed()};
    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe{ROOT_URL, qml_test::CountingCallbacks(disconnects)};

    Wizard() { qApp->setQuitOnLastWindowClosed(false); }

    ~Wizard()
    {
        gate.open = true;
        fe.detachModels();
        QThreadPool::globalInstance()->waitForDone();
        qApp->setQuitOnLastWindowClosed(old_quit);
    }

    qt_test::FakeResearcherContext& context() { return harness.researcher_context; }
    Setup& setup() { return fe.provider().researcherSetup(); }

    //! Starts the front end with `state` as the core's and opens the wizard.
    bool open(const interfaces::ResearcherSnapshot& state)
    {
        context().m_snapshot = state;
        harness.pushResearcher();
        fe.createSplash();
        try {
            fe.construct();
        } catch (const std::exception& e) {
            qWarning().noquote() << "construct() threw:" << e.what();
            return false;
        }
        if (!fe.rootObject()) return false;
        fe.attachModels(harness.bundle());
        fe.showMain(false);
        setup().requestOpen();
        return qml_test::PumpUntil([this] { return window() && window()->isVisible() && view(); }, qml_test::WAIT_BOUND);
    }

    QQuickWindow* window()
    {
        return qobject_cast<QQuickWindow*>(fe.rootObject()->property("onboardingWindow").value<QObject*>());
    }

    //! An item of the window itself, on every page.
    QQuickItem* frameItem(const char* name) { return FindItem(window()->contentItem(), QString::fromLatin1(name)); }

    //! The page on show.
    QQuickItem* view()
    {
        QQuickItem* stack = frameItem("wizardStack");
        return stack ? stack->property("currentItem").value<QQuickItem*>() : nullptr;
    }

    QString viewName() { return view() ? view()->objectName() : QString(); }

    //! An item of the page on show.
    QQuickItem* item(const char* name) { return FindItem(view(), QString::fromLatin1(name)); }

    //! A no-op through the serial lane: everything posted before it has been
    //! delivered when this returns true.
    bool probe()
    {
        bool delivered = false;
        if (!fe.callRunner().postSerial([] {}, [&delivered] { delivered = true; })) return false;
        // The bound is far above what a no-op needs; giving up earlier would
        // leave the delivery with a dangling reference.
        return qml_test::PumpUntil([&delivered] { return delivered; }, 30s);
    }

    //! Waits until `name` is the page on show, on its own and where it belongs:
    //! a page that slides in cannot be clicked at its final place yet.
    bool shows(const char* name)
    {
        QQuickItem* stack = frameItem("wizardStack");
        return qml_test::PumpUntil([&] {
            return viewName() == QLatin1String(name) && !stack->property("busy").toBool() &&
                   stack->property("depth").toInt() == 1;
        }, qml_test::WAIT_BOUND);
    }

    //! Clicks the middle of the picture above a radio button of the mode page.
    bool clickPicture(const char* name)
    {
        QQuickItem* button = item(name);
        if (!button || !button->isVisible()) return false;
        const QPointF picture = button->mapToScene(QPointF(button->width() / 2, -100));
        QTest::mouseClick(button->window(), Qt::LeftButton, Qt::NoModifier, picture.toPoint());
        return true;
    }

    //! Clicks the centre of an item with a real mouse press and release.
    static bool click(QQuickItem* item)
    {
        if (!item || !item->window() || !item->isEnabled() || !item->isVisible()) return false;
        const QPointF centre = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
        QTest::mouseClick(item->window(), Qt::LeftButton, Qt::NoModifier, centre.toPoint());
        return true;
    }
};

//! A researcher the wizard has something to do for: the mode page.
interfaces::ResearcherSnapshot Newcomer()
{
    interfaces::ResearcherSnapshot snapshot;
    snapshot.action_needed = true;
    snapshot.boinc_data_dir = "/boinc";
    return snapshot;
}

} // namespace

void QmlResearcherWizardTests::eachPageShowsItsView()
{
    g_messages.clear();
    g_previous_handler = qInstallMessageHandler(CollectMessage);
    qml_test::ScopeExit restore_handler([] { qInstallMessageHandler(g_previous_handler); });
    {
        Wizard w;
        interfaces::ResearcherProjectRow row;
        row.name = "project";
        w.context().m_projects = {row};
        QVERIFY2(w.open(Newcomer()), "the wizard did not open");
        Setup& setup = w.setup();
        // The mode page, and not the unfinished welcome view.
        QVERIFY2(w.shows("modeView"), qPrintable(w.viewName()));
        QVERIFY(!w.frameItem("wizardStartOver")->isVisible());

        setup.showModeDetail();
        QVERIFY2(w.shows("modeDetailView"), qPrintable(w.viewName()));
        QVERIFY(w.frameItem("wizardStartOver")->isVisible());

        setup.setChosenMode(Setup::SoloChoice);
        setup.next();
        QVERIFY2(w.shows("emailView"), qPrintable(w.viewName()));

        setup.setEmail(QStringLiteral("someone@example.com"));
        setup.next();
        QVERIFY2(w.shows("projectsView"), qPrintable(w.viewName()));
        QVERIFY2(qml_test::PumpUntil([&] {
                     return FindText(w.view(), QStringLiteral("projectCellText"), QStringLiteral("project")) != nullptr;
                 }, qml_test::WAIT_BOUND),
                 "the table shows no row for the project");

        w.context().m_in_reload = [&w] { w.context().m_snapshot.boinc_data_dir.clear(); };
        setup.refresh();
        QVERIFY2(w.shows("boincMissingView"), qPrintable(w.viewName()));

        setup.startOver();
        QVERIFY2(w.shows("modeView"), qPrintable(w.viewName()));

        w.context().m_in_switch_mode = [&w] { w.gate.wait(); };
        setup.setChosenMode(Setup::NoncruncherChoice);
        setup.next();
        QVERIFY2(w.shows("stakerSavingView"), qPrintable(w.viewName()));
        w.gate.open = true;
        QVERIFY2(w.shows("stakerCompleteView"), qPrintable(w.viewName()));
    }

    // Every page was evaluated with its values.
    QStringList problems;
    for (const QString& message : std::as_const(g_messages)) {
        for (const char* file : {"OnboardingWindow.qml", "OnboardingButton.qml", "OnboardingPageIndicator.qml",
                                 "WizardModeDetailPage.qml", "WizardProjectsPage.qml", "WizardProjectTable.qml"}) {
            if (message.contains(QStringLiteral("qrc:/qt/qml/Gridcoin/App/") + QLatin1String(file))) problems << message;
        }
    }
    QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char('\n'))));
}

void QmlResearcherWizardTests::clicksDriveTheWizard()
{
    Wizard w;
    w.context().m_switch_mode_result = false;
    QVERIFY2(w.open(Newcomer()), "the wizard did not open");
    QVERIFY2(w.shows("modeView"), qPrintable(w.viewName()));
    QVERIFY(!w.item("wizardContinue")->isEnabled());
    QVERIFY(!w.item("poolChoice")->isEnabled());
    QVERIFY(w.item("wizardUnavailable")->isVisible());
    QCOMPARE(w.item("wizardUnavailable")->property("text").toString(), w.setup().unavailableText());

    QVERIFY(Wizard::click(w.item("modeDetailLink")));
    QVERIFY2(w.shows("modeDetailView"), qPrintable(w.viewName()));
    QVERIFY(!w.item("wizardContinue")->isEnabled());
    QVERIFY(!w.item("detailPoolChoice")->isEnabled());
    QCOMPARE(w.item("wizardUnavailable")->property("text").toString(), w.setup().unavailableText());
    QVERIFY(Wizard::click(w.item("detailStakerChoice")));
    QCOMPARE(w.setup().chosenMode(), Setup::NoncruncherChoice);
    QVERIFY(Wizard::click(w.item("wizardBack")));
    QVERIFY2(w.shows("modeView"), qPrintable(w.viewName()));
    QVERIFY(w.item("stakerChoice")->property("checked").toBool());

    // The save fails: the window shows why, and Start Over leads back.
    QVERIFY(Wizard::click(w.item("wizardContinue")));
    QQuickItem* error = w.frameItem("wizardError");
    QVERIFY(error);
    QVERIFY2(qml_test::PumpUntil([&] { return error->isVisible(); }, qml_test::WAIT_BOUND), "the error was not shown");
    QCOMPARE(error->property("text").toString(), w.setup().errorText());
    QVERIFY2(w.shows("stakerSavingView"), qPrintable(w.viewName()));
    QQuickItem* saving = FindText(w.view(), QString(), QStringLiteral("Saving your choice..."));
    QVERIFY(saving);
    QVERIFY2(!saving->isVisible(), "the page still says that it saves");
    QVERIFY(Wizard::click(w.frameItem("wizardStartOver")));
    QVERIFY2(w.shows("modeView"), qPrintable(w.viewName()));
    QVERIFY(!error->isVisible());

    w.context().m_switch_mode_result = true;
    QVERIFY(Wizard::click(w.item("wizardContinue")));
    QVERIFY2(w.shows("stakerCompleteView"), qPrintable(w.viewName()));

    QVERIFY(Wizard::click(w.frameItem("wizardClose")));
    QVERIFY2(qml_test::PumpUntil([&] { return w.window() == nullptr; }, qml_test::WAIT_BOUND), "the close button did not close the window");
}

void QmlResearcherWizardTests::clicksDriveTheSoloSetup()
{
    Wizard w;
    QVERIFY2(w.open(Newcomer()), "the wizard did not open");
    QVERIFY2(w.shows("modeView"), qPrintable(w.viewName()));
    QVERIFY(Wizard::click(w.item("soloChoice")));
    QCOMPARE(w.setup().chosenMode(), Setup::SoloChoice);
    QVERIFY(Wizard::click(w.item("wizardContinue")));
    QVERIFY2(w.shows("emailView"), qPrintable(w.viewName()));

    QVERIFY(!w.item("wizardContinue")->isEnabled());
    w.item("emailField")->forceActiveFocus();
    QVERIFY(qml_test::PumpUntil([&] { return w.item("emailField")->hasActiveFocus(); }, qml_test::WAIT_BOUND));
    for (const char key : {'a', '@', 'b', '.', 'c', 'd'}) QTest::keyClick(w.window(), key);
    QCOMPARE(w.setup().email(), QStringLiteral("a@b.cd"));
    QVERIFY(Wizard::click(w.item("wizardContinue")));
    QVERIFY2(w.shows("projectsView"), qPrintable(w.viewName()));
    QVERIFY(!w.item("wizardContinue")->isEnabled());
    QCOMPARE(w.item("projectsEmail")->property("text").toString(), QStringLiteral("a@b.cd"));
    QCOMPARE(PictureBeside(w.item("projectsCpid")), QStringLiteral("ic_onboarding_table_no.svg"));

    // Refresh finds a project; Finish ends the wizard, and its window closes
    // itself.
    w.context().m_in_reload = [&w] { w.context().m_snapshot.has_eligible_projects = true; };
    QVERIFY(Wizard::click(w.item("wizardRefresh")));
    QVERIFY(qml_test::PumpUntil([&] { return w.item("wizardContinue")->isEnabled(); }, qml_test::WAIT_BOUND));
    QVERIFY(Wizard::click(w.item("wizardContinue")));
    QVERIFY2(qml_test::PumpUntil([&] { return w.window() == nullptr; }, qml_test::WAIT_BOUND), "the finished wizard did not close");
}

void QmlResearcherWizardTests::projectNamesArePlainText()
{
    Wizard w;
    interfaces::ResearcherProjectRow row;
    row.name = "<b>x</b>";
    row.cpid = "0123";
    row.error_kind = interfaces::ResearcherProjectRow::ErrorKind::CORE_MESSAGE;
    row.error_message = "Project email mismatch";
    w.context().m_projects = {row};
    QVERIFY2(w.open(Newcomer()), "the wizard did not open");
    w.setup().setChosenMode(Setup::SoloChoice);
    w.setup().next();
    w.setup().setEmail(QStringLiteral("someone@example.com"));
    w.setup().next();
    QVERIFY2(w.shows("projectsView"), qPrintable(w.viewName()));

    QQuickItem* name = nullptr;
    QVERIFY2(qml_test::PumpUntil([&] {
                 name = FindText(w.view(), QStringLiteral("projectCellText"), QStringLiteral("<b>x</b>"));
                 return name != nullptr;
             }, qml_test::WAIT_BOUND),
             "the table shows no row for the project");
    // QQuickText::PlainText has Qt::PlainText's value.
    QCOMPARE(name->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
    // One of the longest reasons the core gives. It can be read whole.
    QQuickItem* reason = nullptr;
    QVERIFY(qml_test::PumpUntil([&] {
        reason = FindText(w.view(), QStringLiteral("projectCellText"), QStringLiteral("Project email mismatch"));
        return reason && reason->width() > 0;
    }, qml_test::WAIT_BOUND));
    QVERIFY2(!reason->property("truncated").toBool(), qPrintable(QString::number(reason->width())));
    for (const char* value : {"projectsEmail", "projectsBoincFolder", "projectsCpid"}) {
        QVERIFY2(w.item(value)->property("textFormat").toInt() == static_cast<int>(Qt::PlainText), value);
    }

    QQuickItem* header = w.item("projectHeader0");
    QVERIFY(header);
    QCOMPARE(header->property("text").toString(), QStringLiteral("Name"));
}

void QmlResearcherWizardTests::emailPageButtonsAndKeys()
{
    std::atomic<bool> hold{true};
    Wizard w;
    w.context().m_in_switch_mode = [&] {
        if (hold) w.gate.wait();
    };
    interfaces::ResearcherSnapshot state = Newcomer();
    state.email = "saved@example.com";
    QVERIFY2(w.open(state), "the wizard did not open");
    QVERIFY2(w.shows("modeView"), qPrintable(w.viewName()));
    QVERIFY(Wizard::click(w.item("modeDetailLink")));
    QVERIFY2(w.shows("modeDetailView"), qPrintable(w.viewName()));
    QVERIFY(Wizard::click(w.item("detailSoloChoice")));
    QCOMPARE(w.setup().chosenMode(), Setup::SoloChoice);
    QVERIFY(Wizard::click(w.item("wizardContinue")));
    QVERIFY2(w.shows("emailView"), qPrintable(w.viewName()));

    // The email in use is offered, and a changed one outlives the page.
    QCOMPARE(w.item("emailField")->property("text").toString(), QStringLiteral("saved@example.com"));
    w.item("emailField")->forceActiveFocus();
    QVERIFY(qml_test::PumpUntil([&] { return w.item("emailField")->hasActiveFocus(); }, qml_test::WAIT_BOUND));
    QTest::keyClick(w.window(), 'x');
    const QString typed = w.setup().email();
    QVERIFY(typed != QStringLiteral("saved@example.com"));
    QVERIFY(Wizard::click(w.item("wizardBack")));
    QVERIFY2(w.shows("modeDetailView"), qPrintable(w.viewName()));
    QVERIFY(Wizard::click(w.item("wizardContinue")));
    QVERIFY2(w.shows("emailView"), qPrintable(w.viewName()));
    QCOMPARE(w.item("emailField")->property("text").toString(), typed);
    QVERIFY(w.probe());
    QCOMPARE(w.context().callCount("switchMode"), 0);

    // Return is Continue.
    w.item("emailField")->forceActiveFocus();
    QVERIFY(qml_test::PumpUntil([&] { return w.item("emailField")->hasActiveFocus(); }, qml_test::WAIT_BOUND));
    QTest::keyClick(w.window(), Qt::Key_Return);
    QVERIFY2(w.setup().busy(), "Return did not save the email");
    QVERIFY(!w.item("emailField")->isEnabled());
    QVERIFY(!w.item("wizardBack")->isEnabled());
    QVERIFY(!w.frameItem("wizardStartOver")->isEnabled());
    QVERIFY2(w.frameItem("wizardBusy")->property("running").toBool(), "nothing shows that the email is saved");
    hold = false;
    w.gate.open = true;
    QVERIFY2(w.shows("projectsView"), qPrintable(w.viewName()));
    QVERIFY(w.probe());
    QCOMPARE(w.context().callCount("switchMode"), 1);

    QVERIFY(qml_test::PumpUntil([&] { return !w.setup().busy(); }, qml_test::WAIT_BOUND));
    QVERIFY(Wizard::click(w.item("wizardBack")));
    QVERIFY2(w.shows("emailView"), qPrintable(w.viewName()));
    QVERIFY(w.item("emailField")->isEnabled());
}

void QmlResearcherWizardTests::boincMissingPageButtons()
{
    std::atomic<bool> found{false};
    Wizard w;
    w.context().m_in_reload = [&] {
        if (!found) return;
        w.gate.wait();
        w.context().m_snapshot.boinc_data_dir = "/found";
    };
    interfaces::ResearcherSnapshot state = Newcomer();
    state.boinc_data_dir.clear();
    QVERIFY2(w.open(state), "the wizard did not open");
    w.setup().setChosenMode(Setup::SoloChoice);
    w.setup().next();
    w.setup().setEmail(QStringLiteral("someone@example.com"));
    w.setup().next();
    QVERIFY2(w.shows("boincMissingView"), qPrintable(w.viewName()));
    QVERIFY(Wizard::click(w.item("wizardBack")));
    QVERIFY2(w.shows("emailView"), qPrintable(w.viewName()));
    w.setup().next();
    QVERIFY2(w.shows("boincMissingView"), qPrintable(w.viewName()));

    found = true;
    QVERIFY(Wizard::click(w.item("wizardTryAgain")));
    QVERIFY2(w.setup().busy(), "Try Again did nothing");
    QVERIFY(!w.item("wizardTryAgain")->isEnabled());
    w.gate.open = true;
    QVERIFY2(w.shows("projectsView"), qPrintable(w.viewName()));
    QCOMPARE(w.item("projectsBoincFolder")->property("text").toString(), QStringLiteral("/found"));
}

void QmlResearcherWizardTests::projectPageShowsTheRead()
{
    using WhitelistStatus = interfaces::ResearcherProjectRow::WhitelistStatus;
    std::atomic<bool> hold{true};
    Wizard w;
    interfaces::ResearcherProjectRow listed;
    listed.name = "a";
    listed.whitelisted = WhitelistStatus::WHITELISTED;
    interfaces::ResearcherProjectRow greylisted;
    greylisted.name = "b";
    greylisted.whitelisted = WhitelistStatus::MANUALLY_GREYLISTED;
    interfaces::ResearcherProjectRow unlisted;
    unlisted.name = "c";
    w.context().m_projects = {listed, greylisted, unlisted};
    w.context().m_in_projects = [&] {
        if (hold) w.gate.wait();
    };
    interfaces::ResearcherSnapshot state = Newcomer();
    state.cpid = "0123456789abcdef0123456789abcdef";
    state.has_cpid = true;
    state.has_eligible_projects = true;
    QVERIFY2(w.open(state), "the wizard did not open");
    w.setup().setChosenMode(Setup::SoloChoice);
    w.setup().next();
    w.setup().setEmail(QStringLiteral("someone@example.com"));
    w.setup().next();
    QVERIFY2(w.shows("projectsView"), qPrintable(w.viewName()));
    QVERIFY(qml_test::PumpUntil([&] { return !w.setup().busy(); }, qml_test::WAIT_BOUND));
    QCOMPARE(w.item("projectsCpid")->property("text").toString(), QStringLiteral("0123456789abcdef0123456789abcdef"));
    QCOMPARE(PictureBeside(w.item("projectsCpid")), QStringLiteral("ic_onboarding_table_yes.svg"));

    // The rows are still on their way.
    QQuickItem* busy = w.frameItem("wizardBusy");
    QVERIFY(busy);
    QVERIFY(w.setup().loadingProjects());
    QVERIFY2(busy->property("running").toBool(), "nothing shows that the projects are read");
    hold = false;
    w.gate.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return !w.setup().loadingProjects(); }, qml_test::WAIT_BOUND));
    QVERIFY(!busy->property("running").toBool());

    // Every state has its icon.
    QStringList states;
    QStringList wrong;
    QVERIFY(qml_test::PumpUntil([&] {
        states.clear();
        wrong.clear();
        CollectStateIcons(w.item("projectTable"), states, wrong);
        return states.contains(QStringLiteral("check")) && states.contains(QStringLiteral("warning")) &&
               states.contains(QStringLiteral("cross"));
    }, qml_test::WAIT_BOUND));
    QVERIFY2(wrong.isEmpty(), qPrintable(wrong.join(QLatin1Char('\n'))));

    // A click on a title sorts by it. There are no magnitudes on this page.
    const auto first = [&w] {
        QAbstractItemModel* projects = w.setup().projects();
        return projects->data(projects->index(0, 0), Qt::DisplayRole).toString();
    };
    QCOMPARE(first(), QStringLiteral("a"));
    QVERIFY(Wizard::click(w.item("projectHeader0")));
    QCOMPARE(first(), QStringLiteral("c"));
    QVERIFY(!w.item("projectHeader4")->isVisible());

    // One refresh at a time.
    w.gate.open = false;
    w.context().m_in_reload = [&w] { w.gate.wait(); };
    QVERIFY(Wizard::click(w.item("wizardRefresh")));
    QVERIFY(w.setup().busy());
    QVERIFY(!w.item("wizardRefresh")->isEnabled());
    w.gate.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return w.item("wizardRefresh")->isEnabled(); }, qml_test::WAIT_BOUND));
}

void QmlResearcherWizardTests::picturesChooseTheMode()
{
    Wizard w;
    QVERIFY2(w.open(Newcomer()), "the wizard did not open");
    QVERIFY2(w.shows("modeView"), qPrintable(w.viewName()));
    const std::vector<std::pair<const char*, Setup::Choice>> modes{
        {"stakerChoice", Setup::NoncruncherChoice},
        {"soloChoice", Setup::SoloChoice},
    };
    for (const auto& mode : modes) {
        QVERIFY2(w.clickPicture(mode.first), mode.first);
        QCOMPARE(w.setup().chosenMode(), mode.second);
        QVERIFY2(w.item(mode.first)->property("checked").toBool(), mode.first);

        // The radio button below the picture does the same.
        w.setup().setChosenMode(Setup::NoChoice);
        QVERIFY2(!w.item(mode.first)->property("checked").toBool(), mode.first);
        QVERIFY2(Wizard::click(w.item(mode.first)), mode.first);
        QCOMPARE(w.setup().chosenMode(), mode.second);
    }
}

void QmlResearcherWizardTests::helpPageComparesTheModes()
{
    Wizard w;
    QVERIFY2(w.open(Newcomer()), "the wizard did not open");
    w.setup().showModeDetail();
    QVERIFY2(w.shows("modeDetailView"), qPrintable(w.viewName()));

    QStringList cells;
    CollectTableCells(w.view(), cells);
    // The first cell of each row is its title; solo, pool and staking only
    // follow.
    const QString yes = QStringLiteral("ic_onboarding_table_yes.svg");
    const QString no = QStringLiteral("ic_onboarding_table_no.svg");
    const QStringList expected{
        QStringLiteral("Earn BOINC Rewards"), yes, yes, no,
        QStringLiteral("Earn 10 GRC Block Reward"), yes, no, yes,
        QStringLiteral("Helps Secure Network"), yes, no, yes,
        QStringLiteral("Decentralized"), yes, no, yes,
        QStringLiteral("Ability to Vote"), yes, no, yes,
        QStringLiteral("Keep 100% of Rewards"), yes, no, yes,
        QStringLiteral("No Upfront Investment"), no, yes, no,
        QStringLiteral("BOINC Leaderboards"), yes, QStringLiteral("Pool Only"), no,
    };
    QCOMPARE(cells, expected);
}

void QmlResearcherWizardTests::detachedFrontEndEndsTheSetup()
{
    Wizard w;
    QVERIFY2(w.open(Newcomer()), "the wizard did not open");
    w.setup().setChosenMode(Setup::NoncruncherChoice);
    QVERIFY(w.setup().canContinue());

    // The models may go now, so nothing may use them any more.
    w.fe.detachModels();
    QVERIFY(!w.setup().canContinue());
    w.setup().next();
    QVERIFY(!w.setup().busy());
    QCOMPARE(w.context().callCount("switchMode"), 0);
}

void QmlResearcherWizardTests::escapeClosesTheWindow()
{
    Wizard w;
    QVERIFY2(w.open(Newcomer()), "the wizard did not open");
    QVERIFY2(w.shows("modeView"), qPrintable(w.viewName()));
    w.setup().setChosenMode(Setup::NoncruncherChoice);
    QVERIFY(w.setup().canContinue());
    QVERIFY(qml_test::PumpUntil([&] { return QGuiApplication::focusWindow() == w.window(); }, qml_test::WAIT_BOUND));
    QTest::keyClick(w.window(), Qt::Key_Escape);
    QVERIFY2(qml_test::PumpUntil([&] { return w.window() == nullptr; }, qml_test::WAIT_BOUND), "Escape did not close the window");
    // It was closed, not only hidden: the next request starts anew.
    QVERIFY(!w.setup().canContinue());
    w.setup().requestOpen();
    QVERIFY(qml_test::PumpUntil([&] { return w.window() && w.window()->isVisible(); }, qml_test::WAIT_BOUND));
    QCOMPARE(w.setup().chosenMode(), Setup::NoChoice);
}

void QmlResearcherWizardTests::openWalletShowsTheMainWindow()
{
    Wizard w;
    QVERIFY2(w.open(Newcomer()), "the wizard did not open");
    QQuickWindow* main = qobject_cast<QQuickWindow*>(w.fe.rootObject()->property("mainWindow").value<QObject*>());
    QVERIFY(main);
    main->hide();
    w.setup().setChosenMode(Setup::NoncruncherChoice);
    w.setup().next();
    QVERIFY2(w.shows("stakerCompleteView"), qPrintable(w.viewName()));

    QVERIFY(Wizard::click(FindText(w.view(), QString(), QStringLiteral("Open Wallet"))));
    QVERIFY2(qml_test::PumpUntil([&] { return w.window() == nullptr; }, qml_test::WAIT_BOUND), "the finished wizard did not close");
    QVERIFY2(qml_test::PumpUntil([&] { return main->isVisible(); }, qml_test::WAIT_BOUND), "the main window was not shown");
}

void QmlResearcherWizardTests::openRequestDuringTheFadeOut()
{
    Wizard w;
    QVERIFY2(w.open(Newcomer()), "the wizard did not open");
    w.setup().setChosenMode(Setup::NoncruncherChoice);
    w.setup().next();
    QVERIFY2(w.shows("stakerCompleteView"), qPrintable(w.viewName()));
    const QPointer<QQuickWindow> first = w.window();
    QVERIFY(Wizard::click(FindText(w.view(), QString(), QStringLiteral("Open Wallet"))));
    QVERIFY(qml_test::PumpUntil([&] { return first->opacity() < 1; }, qml_test::WAIT_BOUND));
    QVERIFY2(!w.frameItem("wizardClose")->isEnabled(), "the window takes clicks while it fades out");

    w.setup().requestOpen();
    // The first window may close or may stay; a wizard has to be there after
    // the time the fade-out takes.
    (void)qml_test::PumpUntil([&] { return first.isNull() || !first->isVisible(); }, 2s);
    QVERIFY2(w.window() && w.window()->isVisible(), "the wizard closed although it was asked to open");
    QCOMPARE(w.window()->opacity(), 1.0);
    QVERIFY(w.frameItem("wizardClose")->isEnabled());
}
