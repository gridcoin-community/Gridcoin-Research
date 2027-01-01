// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "coincontroltests.h"

#include "coincontrolfakes.h"
#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"

#include <interfaces/wallet.h>
#include <key_io.h>
#include <primitives/transaction.h>
#include <pubkey.h>
#include <qt/optionsmodel.h>
#include <qt/quick/coincontroladapter.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/test/modelfakes.h>
#include <uint256.h>

#include <QCoreApplication>
#include <QSignalSpy>
#include <QString>
#include <QTest>
#include <QThreadPool>
#include <QUrl>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using State = CoinControlAdapter::ChangeState;

//! The carried root's URL; these front ends never construct, so it is never
//! loaded.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

//! A valid address of the selected chain, distinct for each `b`.
QString Address(unsigned char b)
{
    return QString::fromStdString(EncodeDestination(CKeyID(uint160(std::vector<unsigned char>(20, b)))));
}

//! A string of the Widgets send dialog.
QString DialogText(const char* source_text)
{
    return QCoreApplication::translate("SendCoinsDialog", source_text);
}

const COutPoint COIN_A{uint256S("0a"), 1};

//! The models over a CoinWallet, and a front end attached to them as GuiMain
//! attaches it; then the detach, which runs before any of them goes.
struct Harness {
    Harness() : fe(ROOT_URL, qml_test::CountingCallbacks(disconnects)) { fe.attachModels(models.bundle()); }
    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;

    qml_test::CoinWallet& wallet() { return static_cast<qml_test::CoinWallet&>(models.wallet()); }
    CoinControlAdapter& coins() { return fe.provider().coinControl(); }

    qml_test::ModelHarness models{std::make_unique<qml_test::CoinWallet>()};
    //! Joins the global pool, so no pooled read outlives the fakes.
    qml_test::ScopeExit reap{[] { QThreadPool::globalInstance()->waitForDone(); }};
    //! For a case to hold a wallet call with.
    qt_test::FakeLatch latch;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe;
    qml_test::ScopeExit detach{[this] {
        latch.open = true;
        fe.detachModels();
    }};
};

//! Pumps until the change address is in `state`.
bool WaitState(CoinControlAdapter& coins, State state)
{
    return qml_test::PumpUntil([&] { return coins.changeState() == state; }, qml_test::WAIT_BOUND);
}

//! Posts a no-op on the serial lane and pumps until it is delivered: every
//! call posted before it has then been delivered or dropped.
bool SerialProbe(QmlCallRunner& runner)
{
    auto delivered = std::make_shared<bool>(false);
    if (!runner.postSerial([] {}, [delivered] { *delivered = true; })) return false;
    return qml_test::PumpUntil([delivered] { return *delivered; }, qml_test::WAIT_BOUND);
}

} // namespace

void QmlCoinControlTests::sectionFollowsTheOption()
{
    Harness h;
    OptionsModel& options = h.models.options;
    QSignalSpy changed(&h.coins(), &CoinControlAdapter::featuresEnabledChanged);
    QVERIFY(!options.getCoinControlFeatures());
    QVERIFY(!h.coins().featuresEnabled());

    QVERIFY(h.coins().toggleFeatures());
    QVERIFY(options.getCoinControlFeatures());
    QVERIFY(h.coins().featuresEnabled());
    QCOMPARE(changed.count(), 1);

    // The settings screen writes the same option.
    options.toggleCoinControlFeatures();
    QVERIFY(!h.coins().featuresEnabled());
    QCOMPARE(changed.count(), 2);

    // Coin control has a part in the next send only while the section is shown.
    h.coins().control().Select(COIN_A);
    QVERIFY(!h.coins().active());
    QVERIFY(h.coins().toggleFeatures());
    QVERIFY(h.coins().active());
    h.coins().control().UnSelectAll();
    QVERIFY(!h.coins().active());
    h.coins().setChangeEnabled(true);
    QVERIFY(h.coins().active());
}

void QmlCoinControlTests::badChangeAddress()
{
    Harness h;
    CoinControlAdapter& coins = h.coins();
    QVERIFY(SerialProbe(h.fe.callRunner()));
    const int label_calls = h.wallet().m_label_calls;
    const int pub_key_calls = h.wallet().m_pub_key_calls;
    QCOMPARE(coins.changeState(), State::None);
    QCOMPARE(coins.changeLabelText(), QString());

    coins.setChangeEnabled(true);
    QCOMPARE(coins.changeState(), State::Empty);
    QVERIFY(!coins.changeLabelText().isEmpty());
    QCOMPARE(coins.control().dest_change, std::string());

    coins.setChangeText(QStringLiteral("nonsense"));
    QCOMPARE(coins.changeState(), State::Invalid);
    QCOMPARE(coins.changeLabelText(), DialogText("WARNING: Invalid Gridcoin address"));
    QCOMPARE(coins.control().dest_change, std::string());

    // An address that becomes invalid is no longer used.
    coins.setChangeText(Address(5));
    QCOMPARE(coins.control().dest_change, Address(5).toStdString());
    QVERIFY(WaitState(coins, State::Unknown));
    const int asked = h.wallet().m_label_calls;
    QCOMPARE(asked, label_calls + 1);
    coins.setChangeText(Address(5) + QStringLiteral("x"));
    QCOMPARE(coins.changeState(), State::Invalid);
    QCOMPARE(coins.control().dest_change, std::string());
    coins.setChangeText(QString());
    QCOMPARE(coins.changeState(), State::Empty);
    QCOMPARE(coins.control().dest_change, std::string());

    // The wallet was asked about the address only.
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QCOMPARE(h.wallet().m_label_calls.load(), asked);
    QCOMPARE(h.wallet().m_pub_key_calls.load(), pub_key_calls + 2);
}

void QmlCoinControlTests::changeAddressLabels()
{
    Harness h;
    CoinControlAdapter& coins = h.coins();
    h.wallet().book(Address(5).toStdString(), "Savings");
    // In the address book, but without a label.
    h.wallet().book(Address(6).toStdString(), "");
    coins.setChangeEnabled(true);

    coins.setChangeText(Address(5));
    QVERIFY(WaitState(coins, State::Label));
    QCOMPARE(coins.changeLabelText(), QStringLiteral("Savings"));

    h.wallet().m_has_key = true;
    coins.setChangeText(Address(6));
    QVERIFY(WaitState(coins, State::NoLabel));
    QCOMPARE(coins.changeLabelText(), DialogText("(no label)"));

    // isMine() answers yes for this one too; only the key counts.
    h.wallet().m_has_key = false;
    coins.setChangeText(Address(7));
    QVERIFY(qml_test::PumpUntil([&] { return coins.changeState() != State::Checking; }, qml_test::WAIT_BOUND));
    QCOMPARE(coins.changeState(), State::Unknown);
    QCOMPARE(coins.changeLabelText(), DialogText("WARNING: unknown change address"));
    // It is used all the same.
    QCOMPARE(coins.control().dest_change, Address(7).toStdString());
}

void QmlCoinControlTests::newerAddressWins()
{
    // Replaced by another address: that one is looked up next, and those typed
    // in between are not.
    {
        Harness h;
        CoinControlAdapter& coins = h.coins();
        h.wallet().book(Address(5).toStdString(), "Savings");
        QVERIFY(SerialProbe(h.fe.callRunner()));
        const int before = h.wallet().m_label_calls;
        h.wallet().m_label_latch = &h.latch;
        coins.setChangeEnabled(true);
        coins.setChangeText(Address(5));
        QVERIFY(qml_test::PumpUntil([&] { return h.wallet().m_label_calls == before + 1; }, qml_test::WAIT_BOUND));
        coins.setChangeText(Address(6));
        coins.setChangeText(Address(7));
        QCOMPARE(coins.changeState(), State::Checking);
        QCOMPARE(coins.control().dest_change, Address(7).toStdString());
        h.latch.open = true;
        QVERIFY(qml_test::PumpUntil([&] { return coins.changeState() != State::Checking; }, qml_test::WAIT_BOUND));
        QCOMPARE(coins.changeState(), State::Unknown);
        QCOMPARE(coins.changeLabelText(), DialogText("WARNING: unknown change address"));
        QCOMPARE(h.wallet().m_label_calls.load(), before + 2);
    }

    // Replaced by a text that is no address.
    {
        Harness h;
        CoinControlAdapter& coins = h.coins();
        h.wallet().book(Address(5).toStdString(), "Savings");
        QVERIFY(SerialProbe(h.fe.callRunner()));
        const int before = h.wallet().m_label_calls;
        h.wallet().m_label_latch = &h.latch;
        coins.setChangeEnabled(true);
        coins.setChangeText(Address(5));
        QVERIFY(qml_test::PumpUntil([&] { return h.wallet().m_label_calls == before + 1; }, qml_test::WAIT_BOUND));
        coins.setChangeText(QStringLiteral("nonsense"));
        h.latch.open = true;
        QVERIFY(SerialProbe(h.fe.callRunner()));
        QCOMPARE(coins.changeState(), State::Invalid);
        QCOMPARE(coins.changeLabelText(), DialogText("WARNING: Invalid Gridcoin address"));
    }
}

void QmlCoinControlTests::newAddressDropsTheOldLabel()
{
    Harness h;
    CoinControlAdapter& coins = h.coins();
    h.wallet().book(Address(5).toStdString(), "Savings");
    coins.setChangeEnabled(true);
    coins.setChangeText(Address(5));
    QVERIFY(WaitState(coins, State::Label));
    QCOMPARE(coins.changeLabelText(), QStringLiteral("Savings"));

    // At once, before the wallet has said anything about the new address.
    coins.setChangeText(Address(6));
    QCOMPARE(coins.changeState(), State::Checking);
    QCOMPARE(coins.changeLabelText(), QString());
}

void QmlCoinControlTests::importDuringTheLookup()
{
    // After the first call, the one for the key, or after the one for the label.
    for (const int calls : {1, 2}) {
        Harness h;
        CoinControlAdapter& coins = h.coins();
        h.wallet().importAfterCalls(calls, Address(5).toStdString(), "Savings");
        coins.setChangeEnabled(true);
        coins.setChangeText(Address(5));
        QVERIFY(qml_test::PumpUntil([&] { return coins.changeState() != State::Checking; }, qml_test::WAIT_BOUND));
        // "(no label)" would be true neither before nor after the import.
        QCOMPARE(coins.changeState(), State::Label);
        QCOMPARE(coins.changeLabelText(), QStringLiteral("Savings"));
    }

    // An address with a label is imported without one, which empties the label.
    {
        Harness h;
        CoinControlAdapter& coins = h.coins();
        h.wallet().book(Address(5).toStdString(), "Savings");
        h.wallet().importAfterCalls(1, Address(5).toStdString(), "");
        coins.setChangeEnabled(true);
        coins.setChangeText(Address(5));
        QVERIFY(qml_test::PumpUntil([&] { return coins.changeState() != State::Checking; }, qml_test::WAIT_BOUND));
        // The address was never unknown to the wallet.
        QCOMPARE(coins.changeState(), State::NoLabel);
        QCOMPARE(coins.changeLabelText(), DialogText("(no label)"));
    }
}

void QmlCoinControlTests::spacesAroundTheAddress()
{
    Harness h;
    CoinControlAdapter& coins = h.coins();
    h.wallet().book(Address(5).toStdString(), "Savings");
    coins.setChangeEnabled(true);
    // The wallet gets the address, and the text stays as it was typed.
    const QString text = QStringLiteral(" ") + Address(5) + QStringLiteral(" ");
    coins.setChangeText(text);
    QCOMPARE(coins.control().dest_change, Address(5).toStdString());
    QCOMPARE(coins.changeText(), text);
    QVERIFY(WaitState(coins, State::Label));
}

void QmlCoinControlTests::untickedBoxDropsTheAddress()
{
    Harness h;
    CoinControlAdapter& coins = h.coins();
    coins.setChangeEnabled(true);
    coins.setChangeText(Address(5));
    QCOMPARE(coins.control().dest_change, Address(5).toStdString());

    coins.setChangeEnabled(false);
    QCOMPARE(coins.control().dest_change, std::string());
    QCOMPARE(coins.changeState(), State::None);
    QCOMPARE(coins.changeLabelText(), QString());
    QCOMPARE(coins.changeText(), Address(5));

    coins.setChangeEnabled(true);
    QCOMPARE(coins.control().dest_change, Address(5).toStdString());
    QVERIFY(WaitState(coins, State::Unknown));
}

void QmlCoinControlTests::lookupRunsOffTheGuiThread()
{
    const std::thread::id gui = std::this_thread::get_id();
    Harness h;
    CoinControlAdapter& coins = h.coins();
    coins.setChangeEnabled(true);
    coins.setChangeText(Address(5));
    QVERIFY(WaitState(coins, State::Unknown));
    QVERIFY(h.wallet().m_label_calls > 0);
    QVERIFY(h.wallet().m_pub_key_calls > 0);
    QVERIFY2(h.wallet().m_label_thread.load() != gui, "getAddressLabel ran on the GUI thread");
    QVERIFY2(h.wallet().m_pub_key_thread.load() != gui, "getPubKey ran on the GUI thread");
}

void QmlCoinControlTests::resetClearsEverything()
{
    Harness h;
    CoinControlAdapter& coins = h.coins();
    QVERIFY(coins.toggleFeatures());
    coins.control().Select(COIN_A);
    coins.setChangeEnabled(true);
    coins.setChangeText(Address(5));
    QVERIFY(WaitState(coins, State::Unknown));
    QVERIFY(coins.active());

    QSignalSpy address(&coins, &CoinControlAdapter::changeAddressChanged);
    QSignalSpy active(&coins, &CoinControlAdapter::activeChanged);
    QVERIFY(coins.reset());
    QVERIFY(!coins.control().HasSelected());
    QCOMPARE(coins.control().dest_change, std::string());
    QCOMPARE(coins.changeText(), QString());
    QVERIFY(!coins.changeEnabled());
    QCOMPARE(coins.changeState(), State::None);
    QCOMPARE(coins.changeLabelText(), QString());
    QVERIFY(!coins.active());
    QCOMPARE(address.count(), 1);
    QCOMPARE(active.count(), 1);
    // The section stays open.
    QVERIFY(coins.featuresEnabled());
}

void QmlCoinControlTests::detachDropsTheLookup()
{
    Harness h;
    CoinControlAdapter& coins = h.coins();
    h.wallet().book(Address(5).toStdString(), "Savings");
    QVERIFY(SerialProbe(h.fe.callRunner()));
    const int before = h.wallet().m_label_calls;
    h.wallet().m_label_latch = &h.latch;
    coins.setChangeEnabled(true);
    coins.setChangeText(Address(5));
    QVERIFY(qml_test::PumpUntil([&] { return h.wallet().m_label_calls == before + 1; }, qml_test::WAIT_BOUND));

    // The adapter alone: its runner still delivers.
    QSignalSpy address(&coins, &CoinControlAdapter::changeAddressChanged);
    QSignalSpy active(&coins, &CoinControlAdapter::activeChanged);
    coins.detach();
    h.latch.open = true;
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QCOMPARE(address.count(), 0);
    QCOMPARE(coins.changeState(), State::Checking);

    // Detached, it follows no option and refuses every change.
    h.models.options.toggleCoinControlFeatures();
    QVERIFY(!coins.featuresEnabled());
    QVERIFY(!coins.toggleFeatures());
    QVERIFY(!coins.reset());
    coins.setChangeText(QString());
    QCOMPARE(coins.changeText(), Address(5));
    coins.setChangeEnabled(false);
    QVERIFY(coins.changeEnabled());
    QCOMPARE(address.count(), 0);
    QCOMPARE(active.count(), 0);
}
