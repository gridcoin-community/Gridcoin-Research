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
#include <qt/guiipcworker.h>
#include <qt/optionsmodel.h>
#include <qt/quick/coincontroladapter.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/sendadapter.h>
#include <qt/quick/sendrecipientmodel.h>
#include <qt/quick/walletopgate.h>
#include <qt/quick/walletpromptlatch.h>
#include <qt/test/modelfakes.h>
#include <uint256.h>

#include <QAbstractItemModel>
#include <QByteArray>
#include <QChar>
#include <QColor>
#include <QCoreApplication>
#include <QMetaObject>
#include <QPointF>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QString>
#include <QTest>
#include <QThreadPool>
#include <QUrl>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <set>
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
const COutPoint COIN_B{uint256S("0b"), 2};
const COutPoint COIN_C{uint256S("0c"), 0};

interfaces::SendCoinsResult Result(interfaces::SendCoinsStatus status, int64_t fee = 0)
{
    interfaces::SendCoinsResult result;
    result.status = status;
    result.fee = fee;
    if (status == interfaces::SendCoinsStatus::OK) result.txid_hex = "abcdef0123456789";
    return result;
}

//! The models over a CoinWallet, and a front end attached to them as GuiMain
//! attaches it; then the detach, which runs before any of them goes.
struct Harness {
    Harness() : fe(ROOT_URL, qml_test::CountingCallbacks(disconnects)) { fe.attachModels(models.bundle()); }
    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;

    qml_test::CoinWallet& wallet() { return static_cast<qml_test::CoinWallet&>(models.wallet()); }
    CoinControlAdapter& coins() { return fe.provider().coinControl(); }
    SendAdapter& send() { return fe.provider().sendAdapter(); }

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

//! Sets the first row's recipient and an amount of 1.
bool Fill(SendAdapter& adapter, const QString& address)
{
    return adapter.updateRecipient(0, QVariantMap{{QStringLiteral("recipient"), address},
                                                  {QStringLiteral("amount"), QStringLiteral("1")}});
}

QString FirstRecipient(SendAdapter& adapter)
{
    QAbstractItemModel* rows = adapter.recipients();
    return rows->data(rows->index(0, 0), SendRecipientModel::RecipientRole).toString();
}

//! Sends the rows and pumps until the confirmation is asked for; the request's
//! id, or 0. `text`, when given, receives the confirmation's text.
quint64 SendAndAsk(SendAdapter& adapter, QString* text = nullptr)
{
    QSignalSpy confirm(&adapter, &SendAdapter::sendConfirmationRequested);
    const quint64 id = adapter.send();
    if (id == 0 || !qml_test::PumpUntil([&confirm] { return confirm.count() == 1; }, qml_test::WAIT_BOUND)) return 0;
    if (text) *text = confirm.at(0).at(2).toString();
    return confirm.at(0).at(0).toULongLong() == id ? id : 0;
}

//! The logged sendCoins calls, in order.
std::vector<qt_test::ScriptedWallet::Call> Sends(const qt_test::ScriptedWallet& wallet)
{
    std::vector<qt_test::ScriptedWallet::Call> sends;
    for (const qt_test::ScriptedWallet::Call& call : wallet.log()) {
        if (call.method == qt_test::ScriptedWallet::Method::SendCoins) sends.push_back(call);
    }
    return sends;
}

//! The coin control a call was made with; an empty one when it had none.
interfaces::WalletCoinControl CoinControlOf(const qt_test::ScriptedWallet::Call& call)
{
    return call.coin_control.value_or(interfaces::WalletCoinControl{});
}

SendAdapter::Outcome OutcomeOf(const QSignalSpy& finished, int index)
{
    return finished.at(index).at(1).value<SendAdapter::Outcome>();
}

//! The line of the confirmation that names the change address.
QString ChangeLine(const QString& address)
{
    return DialogText("Change to: %1").arg(address);
}

//! Keeps a closed QML window from quitting the application for the life of a
//! test.
class NoQuitOnLastWindow
{
public:
    NoQuitOnLastWindow() : m_old(qApp->quitOnLastWindowClosed()) { qApp->setQuitOnLastWindowClosed(false); }
    ~NoQuitOnLastWindow() { qApp->setQuitOnLastWindowClosed(m_old); }
    NoQuitOnLastWindow(const NoQuitOnLastWindow&) = delete;
    NoQuitOnLastWindow& operator=(const NoQuitOnLastWindow&) = delete;

private:
    bool m_old;
};

QString Text(QObject* object)
{
    return object ? object->property("text").toString() : QString();
}

bool Has(QObject* object, const char* property)
{
    return object && object->property(property).toBool();
}

QString ColorOf(QObject* object, const char* property)
{
    return object ? object->property(property).value<QColor>().name() : QString();
}

//! Emits a button's clicked signal. Unlike a mouse click it is not refused by a
//! disabled button, and it moves no focus by itself.
bool Click(QObject* button)
{
    return button && QMetaObject::invokeMethod(button, "clicked");
}

//! The send page in a window, loaded and dropped as the main window does with
//! its pages, over the harness's front end.
struct SendPage {
    explicit SendPage(Harness& h)
    {
        QmlProvider::install(&h.fe.provider());
        engine.addImportPath(QStringLiteral("qrc:/qt/qml"));
        QQmlComponent component(&engine);
        component.setData("import QtQuick\nimport QtQuick.Controls\nimport Gridcoin.App\n"
                          "ApplicationWindow {\n"
                          "    width: 900\n"
                          "    height: 700\n"
                          "    visible: true\n"
                          "    Loader {\n"
                          "        objectName: \"pageLoader\"\n"
                          "        anchors.fill: parent\n"
                          "        sourceComponent: Component { SendView {} }\n"
                          "    }\n"
                          "}\n",
                          QUrl(QStringLiteral("qrc:/qmltest/coincontrolpage.qml")));
        object.reset(component.create());
        errors = component.errorString();
        window = qobject_cast<QQuickWindow*>(object.get());
        loader = object ? object->findChild<QObject*>(QStringLiteral("pageLoader")) : nullptr;
    }
    SendPage(const SendPage&) = delete;
    SendPage& operator=(const SendPage&) = delete;

    //! The object named `name` on the page there is now, or null.
    QObject* item(const char* name) const
    {
        QObject* page = loader ? loader->property("item").value<QObject*>() : nullptr;
        return page ? page->findChild<QObject*>(QString::fromLatin1(name)) : nullptr;
    }
    //! The first row's delegate exists, so Send can commit its fields.
    bool rowReady() const
    {
        return qml_test::PumpUntil(
            [this] {
                QObject* list = item("recipientList");
                QQuickItem* row = nullptr;
                if (list) {
                    // The list applies a change of its model only when it is laid out.
                    QMetaObject::invokeMethod(list, "forceLayout");
                    QMetaObject::invokeMethod(list, "itemAtIndex", Q_RETURN_ARG(QQuickItem*, row), Q_ARG(int, 0));
                }
                return row != nullptr;
            },
            qml_test::WAIT_BOUND);
    }
    //! Gives the change address field the focus and types `text` into it.
    bool type(const QString& text)
    {
        QObject* field = item("changeAddressField");
        if (!window || !field) return false;
        window->requestActivate();
        if (!QTest::qWaitForWindowActive(window)) return false;
        QMetaObject::invokeMethod(field, "forceActiveFocus");
        if (!Has(field, "activeFocus")) return false;
        for (const QChar c : text) QTest::keyClick(window, c.toLatin1());
        QCoreApplication::processEvents();
        return true;
    }

    //! Clicks the centre of an item with a real mouse press and release, once the
    //! page has been laid out.
    bool mouseClick(const char* name)
    {
        QQuickItem* target = qobject_cast<QQuickItem*>(item(name));
        if (!window || !target || !target->isVisible() || !target->isEnabled()) return false;
        window->requestActivate();
        if (!QTest::qWaitForWindowActive(window)) return false;
        QCoreApplication::sendPostedEvents();
        // Forces the layout's pending changes, so that the item is in its place.
        (void)window->grabWindow();
        const QPointF centre = target->mapToScene(QPointF(target->width() / 2, target->height() / 2));
        QTest::mouseClick(window, Qt::LeftButton, Qt::NoModifier, centre.toPoint());
        return true;
    }

    NoQuitOnLastWindow no_quit;
    qml_test::ScopeExit uninstall{[] { QmlProvider::install(nullptr); }};
    QQmlEngine engine;
    QString errors;
    std::unique_ptr<QObject> object;
    QQuickWindow* window{nullptr};
    QObject* loader{nullptr};
};

//! MMPTheme.cCarminePink, the colour of an invalid field.
const QString MARKED = QStringLiteral("#ed5144");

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
    QSignalSpy active(&h.coins(), &CoinControlAdapter::activeChanged);
    QVERIFY(h.coins().toggleFeatures());
    QVERIFY(h.coins().active());
    QVERIFY(active.count() > 0);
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

    // A script's address has no key to ask for.
    h.wallet().m_has_key = true;
    const std::string script = EncodeDestination(CScriptID(uint160(std::vector<unsigned char>(20, 8))));
    coins.setChangeText(QString::fromStdString(script));
    QVERIFY(qml_test::PumpUntil([&] { return coins.changeState() != State::Checking; }, qml_test::WAIT_BOUND));
    QCOMPARE(coins.changeState(), State::Unknown);
    QCOMPARE(coins.control().dest_change, script);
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
        QVERIFY(SerialProbe(h.fe.callRunner()));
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
        // The second one waits for a call that the first answer would post.
        QVERIFY(SerialProbe(h.fe.callRunner()));
        QCOMPARE(coins.changeState(), State::Invalid);
        QCOMPARE(coins.changeLabelText(), DialogText("WARNING: Invalid Gridcoin address"));
        QCOMPARE(h.wallet().m_label_calls.load(), before + 1);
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
    // The wallet's answer about the address may still be on its way.
    QVERIFY(SerialProbe(h.fe.callRunner()));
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
    QVERIFY(SerialProbe(h.fe.callRunner()));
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

void QmlCoinControlTests::sendCarriesCoinsAndChange()
{
    Harness h;
    QSignalSpy finished(&h.send(), &SendAdapter::finished);
    QVERIFY(h.coins().toggleFeatures());
    h.coins().control().Select(COIN_A);
    h.coins().control().Select(COIN_B);
    h.coins().setChangeEnabled(true);
    h.coins().setChangeText(Address(5));
    // The fee question's second attempt carries them too.
    h.wallet().scriptSend({Result(interfaces::SendCoinsStatus::FeeConfirmationRequired, 123456789),
                           Result(interfaces::SendCoinsStatus::OK)});
    QSignalSpy fee(&h.send(), &SendAdapter::feeConfirmationRequested);
    QVERIFY(Fill(h.send(), Address(1)));
    const quint64 id = SendAndAsk(h.send());
    QVERIFY(id != 0);
    QVERIFY(h.send().confirmSend(id, true));
    QVERIFY(qml_test::PumpUntil([&] { return fee.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(h.send().confirmFee(id, true));
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QCOMPARE(OutcomeOf(finished, 0), SendAdapter::Sent);

    QVERIFY(SerialProbe(h.fe.callRunner()));
    const std::vector<qt_test::ScriptedWallet::Call> sends = Sends(h.wallet());
    QCOMPARE(sends.size(), size_t{2});
    const std::set<COutPoint> expected{COIN_A, COIN_B};
    for (const qt_test::ScriptedWallet::Call& call : sends) {
        QVERIFY2(CoinControlOf(call).selected == expected, "the send does not carry the ticked coins");
        QCOMPARE(CoinControlOf(call).dest_change, Address(5).toStdString());
    }
}

void QmlCoinControlTests::secondPromptKeepsTheCoinControl()
{
    // The passphrase is checked on this worker's thread.
    GuiIpcWorker worker{GuiIpcWorker::Role::Modal};
    Harness h;
    WalletOpGate& gate = h.fe.provider().walletOps();
    QSignalSpy unlock(&gate, &WalletOpGate::unlockRequested);
    QSignalSpy fee(&h.send(), &SendAdapter::feeConfirmationRequested);
    QSignalSpy finished(&h.send(), &SendAdapter::finished);
    const QString passphrase = QStringLiteral("correct horse");
    h.wallet().setPassphrase(passphrase.toStdString());
    h.wallet().setLockState(true, true, false);
    h.wallet().scriptSend({Result(interfaces::SendCoinsStatus::FeeConfirmationRequired, 123456789),
                           Result(interfaces::SendCoinsStatus::OK)});
    QVERIFY(h.coins().toggleFeatures());
    h.coins().control().Select(COIN_A);
    h.coins().setChangeEnabled(true);
    h.coins().setChangeText(Address(5));
    QVERIFY(Fill(h.send(), Address(1)));
    const quint64 id = SendAndAsk(h.send());
    QVERIFY(id != 0);
    QVERIFY(h.send().confirmSend(id, true));
    QVERIFY(qml_test::PumpUntil([&] { return unlock.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(gate.answerUnlock(unlock.at(0).at(0).toULongLong(), passphrase));
    QVERIFY(qml_test::PumpUntil([&] { return fee.count() == 1; }, qml_test::WAIT_BOUND));

    // The authorisation ends while the fee question is open: the passphrase is
    // asked for again, and the attempts after it carry the same.
    h.wallet().expireCapability();
    QVERIFY(h.send().confirmFee(id, true));
    QVERIFY(qml_test::PumpUntil([&] { return unlock.count() == 2; }, qml_test::WAIT_BOUND));
    QVERIFY(gate.answerUnlock(unlock.at(1).at(0).toULongLong(), passphrase));
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QCOMPARE(OutcomeOf(finished, 0), SendAdapter::Sent);
    QVERIFY(SerialProbe(h.fe.callRunner()));
    const std::vector<qt_test::ScriptedWallet::Call> sends = Sends(h.wallet());
    QVERIFY(sends.size() > 1);
    for (const qt_test::ScriptedWallet::Call& call : sends) {
        QVERIFY2(CoinControlOf(call).selected == std::set<COutPoint>{COIN_A}, "an attempt does not carry the ticked coin");
        QCOMPARE(CoinControlOf(call).dest_change, Address(5).toStdString());
    }
}

void QmlCoinControlTests::hiddenSectionSendsPlain()
{
    Harness h;
    QSignalSpy finished(&h.send(), &SendAdapter::finished);
    h.coins().control().Select(COIN_A);
    h.coins().setChangeEnabled(true);
    h.coins().setChangeText(Address(5));
    QVERIFY(!h.coins().featuresEnabled());
    h.wallet().scriptSend({Result(interfaces::SendCoinsStatus::TransactionCreationFailed)});
    QVERIFY(Fill(h.send(), Address(1)));
    QString text;
    const quint64 id = SendAndAsk(h.send(), &text);
    QVERIFY(id != 0);
    QVERIFY2(!text.contains(ChangeLine(QString())), qPrintable(text));
    QVERIFY(h.send().confirmSend(id, true));
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(SerialProbe(h.fe.callRunner()));
    const std::vector<qt_test::ScriptedWallet::Call> sends = Sends(h.wallet());
    QCOMPARE(sends.size(), size_t{1});
    QVERIFY2(!sends[0].coin_control.has_value(), "a hidden section took part in the send");
    // It is remembered for when the section is shown again.
    QVERIFY(h.coins().control().IsSelected(COIN_A));
}

void QmlCoinControlTests::requestKeepsItsCoinControl()
{
    Harness h;
    QSignalSpy finished(&h.send(), &SendAdapter::finished);
    QVERIFY(h.coins().toggleFeatures());
    h.coins().control().Select(COIN_A);
    h.coins().setChangeEnabled(true);
    h.coins().setChangeText(Address(5));
    h.wallet().scriptSend({Result(interfaces::SendCoinsStatus::OK)});
    QVERIFY(Fill(h.send(), Address(1)));
    QString text;
    const quint64 id = SendAndAsk(h.send(), &text);
    QVERIFY(id != 0);
    QVERIFY2(text.contains(ChangeLine(Address(5))), qPrintable(text));

    // Past the adapter's refusals, so that only the request's own copy can
    // keep them out of the send.
    h.coins().control().UnSelectAll();
    h.coins().control().Select(COIN_C);
    h.coins().control().dest_change = Address(6).toStdString();
    QVERIFY(h.send().confirmSend(id, true));
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(SerialProbe(h.fe.callRunner()));
    const std::vector<qt_test::ScriptedWallet::Call> sends = Sends(h.wallet());
    QCOMPARE(sends.size(), size_t{1});
    QVERIFY2(CoinControlOf(sends[0]).selected == std::set<COutPoint>{COIN_A}, "the send carries later coins");
    QCOMPARE(CoinControlOf(sends[0]).dest_change, Address(5).toStdString());
}

void QmlCoinControlTests::confirmationNamesTheChange()
{
    Harness h;
    QVERIFY(h.coins().toggleFeatures());
    QVERIFY(Fill(h.send(), Address(1)));

    QString text;
    quint64 id = SendAndAsk(h.send(), &text);
    QVERIFY(id != 0);
    QVERIFY2(!text.contains(ChangeLine(QString())), qPrintable(text));
    QVERIFY(h.send().confirmSend(id, false));

    h.coins().setChangeEnabled(true);
    h.coins().setChangeText(Address(5));
    id = SendAndAsk(h.send(), &text);
    QVERIFY(id != 0);
    QVERIFY2(text.contains(ChangeLine(Address(5))), qPrintable(text));
    QVERIFY(h.send().confirmSend(id, false));
}

void QmlCoinControlTests::sentClearsTheCoinsOnly()
{
    Harness h;
    QSignalSpy finished(&h.send(), &SendAdapter::finished);
    QVERIFY(h.coins().toggleFeatures());
    h.coins().control().Select(COIN_A);
    h.coins().setChangeEnabled(true);
    h.coins().setChangeText(Address(5));
    h.wallet().scriptSend({Result(interfaces::SendCoinsStatus::OK)});
    QVERIFY(Fill(h.send(), Address(1)));
    const quint64 id = SendAndAsk(h.send());
    QVERIFY(id != 0);
    QVERIFY(h.send().confirmSend(id, true));
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QCOMPARE(OutcomeOf(finished, 0), SendAdapter::Sent);

    QVERIFY(!h.coins().control().HasSelected());
    QCOMPARE(h.coins().control().dest_change, Address(5).toStdString());
    QCOMPARE(h.coins().changeText(), Address(5));
    QVERIFY(h.coins().changeEnabled());

    // With the coins gone and no box ticked, nothing is left of coin control,
    // and the section is told.
    h.coins().setChangeEnabled(false);
    h.coins().control().Select(COIN_B);
    QVERIFY(h.coins().active());
    QSignalSpy active(&h.coins(), &CoinControlAdapter::activeChanged);
    h.coins().selectionSent();
    QVERIFY(!h.coins().active());
    QVERIFY(active.count() > 0);
}

void QmlCoinControlTests::hiddenSentUnticksTheCoins()
{
    Harness h;
    QSignalSpy finished(&h.send(), &SendAdapter::finished);
    QVERIFY(!h.coins().featuresEnabled());
    h.coins().control().Select(COIN_A);
    h.wallet().scriptSend({Result(interfaces::SendCoinsStatus::OK)});
    QVERIFY(Fill(h.send(), Address(1)));
    const quint64 id = SendAndAsk(h.send());
    QVERIFY(id != 0);
    QVERIFY(h.send().confirmSend(id, true));
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QCOMPARE(OutcomeOf(finished, 0), SendAdapter::Sent);
    QVERIFY(!h.coins().control().HasSelected());
}

void QmlCoinControlTests::unsentKeepsEverything()
{
    Harness h;
    QSignalSpy finished(&h.send(), &SendAdapter::finished);
    QVERIFY(h.coins().toggleFeatures());
    h.coins().control().Select(COIN_A);
    h.coins().setChangeEnabled(true);
    h.coins().setChangeText(Address(5));
    QVERIFY(Fill(h.send(), Address(1)));
    h.wallet().scriptSend({Result(interfaces::SendCoinsStatus::TransactionCreationFailed)});

    // First declined at the confirmation, then refused by the wallet.
    for (const bool yes : {false, true}) {
        const quint64 id = SendAndAsk(h.send());
        QVERIFY(id != 0);
        QVERIFY(h.send().confirmSend(id, yes));
        const int done = yes ? 2 : 1;
        QVERIFY(qml_test::PumpUntil([&] { return finished.count() == done; }, qml_test::WAIT_BOUND));
        QCOMPARE(OutcomeOf(finished, done - 1), yes ? SendAdapter::Failed : SendAdapter::Aborted);
        QVERIFY(h.coins().control().IsSelected(COIN_A));
        QCOMPARE(h.coins().control().dest_change, Address(5).toStdString());
        QCOMPARE(h.coins().changeText(), Address(5));
        QVERIFY(h.coins().changeEnabled());
    }

    // Busy: another passphrase prompt is open.
    WalletPromptLatch& latch = h.fe.provider().walletPromptLatch();
    QVERIFY(latch.tryAcquire(WalletPromptLatch::Owner::Security));
    qml_test::ScopeExit release([&latch] { latch.release(WalletPromptLatch::Owner::Security); });
    const quint64 id = SendAndAsk(h.send());
    QVERIFY(id != 0);
    QVERIFY(h.send().confirmSend(id, true));
    QCOMPARE(finished.count(), 3);
    QCOMPARE(OutcomeOf(finished, 2), SendAdapter::Busy);
    QVERIFY(h.coins().control().IsSelected(COIN_A));
    QCOMPARE(h.coins().control().dest_change, Address(5).toStdString());
    QCOMPARE(h.coins().changeText(), Address(5));
    QVERIFY(h.coins().changeEnabled());
}

void QmlCoinControlTests::missingChangeAddressRefusesTheSend()
{
    Harness h;
    CoinControlAdapter& coins = h.coins();
    QSignalSpy confirm(&h.send(), &SendAdapter::sendConfirmationRequested);
    QSignalSpy finished(&h.send(), &SendAdapter::finished);
    QVERIFY(coins.toggleFeatures());
    coins.control().Select(COIN_A);
    QVERIFY(Fill(h.send(), Address(1)));
    coins.setChangeEnabled(true);

    for (const QString& text : {QString(), QStringLiteral("nonsense")}) {
        coins.setChangeText(text);
        QCOMPARE(coins.changeState(), text.isEmpty() ? State::Empty : State::Invalid);
        QCOMPARE(h.send().send(), quint64{0});
        QVERIFY(!h.send().busy());
        QVERIFY(SerialProbe(h.fe.callRunner()));
        QCOMPARE(confirm.count(), 0);
        QCOMPARE(finished.count(), 0);
        QCOMPARE(h.wallet().feeRateCalls(), 0);
        QCOMPARE(h.wallet().sendCalls(), 0);
        QCOMPARE(FirstRecipient(h.send()), Address(1));
        QVERIFY(coins.control().IsSelected(COIN_A));
    }

    // Hidden, the section refuses nothing.
    QVERIFY(coins.toggleFeatures());
    quint64 id = SendAndAsk(h.send());
    QVERIFY(id != 0);
    QVERIFY(h.send().confirmSend(id, false));

    // An address the wallet does not know is warned about, refuses no send and
    // is named in the confirmation.
    QVERIFY(coins.toggleFeatures());
    coins.setChangeText(Address(7));
    QVERIFY(WaitState(coins, State::Unknown));
    QString text;
    id = SendAndAsk(h.send(), &text);
    QVERIFY(id != 0);
    QVERIFY2(text.contains(ChangeLine(Address(7))), qPrintable(text));
    QVERIFY(h.send().confirmSend(id, false));
}

void QmlCoinControlTests::refusedSendMarksTheRows()
{
    // A missing change address does not keep a wrong row from being marked.
    Harness h;
    QVERIFY(h.coins().toggleFeatures());
    h.coins().setChangeEnabled(true);
    QVERIFY(Fill(h.send(), QStringLiteral("nonsense")));
    QAbstractItemModel* rows = h.send().recipients();
    QVERIFY(rows->data(rows->index(0, 0), SendRecipientModel::AddressValidRole).toBool());
    QCOMPARE(h.send().send(), quint64{0});
    QVERIFY(!rows->data(rows->index(0, 0), SendRecipientModel::AddressValidRole).toBool());
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QCOMPARE(h.wallet().sendCalls(), 0);
}

void QmlCoinControlTests::hiddenBeforeTheConfirmation()
{
    // Hidden after Send, while the fee rate is still being read: the send keeps
    // the coins and the address it was started with.
    Harness h;
    QSignalSpy confirm(&h.send(), &SendAdapter::sendConfirmationRequested);
    QSignalSpy finished(&h.send(), &SendAdapter::finished);
    QVERIFY(h.coins().toggleFeatures());
    h.coins().control().Select(COIN_A);
    h.coins().setChangeEnabled(true);
    h.coins().setChangeText(Address(5));
    h.wallet().scriptSend({Result(interfaces::SendCoinsStatus::OK)});
    h.wallet().m_fee_rate_latch = &h.latch;
    QVERIFY(Fill(h.send(), Address(1)));
    QVERIFY(h.send().send() != 0);
    h.models.options.toggleCoinControlFeatures();
    QVERIFY(!h.coins().featuresEnabled());
    QCOMPARE(confirm.count(), 0);
    h.latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return confirm.count() == 1; }, qml_test::WAIT_BOUND));
    const QString text = confirm.at(0).at(2).toString();
    QVERIFY2(text.contains(ChangeLine(Address(5))), qPrintable(text));
    QVERIFY(h.send().confirmSend(confirm.at(0).at(0).toULongLong(), true));
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(SerialProbe(h.fe.callRunner()));
    const std::vector<qt_test::ScriptedWallet::Call> sends = Sends(h.wallet());
    QCOMPARE(sends.size(), size_t{1});
    QVERIFY(CoinControlOf(sends[0]).selected == std::set<COutPoint>{COIN_A});
    QCOMPARE(CoinControlOf(sends[0]).dest_change, Address(5).toStdString());
}

void QmlCoinControlTests::settingsChangeDuringASend()
{
    // The section is hidden while its send runs: the send keeps its copy.
    {
        Harness h;
        QSignalSpy finished(&h.send(), &SendAdapter::finished);
        QVERIFY(h.coins().toggleFeatures());
        h.coins().control().Select(COIN_A);
        h.coins().setChangeEnabled(true);
        h.coins().setChangeText(Address(5));
        h.wallet().scriptSend({Result(interfaces::SendCoinsStatus::OK)});
        QVERIFY(Fill(h.send(), Address(1)));
        const quint64 id = SendAndAsk(h.send());
        QVERIFY(id != 0);
        h.models.options.toggleCoinControlFeatures();
        QVERIFY(h.send().busy());
        QVERIFY(!h.models.options.getCoinControlFeatures());
        QVERIFY2(!h.coins().featuresEnabled(), "the section and the option differ");
        QVERIFY(h.send().confirmSend(id, true));
        QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
        QVERIFY(SerialProbe(h.fe.callRunner()));
        const std::vector<qt_test::ScriptedWallet::Call> sends = Sends(h.wallet());
        QCOMPARE(sends.size(), size_t{1});
        QVERIFY(CoinControlOf(sends[0]).selected == std::set<COutPoint>{COIN_A});
        QCOMPARE(CoinControlOf(sends[0]).dest_change, Address(5).toStdString());
    }

    // Shown while a plain send runs: the send stays a plain one.
    {
        Harness h;
        QSignalSpy finished(&h.send(), &SendAdapter::finished);
        h.coins().control().Select(COIN_A);
        h.wallet().scriptSend({Result(interfaces::SendCoinsStatus::OK)});
        QVERIFY(Fill(h.send(), Address(1)));
        const quint64 id = SendAndAsk(h.send());
        QVERIFY(id != 0);
        h.models.options.toggleCoinControlFeatures();
        QVERIFY2(h.coins().featuresEnabled(), "the section and the option differ");
        QVERIFY(h.send().confirmSend(id, true));
        QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
        QVERIFY(SerialProbe(h.fe.callRunner()));
        const std::vector<qt_test::ScriptedWallet::Call> sends = Sends(h.wallet());
        QCOMPARE(sends.size(), size_t{1});
        QVERIFY2(!sends[0].coin_control.has_value(), "a section shown later took part in the send");
    }
}

void QmlCoinControlTests::detachDuringASendUnlocks()
{
    Harness h;
    QVERIFY(h.coins().toggleFeatures());
    QVERIFY(Fill(h.send(), Address(1)));
    QVERIFY(SendAndAsk(h.send()) != 0);
    QVERIFY(!h.coins().toggleFeatures());
    // The send adapter alone: nothing is left that would end the send.
    h.send().detach();
    QVERIFY2(h.coins().toggleFeatures(), "the section is still locked");
    QVERIFY(h.coins().reset());
}

void QmlCoinControlTests::lockedDuringASend()
{
    Harness h;
    CoinControlAdapter& coins = h.coins();
    QVERIFY(coins.toggleFeatures());
    coins.control().Select(COIN_A);
    coins.setChangeEnabled(true);
    coins.setChangeText(Address(5));
    QVERIFY(WaitState(coins, State::Unknown));
    QVERIFY(Fill(h.send(), Address(1)));
    const quint64 id = SendAndAsk(h.send());
    QVERIFY(id != 0);
    QVERIFY(h.send().busy());

    QVERIFY(!coins.toggleFeatures());
    QVERIFY(h.models.options.getCoinControlFeatures());
    QVERIFY(coins.featuresEnabled());
    coins.setChangeText(Address(6));
    QCOMPARE(coins.changeText(), Address(5));
    QCOMPARE(coins.control().dest_change, Address(5).toStdString());
    coins.setChangeEnabled(false);
    QVERIFY(coins.changeEnabled());
    QCOMPARE(coins.control().dest_change, Address(5).toStdString());
    QVERIFY(!coins.reset());
    QVERIFY(coins.control().IsSelected(COIN_A));
    QCOMPARE(coins.changeText(), Address(5));

    // Free again once the send has ended.
    QVERIFY(h.send().confirmSend(id, false));
    QVERIFY(!h.send().busy());
    coins.setChangeText(Address(6));
    QCOMPARE(coins.control().dest_change, Address(6).toStdString());
    QVERIFY(coins.reset());
    QVERIFY(coins.toggleFeatures());
}

void QmlCoinControlTests::sectionKeepsItsValuesAcrossPages()
{
    qml_test::Watchdog watchdog("QmlCoinControlTests::sectionKeepsItsValuesAcrossPages");
    Harness h;
    CoinControlAdapter& coins = h.coins();
    SendPage page(h);
    QVERIFY2(page.window && page.loader, qPrintable(page.errors));
    QVERIFY(page.item("coinControlPanel"));
    QVERIFY(!Has(page.item("coinControlPanel"), "visible"));
    QVERIFY(page.mouseClick("coinControlButton"));
    QVERIFY(coins.featuresEnabled());
    QVERIFY(Has(page.item("coinControlPanel"), "visible"));
    QCOMPARE(Text(page.item("coinControlStatus")), DialogText("Inactive"));

    // The field can be used once the box is ticked.
    QVERIFY(!Has(page.item("changeAddressField"), "enabled"));
    QVERIFY(page.mouseClick("changeAddressBox"));
    QVERIFY(coins.changeEnabled());
    QVERIFY(Has(page.item("changeAddressField"), "enabled"));
    QCOMPARE(Text(page.item("coinControlStatus")), DialogText("Active"));
    QVERIFY(page.type(Address(5)));
    QCOMPARE(coins.changeText(), Address(5));
    QCOMPARE(Text(page.item("changeAddressField")), Address(5));
    QVERIFY(WaitState(coins, State::Unknown));
    QCOMPARE(Text(page.item("changeAddressLabel")), DialogText("WARNING: unknown change address"));
    QCOMPARE(ColorOf(page.item("changeAddressLabel"), "color"), MARKED);

    // Another page, and back.
    QVERIFY(page.loader->setProperty("active", false));
    QVERIFY(!page.item("coinControlPanel"));
    QVERIFY(page.loader->setProperty("active", true));
    QVERIFY(Has(page.item("coinControlPanel"), "visible"));
    QVERIFY(Has(page.item("changeAddressBox"), "checked"));
    QCOMPARE(Text(page.item("changeAddressField")), Address(5));
    QCOMPARE(coins.changeText(), Address(5));

    // Reset clears the page's box and field too.
    QVERIFY(page.mouseClick("coinControlReset"));
    QVERIFY(!Has(page.item("changeAddressBox"), "checked"));
    QCOMPARE(Text(page.item("changeAddressField")), QString());

    // The button hides the section again.
    QVERIFY(page.mouseClick("coinControlButton"));
    QVERIFY(!Has(page.item("coinControlPanel"), "visible"));
}

void QmlCoinControlTests::typedAddressIsSent()
{
    qml_test::Watchdog watchdog("QmlCoinControlTests::typedAddressIsSent");
    Harness h;
    QSignalSpy confirm(&h.send(), &SendAdapter::sendConfirmationRequested);
    QSignalSpy finished(&h.send(), &SendAdapter::finished);
    QVERIFY(h.coins().toggleFeatures());
    h.coins().setChangeEnabled(true);
    QVERIFY(Fill(h.send(), Address(1)));
    h.wallet().scriptSend({Result(interfaces::SendCoinsStatus::OK)});
    SendPage page(h);
    QVERIFY2(page.window && page.loader, qPrintable(page.errors));
    QVERIFY(page.rowReady());

    // The click itself moves no focus: a first one, on a text that is not an
    // address yet, leaves it in the field.
    QVERIFY(page.type(Address(5).left(1)));
    QVERIFY(Click(page.item("sendButton")));
    QVERIFY(!h.send().busy());
    QVERIFY2(Has(page.item("changeAddressField"), "activeFocus"), "the click moved the focus");

    // The rest is typed and sent with no Return and no focus change.
    QVERIFY(page.type(Address(5).mid(1)));
    QVERIFY(Click(page.item("sendButton")));
    QVERIFY(qml_test::PumpUntil([&] { return confirm.count() == 1; }, qml_test::WAIT_BOUND));
    const QString text = confirm.at(0).at(2).toString();
    QVERIFY2(text.contains(ChangeLine(Address(5))), qPrintable(text));
    QVERIFY(h.send().confirmSend(confirm.at(0).at(0).toULongLong(), true));
    QVERIFY(qml_test::PumpUntil([&] { return finished.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(SerialProbe(h.fe.callRunner()));
    const std::vector<qt_test::ScriptedWallet::Call> sends = Sends(h.wallet());
    QCOMPARE(sends.size(), size_t{1});
    QCOMPARE(CoinControlOf(sends[0]).dest_change, Address(5).toStdString());
}

void QmlCoinControlTests::sectionIsOffDuringASend()
{
    qml_test::Watchdog watchdog("QmlCoinControlTests::sectionIsOffDuringASend");
    Harness h;
    QSignalSpy confirm(&h.send(), &SendAdapter::sendConfirmationRequested);
    QVERIFY(h.coins().toggleFeatures());
    h.coins().setChangeEnabled(true);
    h.coins().setChangeText(Address(5));
    QVERIFY(Fill(h.send(), Address(1)));
    SendPage page(h);
    QVERIFY2(page.window && page.loader, qPrintable(page.errors));
    QVERIFY(page.rowReady());
    const std::vector<const char*> controls{"changeAddressBox", "changeAddressField", "coinControlReset",
                                            "coinControlButton"};
    for (const char* name : controls) QVERIFY2(Has(page.item(name), "enabled"), name);

    // From the first moment of the send, while the fee rate is being read.
    h.wallet().m_fee_rate_latch = &h.latch;
    QVERIFY(Click(page.item("sendButton")));
    QVERIFY(h.send().busy());
    for (const char* name : controls) QVERIFY2(!Has(page.item(name), "enabled"), name);

    h.latch.open = true;
    QVERIFY(qml_test::PumpUntil([&] { return confirm.count() == 1; }, qml_test::WAIT_BOUND));
    for (const char* name : controls) QVERIFY2(!Has(page.item(name), "enabled"), name);
    QVERIFY(h.send().confirmSend(confirm.at(0).at(0).toULongLong(), false));
    for (const char* name : controls) QVERIFY2(Has(page.item(name), "enabled"), name);
}

void QmlCoinControlTests::refusedSendMarksTheField()
{
    qml_test::Watchdog watchdog("QmlCoinControlTests::refusedSendMarksTheField");
    Harness h;
    QSignalSpy confirm(&h.send(), &SendAdapter::sendConfirmationRequested);
    QVERIFY(h.coins().toggleFeatures());
    QVERIFY(Fill(h.send(), Address(1)));
    SendPage page(h);
    QVERIFY2(page.window && page.loader, qPrintable(page.errors));
    QVERIFY(page.rowReady());
    QObject* field = page.item("changeAddressField");
    QObject* label = page.item("changeAddressLabel");
    QVERIFY(field);
    QVERIFY(label);

    // The box is not ticked: nothing is asked for, and nothing is marked.
    QVERIFY(ColorOf(field, "placeholderTextColor") != MARKED);
    h.coins().setChangeEnabled(true);

    // Empty: the hint in the field is marked, and the line below says why.
    QVERIFY(Click(page.item("sendButton")));
    QVERIFY(!h.send().busy());
    QCOMPARE(ColorOf(field, "placeholderTextColor"), MARKED);
    QCOMPARE(ColorOf(label, "color"), MARKED);
    QVERIFY(Has(label, "visible"));
    QCOMPARE(Text(label), h.coins().changeLabelText());
    QVERIFY(!Text(label).isEmpty());

    // Not an address: its text is marked.
    QVERIFY(page.type(QStringLiteral("nonsense")));
    QVERIFY(Click(page.item("sendButton")));
    QVERIFY(!h.send().busy());
    QCOMPARE(ColorOf(field, "color"), MARKED);
    QCOMPARE(ColorOf(label, "color"), MARKED);
    QCOMPARE(Text(label), DialogText("WARNING: Invalid Gridcoin address"));
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QCOMPARE(confirm.count(), 0);

    // An address with a label: no mark, and the send starts.
    h.wallet().book(Address(5).toStdString(), "<b>Savings</b>");
    h.coins().setChangeText(Address(5));
    QVERIFY(WaitState(h.coins(), State::Label));
    QCOMPARE(Text(field), Address(5));
    QVERIFY(ColorOf(field, "color") != MARKED);
    QVERIFY(ColorOf(label, "color") != MARKED);
    QCOMPARE(Text(label), QStringLiteral("<b>Savings</b>"));
    QCOMPARE(label->property("textFormat").toInt(), int{Qt::PlainText});
    QVERIFY(Click(page.item("sendButton")));
    QVERIFY(qml_test::PumpUntil([&] { return confirm.count() == 1; }, qml_test::WAIT_BOUND));
    QVERIFY(h.send().confirmSend(confirm.at(0).at(0).toULongLong(), false));
}

void QmlCoinControlTests::attachedAgainLooksUpTheAddress()
{
    Harness h;
    CoinControlAdapter& coins = h.coins();
    h.wallet().book(Address(5).toStdString(), "Savings");
    QVERIFY(coins.toggleFeatures());
    coins.control().Select(COIN_A);
    QVERIFY(SerialProbe(h.fe.callRunner()));
    const int before = h.wallet().m_label_calls;
    h.wallet().m_label_latch = &h.latch;
    coins.setChangeEnabled(true);
    coins.setChangeText(Address(5));
    QVERIFY(qml_test::PumpUntil([&] { return h.wallet().m_label_calls == before + 1; }, qml_test::WAIT_BOUND));

    // Detached while the wallet is being asked. The answer is dropped, the coin
    // and the address are kept, and the option is changed meanwhile.
    coins.detach();
    h.latch.open = true;
    QVERIFY(SerialProbe(h.fe.callRunner()));
    QCOMPARE(coins.changeState(), State::Checking);
    h.models.options.toggleCoinControlFeatures();
    QVERIFY(coins.featuresEnabled());

    coins.attach(h.models.wallet_model, h.fe.callRunner());
    QVERIFY2(!coins.featuresEnabled(), "the option was not read again");
    QVERIFY2(WaitState(coins, State::Label), "the address was not looked up again");
    QCOMPARE(coins.changeLabelText(), QStringLiteral("Savings"));
    QVERIFY(coins.control().IsSelected(COIN_A));
    QCOMPARE(coins.control().dest_change, Address(5).toStdString());
    QVERIFY(!coins.forRequest().has_value());
    QVERIFY(coins.toggleFeatures());
    const std::optional<interfaces::WalletCoinControl> request = coins.forRequest();
    QVERIFY(request.has_value());
    QVERIFY(request->selected == std::set<COutPoint>{COIN_A});
}

void QmlCoinControlTests::frontEndDetachesIt()
{
    Harness h;
    CoinControlAdapter& coins = h.coins();
    QVERIFY(coins.toggleFeatures());
    coins.control().Select(COIN_A);
    h.fe.detachModels();
    // The wallet model goes next: nothing may reach it.
    QVERIFY2(!coins.toggleFeatures(), "the adapter still has the wallet model");
    QVERIFY(!coins.reset());
    h.models.options.toggleCoinControlFeatures();
    QVERIFY(coins.featuresEnabled());
    QVERIFY(coins.control().IsSelected(COIN_A));
}
