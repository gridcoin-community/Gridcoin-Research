// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/test/polltabtests.h"

#include "interfaces/wallet_coin_source.h"
#include "qt/clientmodel.h"
#include "qt/optionsmodel.h"
#include "qt/test/interfacefakes.h"
#include "qt/voting/pollresultdialog.h"
#include "qt/voting/polltab.h"
#include "qt/voting/polltablemodel.h"
#include "qt/voting/votewizard.h"
#include "qt/voting/votingmodel.h"
#include "qt/walletmodel.h"

#include <QAction>
#include <QApplication>
#include <QLabel>
#include <QMenu>
#include <QTableView>
#include <QTimer>

#include <memory>
#include <string>

namespace {
//! How long one step may take, and how long the menu may stay open.
constexpr int STEP_TIMEOUT_MSECS = 20 * 1000;
constexpr int MENU_TIMEOUT_MSECS = 60 * 1000;

interfaces::PollTableItem Poll(char id_digit, const std::string& title)
{
    interfaces::PollTableItem poll;
    poll.txid = std::string(64, id_digit);
    poll.title = title;
    poll.expiration = 4102444800; // 2100-01-01
    poll.total_weight = 1;
    // PollResultDialog reads the first choice without checking for one.
    poll.choices = {{"Yes", 1.0, 1}};
    return poll;
}

QStringList Titles(const QTableView& table)
{
    const QAbstractItemModel& model = *table.model();
    QStringList titles;

    for (int row = 0; row < model.rowCount(); ++row) {
        titles << model.index(row, PollTableModel::Title).data().toString();
    }

    return titles;
}

//! A poll tab and a voting manager whose polls a test sets. The tab starts out of sync, until a test pushes a synced state.
struct Fixture
{
    qt_test::FakeNode node;
    qt_test::FakeSideStakeManager sidestakes;
    qt_test::FakeGuiState gui_state;
    qt_test::UnencryptedFakeWallet wallet;
    qt_test::FakeWalletTxSource tx_source;
    qt_test::FakeVotingManager voting;
    qt_test::FakeResearcherContext researcher_context;
    std::shared_ptr<interfaces::WalletCoinSource> coin_source = interfaces::MakeSyntheticCoinSource(0, 0);
    OptionsModel options{node, sidestakes};
    WalletModel wallet_model{wallet, tx_source, *coin_source, &options};
    ClientModel client{node, gui_state, nullptr};
    VotingModel model{voting, researcher_context, client, options, wallet_model};
    PollTab tab;
};

//! Opens the table's context menu on poll A, refreshes the tab to other polls
//! while the menu is open, then chooses the action named \p action_text. A
//! failure marks the running test failed.
void ChooseAfterARefresh(Fixture& f, const QString& action_text)
{
    interfaces::GuiStateSnapshot synced;
    synced.sequence = 1;
    synced.initial_download = false;
    synced.out_of_sync = false;
    f.gui_state.Push(synced);
    QTRY_VERIFY(f.model.available());

    f.voting.m_poll_table = {Poll('a', "Poll A")};
    f.tab.setVotingModel(&f.model);
    f.tab.changeViewMode(PollTab::ViewTable);
    f.tab.show();
    f.tab.refresh();

    QTableView* const table = f.tab.findChild<QTableView*>(QStringLiteral("table"));
    QVERIFY(table != nullptr);
    QTRY_COMPARE(Titles(*table), QStringList{QStringLiteral("Poll A")});
    table->selectRow(0);

    const char* step = "opening the menu";

    // Runs in the menu's event loop, where a refresh in the wallet also ends.
    QTimer driver;
    driver.setSingleShot(true);
    QObject::connect(&driver, &QTimer::timeout, table, [&] {
        QMenu* const menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        if (!menu) return;

        step = "refreshing the tab";
        f.voting.m_poll_table = {Poll('b', "Poll B"), Poll('c', "Poll C")};
        f.tab.refresh();
        const QStringList refreshed{QStringLiteral("Poll B"), QStringLiteral("Poll C")};
        if (!QTest::qWaitFor([&] { return Titles(*table) == refreshed; }, STEP_TIMEOUT_MSECS)) return;

        step = "choosing the action";
        for (QAction* action : menu->actions()) {
            if (action->text() == action_text) {
                menu->setActiveAction(action);
                QTest::keyClick(menu, Qt::Key_Return);
                return;
            }
        }
    });

    // A step that fails leaves the menu open: close it, so that exec() returns.
    bool timed_out = false;
    QTimer backstop;
    backstop.setSingleShot(true);
    QObject::connect(&backstop, &QTimer::timeout, table, [&] {
        timed_out = true;
        if (QWidget* const popup = QApplication::activePopupWidget()) popup->close();
    });

    driver.start(0);
    backstop.start(MENU_TIMEOUT_MSECS);
    emit table->customContextMenuRequested(QPoint(0, 0));
    backstop.stop();

    QVERIFY2(!timed_out, step);
}
} // anonymous namespace

void PollTabTests::showResultsAfterARefreshShowsThePollClicked()
{
    Fixture f;
    ChooseAfterARefresh(f, QStringLiteral("Show Results"));
    if (QTest::currentTestFailed()) return;

    const PollResultDialog* const dialog = f.tab.findChild<PollResultDialog*>();
    QVERIFY(dialog != nullptr);

    const QLabel* const id = dialog->findChild<QLabel*>(QStringLiteral("idLabel"));
    QVERIFY(id != nullptr);
    QCOMPARE(id->text(), QString(64, QLatin1Char('a')));

    const QLabel* const title = dialog->findChild<QLabel*>(QStringLiteral("titleLabel"));
    QVERIFY(title != nullptr);
    QCOMPARE(title->text(), QStringLiteral("Poll A"));
}

void PollTabTests::voteAfterARefreshShowsThePollClicked()
{
    Fixture f;
    ChooseAfterARefresh(f, QStringLiteral("Vote"));
    if (QTest::currentTestFailed()) return;

    const VoteWizard* const wizard = f.tab.findChild<VoteWizard*>();
    QVERIFY(wizard != nullptr);

    const QLabel* const title = wizard->findChild<QLabel*>(QStringLiteral("pollTitleLabel"));
    QVERIFY(title != nullptr);
    QCOMPARE(title->text(), QStringLiteral("Poll A"));
}
