// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "settingsadaptertests.h"

#include "historyfakes.h"
#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"

#include <amount.h>
#include <interfaces/sidestake.h>
#include <interfaces/wallet.h>
#include <qt/bitcoinunits.h>
#include <qt/guiipcinfo.h>
#include <qt/guiipcworker.h>
#include <qt/guiutil.h>
#include <qt/optionsmodel.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/settingsadapter.h>
#include <qt/quick/shelladapter.h>
#include <qt/quick/sidestakelistmodel.h>
#include <qt/quick/transactionhistory.h>
#include <qt/quick/walletopgate.h>
#include <qt/sidestaketablemodel.h>
#include <qt/test/modelfakes.h>

#include <QAbstractItemModel>
#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QSettings>
#include <QSignalSpy>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>
#include <QUrl>
#include <QVariant>
#include <QVariantMap>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

//! The language list reads the translations in the bitcoin_locale resource,
//! which GuiMain registers before it builds a front end; this binary does not
//! run GuiMain. Outside any namespace: Q_INIT_RESOURCE declares the resource's
//! initialiser where it is used.
static void InitLocaleResources()
{
    Q_INIT_RESOURCE(bitcoin_locale);
}

namespace {

using namespace std::chrono_literals;

//! The root the front ends are built with; no case here constructs one.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

//! An address the sidestake fake accepts unchecked.
const QString ADDRESS = QStringLiteral("mfiy9sc2QEZZCK3WMUMZjNfrdRA6gXzRhr");
//! An address with no sidestake yet, for the adds.
const QString NEW_ADDRESS = QStringLiteral("n1VX1Fq7SP5dstmiDURAfrvfsTmWEvWwxg");

using Batches = std::vector<std::vector<std::pair<std::string, std::string>>>;

//! The recorded changeSettings batches as text, for a readable comparison.
QString Text(const Batches& batches)
{
    QStringList out;
    for (const auto& batch : batches) {
        QStringList pairs;
        for (const auto& [name, value] : batch) {
            pairs << QStringLiteral("(\"%1\",\"%2\")").arg(QString::fromStdString(name), QString::fromStdString(value));
        }
        out << QStringLiteral("[") + pairs.join(QLatin1Char(',')) + QStringLiteral("]");
    }
    return QStringLiteral("[") + out.join(QStringLiteral(", ")) + QStringLiteral("]");
}

//! Pumps until a seed newer than `before` has been delivered.
bool SeedAfter(SettingsAdapter& settings, int before)
{
    return qml_test::PumpUntil([&settings, before] { return settings.seedGeneration() > before; }, 2s);
}

//! Pumps until no save or sidestake edit waits for the wallet any more.
bool Ended(SettingsAdapter& settings)
{
    return qml_test::PumpUntil([&settings] { return !settings.saving(); }, 2s);
}

//! Save, to its end; whether everything was stored.
bool Save(SettingsAdapter& settings)
{
    return settings.apply() && Ended(settings) && settings.lastError().isEmpty();
}

//! A sidestake row as the node hands it over.
interfaces::SideStakeEntry Entry(const std::string& address, double allocation, bool mandatory)
{
    interfaces::SideStakeEntry entry;
    entry.address = address;
    entry.allocation_percent = allocation;
    entry.description = "row";
    entry.status = mandatory ? "Mandatory" : "Active";
    entry.is_mandatory = mandatory;
    return entry;
}

QString EfficiencyText()
{
    return QCoreApplication::translate("OptionsDialog", "The supplied target staking efficiency is invalid.");
}

QString MinSplitText()
{
    return QCoreApplication::translate("OptionsDialog", "The supplied minimum post stake-split UTXO size is invalid.");
}

QString ProxyInvalidText()
{
    return QCoreApplication::translate("OptionsDialog", "The supplied proxy address is invalid.");
}

QString NotSavedText()
{
    return QCoreApplication::translate("OptionsDialog", "A setting could not be saved.");
}

QString SettingsPassphraseText()
{
    return QCoreApplication::translate("OptionsDialog",
                                       "Changing UPnP, the proxy or side staking needs your wallet passphrase. "
                                       "These changes were not saved.");
}

QString SideStakePassphraseText()
{
    return QCoreApplication::translate("EditSideStakeDialog", "Changing side stakes needs your wallet passphrase. "
                                                              "The change was not saved.");
}

QString WalletBusyText()
{
    return QCoreApplication::translate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished.");
}

const QString PASSPHRASE = QStringLiteral("the right one");

//! Settings over a wallet whose lock state is scripted and a node that wants
//! the passphrase for UPnP, the proxy, side staking and every sidestake edit.
//! No dialog is loaded: a test answers the gate itself.
class WalletHarness
{
public:
    WalletHarness(bool crypted, bool locked, bool staking_only)
    {
        wallet.setPassphrase(PASSPHRASE.toStdString());
        wallet.setLockState(crypted, locked, staking_only);
        harness.node.m_needs_elevation = {"upnp", "proxy", "enablesidestaking"};
        harness.node.m_elevation_wallet = &wallet;
        harness.side_stakes.m_needs_elevation = true;
        harness.side_stakes.m_elevation_wallet = &wallet;
    }

    //! Attaches the models and waits for the first seed.
    bool attach()
    {
        fe.attachModels(harness.bundle());
        return SeedAfter(settings, 0);
    }
    //! Waits until the gate asks for the passphrase; the request's id, or 0.
    quint64 prompt()
    {
        if (!qml_test::PumpUntil([this] { return !prompts.isEmpty(); }, 2s)) return 0;
        return prompts.takeFirst().at(0).toULongLong();
    }
    //! Answers the next prompt with the right passphrase and waits for the end.
    bool answerNext()
    {
        const quint64 id = prompt();
        return id != 0 && gate.answerUnlock(id, PASSPHRASE) && Ended(settings);
    }
    bool gateFree()
    {
        return qml_test::PumpUntil([this] { return !gate.busy(); }, 2s);
    }
    //! Runs a seed behind every call already posted on the serial lane.
    bool drainSerial()
    {
        const int before = settings.seedGeneration();
        settings.reload();
        return SeedAfter(settings, before);
    }
    QString batches() const { return Text(harness.node.changeCalls()); }

    qml_test::ModelHarness harness{std::make_unique<qt_test::ScriptedWallet>()};
    qt_test::ScriptedWallet& wallet{static_cast<qt_test::ScriptedWallet&>(harness.wallet())};
    qt_test::FakeLatch read_latch;
    GuiIpcWorker worker{GuiIpcWorker::Role::Modal};
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe{ROOT_URL, qml_test::CountingCallbacks(disconnects)};
    SettingsAdapter& settings{fe.provider().settings()};
    SideStakeListModel& list{settings.sideStakeList()};
    WalletOpGate& gate{fe.provider().walletOps()};
    QSignalSpy prompts{&gate, &WalletOpGate::unlockRequested};
    qml_test::ScopeExit detach{[this] {
        read_latch.open = true;
        fe.detachModels();
    }};
};

} // namespace

void QmlSettingsAdapterTests::initTestCase()
{
    QCOMPARE(qml_test::g_live_harnesses, 0);
}

void QmlSettingsAdapterTests::discardCallsNothing()
{
    qml_test::ModelHarness harness;
    // With stake splitting off, a Save would put the efficiency back unsent.
    harness.node.setSetting("enablestakesplit", "1");
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SettingsAdapter& settings = fe.provider().settings();
    QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");

    const QString efficiency = settings.stakingEfficiency();
    const QString reserve = settings.reserveBalance();
    const bool upnp = settings.mapPortUpnp();
    const QString proxy_ip = settings.proxyIp();

    settings.setStakingEfficiency(QStringLiteral("80"));
    settings.setReserveBalance(QStringLiteral("5"));
    settings.setMapPortUpnp(!upnp);
    settings.setProxyIp(QStringLiteral("127.0.0.2"));
    // Staging alone sends nothing and opens no request.
    QCOMPARE(harness.node.changeCalls().size(), size_t{0});
    QVERIFY(!settings.saving());
    QVERIFY(settings.dirty());
    settings.discard();
    // At once, not only with the next read.
    QCOMPARE(settings.stakingEfficiency(), efficiency);
    QCOMPARE(settings.reserveBalance(), reserve);
    QCOMPARE(settings.mapPortUpnp(), upnp);
    QCOMPARE(settings.proxyIp(), proxy_ip);
    const int before = settings.seedGeneration();
    const bool applied = settings.apply();
    QCOMPARE(harness.node.changeCalls().size(), size_t{0});
    QVERIFY(applied);
    QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");

    QCOMPARE(harness.node.changeCalls().size(), size_t{0});
    QCOMPARE(settings.stakingEfficiency(), efficiency);
    QCOMPARE(settings.reserveBalance(), reserve);
    QCOMPARE(settings.mapPortUpnp(), upnp);
    QCOMPARE(settings.proxyIp(), proxy_ip);
    QVERIFY(!settings.dirty());
}

void QmlSettingsAdapterTests::applySubmitsOnlyTouchedInOrder()
{
    qml_test::ModelHarness harness;
    harness.node.setSetting("enablestakesplit", "1");
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SettingsAdapter& settings = fe.provider().settings();
    QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");

    QSignalSpy unit_spy(&harness.options, &OptionsModel::displayUnitChanged);
    QSignalSpy style_spy(&harness.options, &OptionsModel::walletStylesheetChanged);
    settings.setStakingEfficiency(QStringLiteral("80"));
    settings.setMinStakeSplitValue(QStringLiteral("900"));
    const int before = settings.seedGeneration();
    QVERIFY(settings.apply());
    QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");

    // Untouched rows are not submitted: neither GUI-side row signals.
    QCOMPARE(unit_spy.count(), 0);
    QCOMPARE(style_spy.count(), 0);
    QCOMPARE(Text(harness.node.changeCalls()),
             QStringLiteral("[[(\"stakingefficiency\",\"80\")], [(\"minstakesplitvalue\",\"900\")]]"));
    QVERIFY(!settings.dirty());
}

void QmlSettingsAdapterTests::efficiencyWholeNumberInRange()
{
    qml_test::ModelHarness harness;
    harness.node.setSetting("enablestakesplit", "1");
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SettingsAdapter& settings = fe.provider().settings();
    QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");

    for (const QString& refused : {QStringLiteral("74"), QStringLiteral("99"), QStringLiteral("80.5"),
                                   QStringLiteral("abc"), QString()}) {
        settings.setStakingEfficiency(refused);
        const bool applied = settings.apply();
        QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[]"));
        QVERIFY2(!applied, qPrintable(refused));
        QCOMPARE(settings.lastError(), EfficiencyText());
    }

    // Surrounding spaces and a leading zero are read as the whole number.
    settings.setStakingEfficiency(QStringLiteral(" 080 "));
    int before = settings.seedGeneration();
    QVERIFY(settings.apply());
    QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
    QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[[(\"stakingefficiency\",\"80\")]]"));
    QCOMPARE(settings.stakingEfficiency(), QStringLiteral("80"));
    QVERIFY(!settings.dirty());

    // The bounds are accepted.
    for (const QString& accepted : {QStringLiteral("75"), QStringLiteral("98")}) {
        settings.setStakingEfficiency(accepted);
        before = settings.seedGeneration();
        QVERIFY2(settings.apply(), qPrintable(accepted));
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
    }
    QCOMPARE(Text(harness.node.changeCalls()),
             QStringLiteral("[[(\"stakingefficiency\",\"80\")], [(\"stakingefficiency\",\"75\")], "
                            "[(\"stakingefficiency\",\"98\")]]"));
}

void QmlSettingsAdapterTests::hiddenSplitFieldsNotSubmitted()
{
    qml_test::ModelHarness harness;
    harness.node.setSetting("enablestakesplit", "0");
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SettingsAdapter& settings = fe.provider().settings();
    QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
    const QString seed = settings.stakingEfficiency();

    // With stake splitting off the field is hidden: an invalid value there
    // neither blocks the apply nor reaches the node.
    settings.setStakingEfficiency(QStringLiteral("74"));
    const int before = settings.seedGeneration();
    QVERIFY(settings.apply());
    QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
    QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[]"));
    QCOMPARE(settings.stakingEfficiency(), seed);
}

void QmlSettingsAdapterTests::proxyFieldsIgnoredWhileUnticked()
{
    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SettingsAdapter& settings = fe.provider().settings();
    QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
    QVERIFY(!settings.proxyUse());
    QCOMPARE(settings.proxyIp(), QStringLiteral("127.0.0.1"));
    QCOMPARE(settings.proxyPort(), 9050);

    // With the proxy off its fields are disabled: values staged there
    // neither block the apply nor reach the node, and go back to the seed.
    settings.setProxyPort(0);
    settings.setProxyIp(QStringLiteral("x"));
    const int before = settings.seedGeneration();
    QVERIFY(settings.apply());
    QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[]"));
    QCOMPARE(settings.proxyIp(), QStringLiteral("127.0.0.1"));
    QCOMPARE(settings.proxyPort(), 9050);
    QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
    QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[]"));
    QCOMPARE(settings.proxyIp(), QStringLiteral("127.0.0.1"));
    QCOMPARE(settings.proxyPort(), 9050);
    QVERIFY(!settings.dirty());

    // A refused apply still puts the disabled fields back to the seed.
    settings.setProxyIp(QStringLiteral("x"));
    settings.setReserveBalance(QStringLiteral("-5"));
    QSignalSpy changed(&settings, &SettingsAdapter::changed);
    QVERIFY(!settings.apply());
    QCOMPARE(settings.proxyIp(), QStringLiteral("127.0.0.1"));
    QVERIFY(changed.count() >= 1);
}

void QmlSettingsAdapterTests::proxyPortInRange()
{
    qml_test::ModelHarness harness;
    harness.options.setData(harness.options.index(OptionsModel::ProxyUse), true, Qt::EditRole);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SettingsAdapter& settings = fe.provider().settings();
    QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
    QVERIFY(settings.proxyUse());
    QCOMPARE(settings.proxyPort(), 9050);
    const auto stored = [&harness] { return QString::fromStdString(harness.node.getSettingStr("proxy", "")); };
    QCOMPARE(stored(), QStringLiteral("127.0.0.1:9050"));

    // The settings screen stages 0 for a text that is not a port.
    const auto batches = harness.node.changeCalls().size();
    for (const int refused : {0, -1, 65536}) {
        settings.setProxyPort(refused);
        const bool applied = settings.apply();
        QCOMPARE(harness.node.changeCalls().size(), batches);
        QVERIFY2(!applied, qPrintable(QString::number(refused)));
        QCOMPARE(settings.lastError(), ProxyInvalidText());
        QCOMPARE(stored(), QStringLiteral("127.0.0.1:9050"));
    }

    // The bounds are accepted.
    for (const int accepted : {1, 65535}) {
        const int before = settings.seedGeneration();
        settings.setProxyPort(accepted);
        QVERIFY2(settings.apply(), qPrintable(QString::number(accepted)));
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(settings.lastError(), QString());
        QCOMPARE(stored(), QStringLiteral("127.0.0.1:%1").arg(accepted));
    }
}

void QmlSettingsAdapterTests::keptProxyShownOff()
{
    const QString address = QStringLiteral("10.0.0.1:9050");

    // The GUI's settings file has a proxy the core was never given: it is
    // shown as off, with its address.
    {
        qml_test::ModelHarness harness;
        const QString use_key = GUIUtil::nodeSettingsKey("fUseProxy");
        QSettings().setValue(use_key, true);
        QSettings().setValue(GUIUtil::nodeSettingsKey("addrProxy"), address);
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
        QVERIFY(!settings.proxyUse());
        QCOMPARE(settings.proxyIp(), QStringLiteral("10.0.0.1"));
        QCOMPARE(settings.proxyPort(), 9050);

        // A Save of something else leaves it alone.
        settings.setMinimizeToTray(true);
        int before = settings.seedGeneration();
        QVERIFY(settings.apply());
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[]"));
        QVERIFY(QSettings().value(use_key).toBool());

        // Turned on, and the node refuses it: the kept setting stays.
        harness.node.m_needs_elevation = {"proxy"};
        settings.setProxyUse(true);
        before = settings.seedGeneration();
        QVERIFY(!Save(settings));
        const QString pushed = QStringLiteral("[(\"proxy\",\"%1\")]").arg(address);
        QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[%1]").arg(pushed));
        QVERIFY(QSettings().value(use_key).toBool());
        QCOMPARE(settings.lastError(), NotSavedText());
        QVERIFY(!settings.restartRequired());
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QVERIFY(!settings.proxyUse());

        // The node takes it: the kept address reaches the core, once.
        harness.node.m_needs_elevation.clear();
        settings.setProxyUse(true);
        before = settings.seedGeneration();
        QVERIFY(Save(settings));
        QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[%1, %1]").arg(pushed));
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QVERIFY(settings.proxyUse());
        QVERIFY(settings.restartRequired());
        QVERIFY(!settings.dirty());
    }

    // An IPv6 address keeps its brackets.
    {
        qml_test::ModelHarness harness;
        QSettings().setValue(GUIUtil::nodeSettingsKey("fUseProxy"), true);
        QSettings().setValue(GUIUtil::nodeSettingsKey("addrProxy"), QStringLiteral("[::1]:9051"));
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
        settings.setProxyUse(true);
        QVERIFY(Save(settings));
        QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[[(\"proxy\",\"[::1]:9051\")]]"));
    }

    // A kept address the core would refuse, corrected in the same Save: only
    // the corrected one is sent.
    {
        qml_test::ModelHarness harness;
        QSettings().setValue(GUIUtil::nodeSettingsKey("fUseProxy"), true);
        QSettings().setValue(GUIUtil::nodeSettingsKey("addrProxy"), QStringLiteral("invalid-proxy-address:9050"));
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
        // Refused first: no restart is asked for.
        harness.node.m_fail_changes = true;
        settings.setProxyUse(true);
        settings.setProxyIp(QStringLiteral("10.0.0.1"));
        const int before = settings.seedGeneration();
        QVERIFY(!Save(settings));
        QCOMPARE(settings.lastError(), NotSavedText());
        QVERIFY(!settings.restartRequired());
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(settings.proxyIp(), QStringLiteral("invalid-proxy-address"));
        harness.node.m_fail_changes = false;

        settings.setProxyUse(true);
        settings.setProxyIp(QStringLiteral("10.0.0.1"));
        QVERIFY(Save(settings));
        QCOMPARE(Text(harness.node.changeCalls()),
                 QStringLiteral("[[(\"proxy\",\"%1\")], [(\"proxy\",\"%1\")]]").arg(address));
        QVERIFY(settings.restartRequired());
    }

    // Ticked and unticked again, Save drops the kept setting. The node takes
    // that without the passphrase, since it has no proxy, and nothing it uses
    // changed.
    {
        qml_test::ModelHarness harness;
        const QString use_key = GUIUtil::nodeSettingsKey("fUseProxy");
        QSettings().setValue(use_key, true);
        QSettings().setValue(GUIUtil::nodeSettingsKey("addrProxy"), address);
        harness.node.m_needs_elevation = {"proxy"};
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
        QVERIFY(!settings.dirty());
        settings.setProxyUse(true);
        settings.setProxyUse(false);
        QVERIFY(settings.dirty());
        // A seed read meanwhile does not lose the choice.
        int before = settings.seedGeneration();
        settings.reload();
        QVERIFY2(SeedAfter(settings, before), "reload() posted no seed");
        QVERIFY(settings.dirty());
        before = settings.seedGeneration();
        QVERIFY(settings.apply());
        QVERIFY(!QSettings().value(use_key).toBool());
        QVERIFY(!settings.restartRequired());
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QVERIFY(!settings.proxyUse());
        QVERIFY(!settings.dirty());
    }

    // On a locked wallet, turning it on asks for the passphrase, and a cancel
    // leaves the kept setting; dropping it asks for nothing.
    {
        WalletHarness h(true, true, false);
        const QString use_key = GUIUtil::nodeSettingsKey("fUseProxy");
        QSettings().setValue(use_key, true);
        QSettings().setValue(GUIUtil::nodeSettingsKey("addrProxy"), address);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        h.settings.setProxyUse(true);
        QVERIFY(h.settings.apply());
        const quint64 id = h.prompt();
        QVERIFY2(id != 0, "turning a kept proxy on did not ask for the passphrase");
        QVERIFY(h.gate.cancelUnlock(id));
        QVERIFY(!h.settings.saving());
        QCOMPARE(h.settings.lastError(), SettingsPassphraseText());
        QCOMPARE(h.batches(), QStringLiteral("[]"));
        QVERIFY(QSettings().value(use_key).toBool());

        h.settings.setProxyUse(false);
        QVERIFY(h.settings.apply());
        QVERIFY(!h.settings.saving());
        QVERIFY(!QSettings().value(use_key).toBool());
        QVERIFY(h.drainSerial());
        QCOMPARE(h.prompts.count(), 0);
        QVERIFY(!h.settings.restartRequired());
    }

    // The core has the proxy: shown as on.
    {
        qml_test::ModelHarness harness;
        QSettings().setValue(GUIUtil::nodeSettingsKey("fUseProxy"), true);
        QSettings().setValue(GUIUtil::nodeSettingsKey("addrProxy"), address);
        harness.node.setSetting("proxy", address.toStdString());
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
        QVERIFY(settings.proxyUse());
        QCOMPARE(settings.proxyIp(), QStringLiteral("10.0.0.1"));
    }
}

void QmlSettingsAdapterTests::minSplitAtLeastFloor()
{
    qml_test::ModelHarness harness;
    harness.node.setSetting("enablestakesplit", "1");
    // Not the floor: OptionsModel::setData drops a value equal to the stored one.
    harness.node.setSetting("minstakesplitvalue", "1000");
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SettingsAdapter& settings = fe.provider().settings();
    QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
    QCOMPARE(settings.minStakeSplitValue(), QStringLiteral("1000"));

    settings.setMinStakeSplitValue(QStringLiteral("799"));
    bool applied = settings.apply();
    QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[]"));
    QVERIFY(!applied);
    QCOMPARE(settings.lastError(), MinSplitText());

    settings.setMinStakeSplitValue(QStringLiteral("800"));
    const int before = settings.seedGeneration();
    QVERIFY(settings.apply());
    QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
    QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[[(\"minstakesplitvalue\",\"800\")]]"));

    for (const QString& refused : {QStringLiteral("800.5"), QString::number(MAX_MONEY / COIN + 1)}) {
        settings.setMinStakeSplitValue(refused);
        applied = settings.apply();
        QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[[(\"minstakesplitvalue\",\"800\")]]"));
        QVERIFY2(!applied, qPrintable(refused));
        QCOMPARE(settings.lastError(), MinSplitText());
    }
}

void QmlSettingsAdapterTests::failedRowDoesNotStopApply()
{
    qml_test::ModelHarness harness;
    harness.node.setSetting("enablestakesplit", "1");
    harness.node.m_fail_changes = true;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SettingsAdapter& settings = fe.provider().settings();
    QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
    const bool upnp = settings.mapPortUpnp();
    const QString efficiency = settings.stakingEfficiency();

    settings.setMapPortUpnp(!upnp);
    settings.setStakingEfficiency(QStringLiteral("80"));
    const int before = settings.seedGeneration();
    const bool applied = Save(settings);
    // Both rows were submitted, although the first was refused.
    QCOMPARE(Text(harness.node.changeCalls()),
             QStringLiteral("[[(\"upnp\",\"%1\")], [(\"stakingefficiency\",\"80\")]]")
                 .arg(upnp ? QStringLiteral("0") : QStringLiteral("1")));
    QVERIFY(!applied);
    QCOMPARE(settings.lastError(), NotSavedText());
    QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
    // Nothing stays touched: the values are the ones read back.
    QVERIFY(!settings.dirty());
    QCOMPARE(settings.mapPortUpnp(), upnp);
    QCOMPARE(settings.stakingEfficiency(), efficiency);
}

void QmlSettingsAdapterTests::savedValueSetBackAtOnce()
{
    qml_test::Watchdog watchdog("QmlSettingsAdapterTests::savedValueSetBackAtOnce");
    // Set back after a Save, before the settings are read again: a change of
    // its own, which that read does not drop.
    {
        qml_test::ModelHarness harness;
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
        const bool staking = settings.enableStaking();
        const QString reserve = settings.reserveBalance();
        settings.setEnableStaking(!staking);
        settings.setReserveBalance(QStringLiteral("5"));
        int before = settings.seedGeneration();
        QVERIFY(settings.apply());
        QCOMPARE(harness.node.changeCalls().size(), size_t{2});

        // Nothing is delivered between these calls, so the seed has not come.
        settings.setEnableStaking(staking);
        QVERIFY(settings.dirty());
        settings.setEnableStaking(!staking);
        QVERIFY(!settings.dirty());
        settings.setReserveBalance(reserve);
        QVERIFY(settings.dirty());
        settings.setEnableStaking(staking);
        QCOMPARE(settings.seedGeneration(), before);
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(settings.enableStaking(), staking);
        QCOMPARE(settings.reserveBalance(), reserve);
        QVERIFY(settings.dirty());

        before = settings.seedGeneration();
        QVERIFY(settings.apply());
        QCOMPARE(harness.node.changeCalls().size(), size_t{4});
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(settings.enableStaking(), staking);
        QCOMPARE(settings.reserveBalance(), reserve);
        QVERIFY(!settings.dirty());
    }
    if (QTest::currentTestFailed()) return;

    // A kept proxy turned on, then off again: the core has it by then, so
    // that asks for the passphrase too.
    {
        qml_test::Latch latch;
        WalletHarness h(true, true, false);
        qml_test::ScopeExit unlatch([&latch] { latch.open = true; });
        const QString use_key = GUIUtil::nodeSettingsKey("fUseProxy");
        QSettings().setValue(use_key, true);
        QSettings().setValue(GUIUtil::nodeSettingsKey("addrProxy"), QStringLiteral("10.0.0.1:9050"));
        QVERIFY2(h.attach(), "the first seed was not delivered");
        h.settings.setProxyUse(true);
        QVERIFY(h.settings.apply());
        const quint64 id = h.prompt();
        QVERIFY(id != 0);
        // Holds the seed that the Save posts.
        const int before = h.settings.seedGeneration();
        QVERIFY(h.fe.callRunner().postSerial([&latch] { latch.wait(); }, {}));
        QVERIFY(h.gate.answerUnlock(id, PASSPHRASE));
        QVERIFY(Ended(h.settings));
        QCOMPARE(h.settings.lastError(), QString());
        QCOMPARE(h.harness.node.changeCalls().size(), size_t{1});

        h.settings.setProxyUse(false);
        QVERIFY(h.settings.dirty());
        QVERIFY(h.settings.apply());
        QVERIFY2(h.settings.saving(), "turning the proxy off did not ask for the passphrase");
        QCOMPARE(h.settings.seedGeneration(), before);
        latch.open = true;
        QVERIFY(h.answerNext());
        QCOMPARE(h.settings.lastError(), QString());
        QCOMPARE(h.harness.node.changeCalls().size(), size_t{2});
        QVERIFY(!QSettings().value(use_key).toBool());
    }
}

void QmlSettingsAdapterTests::lateRefusalTextIsTrue()
{
    qml_test::ModelHarness harness;
    QSettings().setValue(GUIUtil::nodeSettingsKey("fUseProxy"), true);
    QSettings().setValue(GUIUtil::nodeSettingsKey("addrProxy"), QStringLiteral("10.0.0.1:9050"));
    harness.node.setSetting("proxy", "10.0.0.1:9050");
    harness.node.m_fail_changes = true;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SettingsAdapter& settings = fe.provider().settings();
    QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");

    // The address is valid, so a refused write does not blame it.
    settings.setProxyPort(9051);
    QVERIFY(!Save(settings));
    const QString batches = QStringLiteral("[[(\"proxy\",\"10.0.0.1:9051\")]]");
    QCOMPARE(Text(harness.node.changeCalls()), batches);
    QCOMPARE(settings.lastError(), NotSavedText());

    // A stored address that is not valid is still named, and nothing is sent.
    // The seed that apply() posted may still be under way: one more is read.
    QSettings().setValue(GUIUtil::nodeSettingsKey("addrProxy"), QStringLiteral("invalid-proxy-address:9050"));
    settings.reload();
    QVERIFY(qml_test::PumpUntil(
        [&] { return settings.proxyIp() == QStringLiteral("invalid-proxy-address"); }, 2s));
    settings.setProxyPort(9052);
    QVERIFY(!settings.apply());
    QCOMPARE(Text(harness.node.changeCalls()), batches);
    QCOMPARE(settings.lastError(),
             QCoreApplication::translate("OptionsDialog", "The supplied proxy address is invalid."));
}

void QmlSettingsAdapterTests::overHundredSidestakeRefused()
{
    qml_test::ModelHarness harness;
    harness.side_stakes.m_edit_result.status = interfaces::SideStakeEditStatus::INVALID_ALLOCATION;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SideStakeListModel& list = fe.provider().settings().sideStakeList();
    const int rows = list.rowCount();

    const bool added = list.add(ADDRESS, QStringLiteral("60"), QString());
    QVERIFY(!added);
    QCOMPARE(list.lastError(),
             QCoreApplication::translate("EditSideStakeDialog",
                                         "The entered allocation is not valid. Check to make sure that the "
                                         "allocation is greater than zero and when added to the other allocations "
                                         "totals less than 100."));
    QCOMPARE(list.rowCount(), rows);
}

void QmlSettingsAdapterTests::addRefusalTexts()
{
    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SideStakeListModel& list = fe.provider().settings().sideStakeList();

    // The two refusals of an add that no other case causes.
    harness.side_stakes.m_edit_result.status = interfaces::SideStakeEditStatus::DUPLICATE_ADDRESS;
    QVERIFY(!list.add(ADDRESS, QStringLiteral("5"), QString()));
    QCOMPARE(list.lastError(),
             QCoreApplication::translate("EditSideStakeDialog",
                                         "The entered address \"%1\" already has a local sidestake entry.")
                 .arg(ADDRESS));
    harness.side_stakes.m_edit_result.status = interfaces::SideStakeEditStatus::INVALID_DESCRIPTION;
    QVERIFY(!list.add(ADDRESS, QStringLiteral("5"), QStringLiteral("<x>")));
    QCOMPARE(list.lastError(),
             QCoreApplication::translate("EditSideStakeDialog",
                                         "The entered description is not valid. Check to make sure that the "
                                         "description only contains letters, numbers, spaces, periods, or "
                                         "underscores."));
}

void QmlSettingsAdapterTests::sideStakePassphraseRefusal()
{
    WalletHarness h(true, true, false);
    qml_test::RecordingSideStakeManager& node = h.harness.side_stakes;
    node.m_snapshot.entries = {Entry(ADDRESS.toStdString(), 10.0, false)};
    QVERIFY2(h.attach(), "the first seed was not delivered");
    QCOMPARE(h.list.rowCount(), 1);
    const auto cancel_next = [&h] {
        // Nothing is told before the prompt has been answered.
        if (!h.settings.saving() || !h.list.lastError().isEmpty()) return false;
        const quint64 id = h.prompt();
        return id != 0 && h.gate.cancelUnlock(id) && !h.settings.saving();
    };

    // One call each: the node refused it, and after a cancel nothing was sent
    // again.
    int calls = node.m_edit_calls;
    QVERIFY(!h.list.add(NEW_ADDRESS, QStringLiteral("5"), QString()));
    QVERIFY(cancel_next());
    QCOMPARE(h.list.lastError(), SideStakePassphraseText());
    QCOMPARE(node.m_edit_calls, calls + 1);

    // A refused allocation stops the edit before the description.
    const int allocations = node.m_set_allocation_calls;
    const int descriptions = node.m_set_description_calls;
    QVERIFY(!h.list.edit(0, QStringLiteral("5"), QStringLiteral("x")));
    QVERIFY(cancel_next());
    QCOMPARE(h.list.lastError(), SideStakePassphraseText());
    QCOMPARE(node.m_set_allocation_calls, allocations + 1);
    QCOMPARE(node.m_set_description_calls, descriptions);

    // A delete refused for this reason is told as well, also when a refresh
    // during the prompt has reset the table's status.
    calls = node.m_edit_calls;
    QVERIFY(!h.list.remove(0));
    h.list.refresh();
    QVERIFY(cancel_next());
    QCOMPARE(h.list.lastError(), SideStakePassphraseText());
    QCOMPARE(node.m_edit_calls, calls + 1);

    // With the passphrase each is repeated once, in full, and stored.
    QSignalSpy added(&h.list, &SideStakeListModel::added);
    calls = node.m_edit_calls;
    QVERIFY(!h.list.add(NEW_ADDRESS, QStringLiteral("5"), QString()));
    QCOMPARE(added.count(), 0);
    QVERIFY(h.answerNext());
    QCOMPARE(h.list.lastError(), QString());
    QCOMPARE(added.count(), 1);
    QCOMPARE(node.m_edit_calls, calls + 2);
    // The add's capability ends on the serial lane, and until then the node
    // takes an edit without a prompt.
    QVERIFY(h.drainSerial());
    QVERIFY(!h.list.edit(0, QStringLiteral("5"), QStringLiteral("x")));
    QVERIFY(h.answerNext());
    QCOMPARE(h.list.lastError(), QString());
    QCOMPARE(node.m_set_allocation_calls, allocations + 3);
    QCOMPARE(node.m_set_description_calls, descriptions + 1);

    // Refused again although the passphrase was given: told, and not asked a
    // second time.
    node.m_elevation_wallet = nullptr;
    node.m_elevated = false;
    QVERIFY(!h.list.remove(0));
    QVERIFY(h.answerNext());
    QCOMPARE(h.list.lastError(), SideStakePassphraseText());
    QVERIFY(h.drainSerial());
    QCOMPARE(h.prompts.count(), 0);
    QVERIFY(!h.gate.busy());
}

void QmlSettingsAdapterTests::lockedWalletAsksBeforeSaving()
{
    struct Row {
        const char* name;
        void (*stage)(SettingsAdapter& settings);
    };
    const std::vector<Row> rows{
#ifdef USE_UPNP
        {"upnp", [](SettingsAdapter& settings) { settings.setMapPortUpnp(!settings.mapPortUpnp()); }},
#endif
        {"proxy", [](SettingsAdapter& settings) { settings.setProxyUse(true); }},
        {"enablesidestaking", [](SettingsAdapter& settings) { settings.setEnableSideStaking(true); }},
    };
    for (const Row& row : rows) {
        for (const bool staking_only : {false, true}) {
            WalletHarness h(true, !staking_only, staking_only);
            QVERIFY2(h.attach(), row.name);
            // A setting that needs no passphrase waits with the one that does.
            row.stage(h.settings);
            h.settings.setContractChangeToInput(true);
            const int before = h.settings.seedGeneration();
            QVERIFY2(h.settings.apply(), row.name);
            QVERIFY2(h.settings.saving(), row.name);
            quint64 id = h.prompt();
            QVERIFY2(id != 0, row.name);
            QCOMPARE(h.batches(), QStringLiteral("[]"));

            QVERIFY(h.gate.cancelUnlock(id));
            QVERIFY(!h.settings.saving());
            QCOMPARE(h.batches(), QStringLiteral("[]"));
            QCOMPARE(h.settings.lastError(), SettingsPassphraseText());
            QVERIFY(h.settings.dirty());
            QCOMPARE(h.settings.seedGeneration(), before);

            QVERIFY(h.settings.apply());
            QCOMPARE(h.settings.lastError(), QString());
            QVERIFY2(h.answerNext(), row.name);
            QCOMPARE(h.settings.lastError(), QString());
            const Batches batches = h.harness.node.changeCalls();
            QCOMPARE(batches.size(), size_t{2});
            QCOMPARE(QString::fromStdString(batches[0].at(0).first), QString::fromLatin1(row.name));
            QCOMPARE(QString::fromStdString(batches[1].at(0).first), QStringLiteral("contractchangetoinputaddress"));
            QVERIFY(h.drainSerial());
            QVERIFY(!h.settings.dirty());
            QCOMPARE(h.wallet.beginCalls(), 1);
            QCOMPARE(h.wallet.endCalls(), 1);
            QCOMPARE(h.wallet.lockState().locked, !staking_only);
        }
    }
}

void QmlSettingsAdapterTests::unlockedWalletSavesElevated()
{
    for (const bool crypted : {false, true}) {
        WalletHarness h(crypted, false, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        h.settings.setProxyUse(true);
        h.settings.setEnableSideStaking(true);
        h.settings.setContractChangeToInput(true);
        QVERIFY(Save(h.settings));
        QCOMPARE(h.harness.node.changeCalls().size(), size_t{3});
        QVERIFY(h.drainSerial());
        QVERIFY(!h.settings.dirty());
        QCOMPARE(h.prompts.count(), 0);
        QCOMPARE(h.wallet.beginCalls(), 0);
        QVERIFY(!h.gate.busy());
    }
}

void QmlSettingsAdapterTests::savePrompt()
{
    qml_test::Watchdog watchdog("QmlSettingsAdapterTests::savePrompt");
    const QString stored = QStringLiteral("[[(\"enablesidestaking\",\"1\")]]");

    // A wrong passphrase, then the right one: stored once.
    {
        WalletHarness h(true, true, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        QSignalSpy failed(&h.gate, &WalletOpGate::unlockFailed);
        h.settings.setEnableSideStaking(true);
        QVERIFY(h.settings.apply());
        const quint64 id = h.prompt();
        QVERIFY(h.gate.answerUnlock(id, QStringLiteral("wrong")));
        QVERIFY(qml_test::PumpUntil([&] { return failed.count() == 1; }, 2s));
        QVERIFY(h.settings.saving());
        QCOMPARE(h.batches(), QStringLiteral("[]"));
        QVERIFY(h.gate.answerUnlock(id, PASSPHRASE));
        QVERIFY(Ended(h.settings));
        QCOMPARE(h.settings.lastError(), QString());
        QCOMPARE(h.batches(), stored);
    }
    if (QTest::currentTestFailed()) return;

    // Another wallet operation holds the gate: a text that is also true of an
    // unencrypted wallet, and the Save can be repeated.
    for (const bool crypted : {false, true}) {
        WalletHarness h(crypted, crypted, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        bool held = false;
        const quint64 other = h.gate.begin(
            CapabilityKind::Send, [&held](quint64) { held = true; }, [](quint64, WalletOpGate::Result) {});
        QVERIFY(other != 0);
        if (crypted) {
            QCOMPARE(h.prompt(), other);
        } else {
            QVERIFY(qml_test::PumpUntil([&] { return held; }, 2s));
        }
        h.settings.setEnableSideStaking(true);
        QVERIFY(!h.settings.apply());
        QVERIFY(!h.settings.saving());
        QCOMPARE(h.settings.lastError(), WalletBusyText());
        QCOMPARE(h.batches(), QStringLiteral("[]"));
        QVERIFY(h.settings.dirty());
        if (crypted) {
            QVERIFY(!h.list.add(NEW_ADDRESS, QStringLiteral("5"), QString()));
            QVERIFY(!h.settings.saving());
            QCOMPARE(h.list.lastError(), WalletBusyText());
            QVERIFY(h.gate.cancelUnlock(other));
        } else {
            h.gate.end(other);
        }
        QVERIFY(h.settings.apply());
        QVERIFY(crypted ? h.answerNext() : Ended(h.settings));
        QCOMPARE(h.settings.lastError(), QString());
        QCOMPARE(h.batches(), stored);
    }
    if (QTest::currentTestFailed()) return;

    // Detached while the prompt waits.
    {
        WalletHarness h(true, true, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        h.settings.setEnableSideStaking(true);
        QVERIFY(h.settings.apply());
        QVERIFY(h.prompt() != 0);
        h.fe.detachModels();
        QVERIFY(!h.settings.saving());
        QCOMPARE(h.batches(), QStringLiteral("[]"));
    }
    if (QTest::currentTestFailed()) return;

    // Discarded while the prompt waits.
    {
        WalletHarness h(true, true, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        h.settings.setEnableSideStaking(true);
        QVERIFY(h.settings.apply());
        const quint64 id = h.prompt();
        QVERIFY(id != 0);
        QSignalSpy finished(&h.gate, &WalletOpGate::finished);
        h.settings.discard();
        QVERIFY(!h.settings.saving());
        QCOMPARE(finished.count(), 1);
        QCOMPARE(finished.at(0).at(0).toULongLong(), id);
        QVERIFY(!h.gate.busy());
        QCOMPARE(h.batches(), QStringLiteral("[]"));
        QCOMPARE(h.settings.lastError(), QString());
        QVERIFY(!h.settings.dirty());

        h.settings.setEnableSideStaking(true);
        QVERIFY(h.settings.apply());
        QVERIFY(h.answerNext());
        QCOMPARE(h.batches(), stored);
    }
    if (QTest::currentTestFailed()) return;

    // Discarded while the gate reads the lock state, when it cannot cancel:
    // a prompt that then opens is closed, and an unencrypted wallet's grant
    // changes nothing.
    for (const bool crypted : {false, true}) {
        bool open_when_asked = false;
        WalletHarness h(crypted, crypted, false);
        // Qt calls QML's handlers first. This one is called after the adapter's,
        // and must find the request still open.
        QObject::connect(&h.gate, &WalletOpGate::unlockRequested, &h.gate,
                         [&] { open_when_asked = h.gate.busy(); });
        QVERIFY2(h.attach(), "the first seed was not delivered");
        // The wallet summary's own read is over before the latch is set.
        QVERIFY(h.drainSerial());
        h.wallet.m_read_latch = &h.read_latch;
        const int reads = h.wallet.lockStateCalls();
        h.settings.setEnableSideStaking(true);
        QVERIFY(h.settings.apply());
        QVERIFY(qml_test::PumpUntil([&] { return h.wallet.lockStateCalls() > reads; }, 2s));
        h.settings.discard();
        QVERIFY(!h.settings.saving());
        QVERIFY(h.gate.busy());
        h.read_latch.open = true;
        QVERIFY2(h.gateFree(), "the abandoned request still holds the gate");
        QCOMPARE(h.prompts.count(), crypted ? 1 : 0);
        QCOMPARE(open_when_asked, crypted);
        h.prompts.clear();
        QCOMPARE(h.batches(), QStringLiteral("[]"));
        QCOMPARE(h.settings.lastError(), QString());

        h.settings.setEnableSideStaking(true);
        QVERIFY(h.settings.apply());
        QVERIFY(crypted ? h.answerNext() : Ended(h.settings));
        QCOMPARE(h.batches(), stored);
    }
    if (QTest::currentTestFailed()) return;

    // Discarded during a sidestake's prompt.
    {
        WalletHarness h(true, true, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        const int calls = h.harness.side_stakes.m_edit_calls;
        QVERIFY(!h.list.add(NEW_ADDRESS, QStringLiteral("5"), QString()));
        const quint64 id = h.prompt();
        QVERIFY(id != 0);
        h.settings.discard();
        QVERIFY(!h.settings.saving());
        QVERIFY(!h.gate.busy());
        QVERIFY(!h.gate.answerUnlock(id, PASSPHRASE));
        QVERIFY(h.drainSerial());
        QCOMPARE(h.harness.side_stakes.m_edit_calls, calls + 1);
    }
    if (QTest::currentTestFailed()) return;

    // While one request is open, nothing else is sent.
    {
        WalletHarness h(true, true, false);
        h.harness.side_stakes.m_snapshot.entries = {Entry(ADDRESS.toStdString(), 10.0, false)};
        QVERIFY2(h.attach(), "the first seed was not delivered");
        const int calls = h.harness.side_stakes.m_edit_calls;
        QVERIFY(!h.list.add(NEW_ADDRESS, QStringLiteral("5"), QString()));
        QVERIFY(h.settings.saving());
        QVERIFY(!h.list.add(NEW_ADDRESS, QStringLiteral("5"), QString()));
        QVERIFY(!h.list.edit(0, QStringLiteral("5"), QString()));
        QVERIFY(!h.list.remove(0));
        h.settings.setContractChangeToInput(true);
        QVERIFY(!h.settings.apply());
        QCOMPARE(h.harness.side_stakes.m_edit_calls, calls + 1);
        QCOMPARE(h.batches(), QStringLiteral("[]"));
        QVERIFY(h.answerNext());
        QCOMPARE(h.list.lastError(), QString());
        QCOMPARE(h.harness.side_stakes.m_edit_calls, calls + 2);
    }
    if (QTest::currentTestFailed()) return;

    // The rows move during the prompt, and a mandatory row with the same
    // address comes first: the local row that was chosen is deleted.
    {
        WalletHarness h(true, true, false);
        qml_test::RecordingSideStakeManager& node = h.harness.side_stakes;
        node.m_snapshot.entries = {Entry("other", 5.0, false), Entry(ADDRESS.toStdString(), 10.0, false)};
        QVERIFY2(h.attach(), "the first seed was not delivered");
        const int calls = node.m_edit_calls;
        QVERIFY(!h.list.remove(1));
        const quint64 id = h.prompt();
        QVERIFY(id != 0);
        node.m_snapshot.entries = {Entry(ADDRESS.toStdString(), 5.0, true), Entry("other", 5.0, false),
                                   Entry(ADDRESS.toStdString(), 10.0, false)};
        h.list.refresh();
        node.m_last_deleted_address.clear();
        QVERIFY(h.gate.answerUnlock(id, PASSPHRASE));
        QVERIFY(Ended(h.settings));
        QCOMPARE(QString::fromStdString(node.m_last_deleted_address), ADDRESS);
        QCOMPARE(node.m_edit_calls, calls + 2);
        QCOMPARE(h.list.lastError(), QString());
    }
    if (QTest::currentTestFailed()) return;

    // The row is gone after the prompt: told for an edit and for a delete,
    // since the list also leaves out stored rows while side staking is off.
    for (const bool deletes : {false, true}) {
        WalletHarness h(true, true, false);
        qml_test::RecordingSideStakeManager& node = h.harness.side_stakes;
        node.m_snapshot.entries = {Entry(ADDRESS.toStdString(), 10.0, false)};
        QVERIFY2(h.attach(), "the first seed was not delivered");
        const int calls = node.m_edit_calls;
        QVERIFY(!(deletes ? h.list.remove(0) : h.list.edit(0, QStringLiteral("5"), QStringLiteral("x"))));
        const quint64 id = h.prompt();
        QVERIFY(id != 0);
        node.m_snapshot.entries.clear();
        h.list.refresh();
        QVERIFY(h.gate.answerUnlock(id, PASSPHRASE));
        QVERIFY(Ended(h.settings));
        QCOMPARE(h.list.lastError(), NotSavedText());
        QCOMPARE(node.m_edit_calls, calls + 1);
    }
}

void QmlSettingsAdapterTests::throwingWriteEndsCapability()
{
    qml_test::Watchdog watchdog("QmlSettingsAdapterTests::throwingWriteEndsCapability");
    // A granted write that throws: the capability ends, and then the exception
    // reaches the runner's fail(), which ends the GUI, and never Qt's event
    // delivery. No result is shown, and `saving` still refuses every change.
    for (const bool side_stake : {false, true}) {
        QVERIFY2(qml_test::g_failed.empty(), "an earlier test left a failure");
        QVERIFY2(qml_test::g_rethrown.empty(), "an earlier test left a rethrown exception");
        qml_test::ScopeExit clear([] {
            qml_test::g_failed.clear();
            qml_test::g_rethrown.clear();
        });
        qt_test::FakeLatch end_latch;
        WalletHarness h(true, true, false);
        qml_test::ScopeExit unlatch([&end_latch] { end_latch.open = true; });
        h.harness.side_stakes.m_snapshot.entries = {Entry(ADDRESS.toStdString(), 10.0, false)};
        QVERIFY2(h.attach(), "the first seed was not delivered");
        if (side_stake) {
            QVERIFY(!h.list.edit(0, QStringLiteral("5"), QStringLiteral("x")));
        } else {
            h.settings.setEnableSideStaking(true);
            QVERIFY(h.settings.apply());
        }
        const quint64 id = h.prompt();
        QVERIFY(id != 0);
        const std::function<void()> fail = [] { throw std::runtime_error("the write failed"); };
        h.harness.node.m_before_change = fail;
        h.harness.side_stakes.m_after_set_allocation = fail;
        h.wallet.m_end_latch = &end_latch;
        QVERIFY(h.gate.answerUnlock(id, PASSPHRASE));
        const bool ending = qml_test::PumpUntil([&h] { return h.wallet.endCalls() == 1; }, 2s);
        QVERIFY2(qml_test::g_rethrown.empty(), "the exception was thrown through Qt's event delivery");
        QVERIFY2(ending, "the capability was not ended");
        // Held there on the serial lane: a failure posted before the end would
        // have come by now.
        QVERIFY2(!qml_test::PumpUntil([] { return !qml_test::g_failed.empty(); }, 200ms),
                 "the failure was reported before the capability ended");
        end_latch.open = true;
        QVERIFY2(qml_test::PumpUntil([] { return !qml_test::g_failed.empty(); }, 2s),
                 "the exception did not reach fail()");
        h.harness.node.m_before_change = nullptr;
        h.harness.side_stakes.m_after_set_allocation = nullptr;
        // Whatever the throw posted has run.
        QVERIFY(h.drainSerial());

        QCOMPARE(qml_test::g_failed.size(), size_t{1});
        QCOMPARE(QString::fromStdString(qml_test::g_failed.front().first), QStringLiteral("the write failed"));
        QVERIFY(h.settings.saving());
        QVERIFY(!h.gate.busy());
        QCOMPARE(h.settings.lastError(), QString());
        QCOMPARE(h.list.lastError(), QString());
        QCOMPARE(h.wallet.beginCalls(), 1);
        QCOMPARE(h.wallet.endCalls(), 1);
        QVERIFY(!h.wallet.capability().has_value());

        // The gate is free, but the page starts nothing.
        const int edits = h.harness.side_stakes.m_edit_calls;
        QVERIFY(!h.settings.apply());
        QVERIFY(!h.list.add(NEW_ADDRESS, QStringLiteral("5"), QString()));
        QVERIFY(!h.list.edit(0, QStringLiteral("5"), QStringLiteral("x")));
        QVERIFY(!h.list.remove(0));
        QVERIFY(!h.gate.busy());
        QCOMPARE(h.harness.side_stakes.m_edit_calls, edits);
        QCOMPARE(h.batches(), QStringLiteral("[]"));

        // After Discard a change asks for the passphrase again.
        h.settings.discard();
        QVERIFY(!h.settings.saving());
        QVERIFY(!h.list.add(NEW_ADDRESS, QStringLiteral("5"), QString()));
        QVERIFY2(h.prompt() != 0, "the edit did not ask again");

        // Detach has no capability left to end.
        h.fe.detachModels();
        QCOMPARE(h.wallet.endCalls(), 1);
        QVERIFY(!h.wallet.capability().has_value());
        QVERIFY(!h.gate.busy());
        QVERIFY(!h.settings.saving());
        QCOMPARE(h.batches(), QStringLiteral("[]"));
        QCOMPARE(qml_test::g_failed.size(), size_t{1});
        QVERIFY(qml_test::g_rethrown.empty());
    }
}

void QmlSettingsAdapterTests::throwingCallWithoutPromptReported()
{
    qml_test::Watchdog watchdog("QmlSettingsAdapterTests::throwingCallWithoutPromptReported");
    // A call that throws with no passphrase asked for: it does not throw into
    // QML or Qt, and leaves the page as a granted write that throws does.
    enum class Call { Save, Compare, SeedRead, Edit, Refresh };
    for (const Call call : {Call::Save, Call::Compare, Call::SeedRead, Call::Edit, Call::Refresh}) {
        QVERIFY2(qml_test::g_failed.empty(), "an earlier test left a failure");
        QVERIFY2(qml_test::g_rethrown.empty(), "an earlier test left a rethrown exception");
        qml_test::ScopeExit clear([] {
            qml_test::g_failed.clear();
            qml_test::g_rethrown.clear();
        });
        WalletHarness h(true, true, false);
        h.harness.side_stakes.m_needs_elevation = false;
        h.harness.side_stakes.m_snapshot.entries = {Entry(ADDRESS.toStdString(), 10.0, false)};
        QVERIFY2(h.attach(), "the first seed was not delivered");
        SettingsAdapter& settings = h.settings;
        // Without UPnP a seed reads nothing from the node on this thread.
        if (call == Call::SeedRead && !settings.upnpAvailable()) continue;

        const std::function<void()> fail = [] { throw std::runtime_error("the call failed"); };
        const std::function<void()> fail_on_gui = [fail] {
            if (QThread::currentThread() == QCoreApplication::instance()->thread()) fail();
        };
        // Answered here if the call throws, so that the test fails rather than
        // the program.
        bool thrown = false;
        const auto attempt = [&thrown](const std::function<bool()>& fn) {
            try {
                return fn();
            } catch (const std::exception&) {
                thrown = true;
                return false;
            }
        };
        const QString language = QStringLiteral("de");
        const bool staking = settings.enableStaking();
        bool result = false;
        switch (call) {
        case Call::Save:
            // The language is stored before the row that throws.
            h.harness.node.m_before_change = fail;
            QVERIFY(settings.language() != language);
            settings.setLanguage(language);
            settings.setEnableStaking(!staking);
            result = attempt([&] { return settings.apply(); });
            break;
        case Call::Compare:
            h.harness.node.m_before_setting_bool = fail_on_gui;
            settings.setEnableSideStaking(!settings.enableSideStaking());
            result = attempt([&] { return settings.apply(); });
            break;
        case Call::SeedRead:
            h.harness.node.m_before_setting_bool = fail_on_gui;
            settings.reload();
            break;
        case Call::Edit:
            h.harness.side_stakes.m_after_set_allocation = fail;
            result = attempt([&] { return h.list.edit(0, QStringLiteral("5"), QStringLiteral("x")); });
            break;
        case Call::Refresh:
            h.harness.side_stakes.m_before_entries = fail;
            attempt([&] {
                h.list.refresh();
                return false;
            });
            break;
        }
        QVERIFY2(!thrown, "the exception went to the caller");
        QVERIFY(!result);
        const bool failed = qml_test::PumpUntil([] { return !qml_test::g_failed.empty(); }, 2s);
        QVERIFY2(qml_test::g_rethrown.empty(), "the exception was thrown through Qt's event delivery");
        QVERIFY2(failed, "the exception did not reach fail()");
        h.harness.node.m_before_change = nullptr;
        h.harness.node.m_before_setting_bool = nullptr;
        h.harness.side_stakes.m_after_set_allocation = nullptr;
        h.harness.side_stakes.m_before_entries = nullptr;
        QCOMPARE(qml_test::g_failed.size(), size_t{1});
        QCOMPARE(QString::fromStdString(qml_test::g_failed.front().first), QStringLiteral("the call failed"));

        // Nothing is shown as saved but the language, which was, and the page
        // starts nothing.
        QVERIFY(settings.saving());
        QCOMPARE(settings.lastError(), QString());
        QCOMPARE(h.list.lastError(), QString());
        QCOMPARE(settings.restartRequired(), call == Call::Save);
        QVERIFY(!h.gate.busy());
        QCOMPARE(h.prompts.count(), 0);
        const int edits = h.harness.side_stakes.m_edit_calls;
        QVERIFY(!settings.apply());
        QVERIFY(!h.list.add(NEW_ADDRESS, QStringLiteral("5"), QString()));
        QVERIFY(!h.list.remove(0));
        QCOMPARE(h.harness.side_stakes.m_edit_calls, edits);
        QCOMPARE(h.batches(), QStringLiteral("[]"));

        // Discard frees the page.
        settings.discard();
        QVERIFY(!settings.saving());
        QVERIFY(!settings.dirty());
        QCOMPARE(settings.language() == language, call == Call::Save);
        QCOMPARE(settings.enableStaking(), staking);
        settings.setEnableStaking(!staking);
        QVERIFY(settings.apply());
        QCOMPARE(h.harness.node.changeCalls().size(), size_t{1});
        QCOMPARE(qml_test::g_failed.size(), size_t{1});
        QVERIFY(qml_test::g_rethrown.empty());
    }
    if (QTest::currentTestFailed()) return;

    // A call that throws while a Save waits for the passphrase: the Save
    // writes nothing after it, and Discard still gives the prompt up.
    for (const bool answered : {false, true}) {
        qml_test::ScopeExit clear([] { qml_test::g_failed.clear(); });
        WalletHarness h(true, true, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        h.settings.setEnableSideStaking(!h.settings.enableSideStaking());
        QVERIFY(h.settings.apply());
        const quint64 id = h.prompt();
        QVERIFY(id != 0);
        h.harness.side_stakes.m_before_entries = [] { throw std::runtime_error("the call failed"); };
        h.list.refresh();
        h.harness.side_stakes.m_before_entries = nullptr;
        QVERIFY(qml_test::PumpUntil([] { return !qml_test::g_failed.empty(); }, 2s));
        QVERIFY(h.gate.busy());
        if (answered) {
            QVERIFY(h.gate.answerUnlock(id, PASSPHRASE));
            QVERIFY(h.gateFree());
            QVERIFY(h.settings.saving());
        }
        h.settings.discard();
        QVERIFY(!h.settings.saving());
        QVERIFY2(h.gateFree(), "Discard left the prompt open");
        QCOMPARE(h.batches(), QStringLiteral("[]"));
    }
    if (QTest::currentTestFailed()) return;

    // A lost connection is told once, as such, and is no failure. With no
    // request open, leaving the screen then does what Discard does.
    {
        qml_test::ScopeExit clear([] {
            qml_test::g_failed.clear();
            qml_test::g_rethrown.clear();
        });
        WalletHarness h(true, true, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        const bool staking = h.settings.enableStaking();
        h.harness.node.m_before_change = [] {
            throw std::runtime_error("IPC client method call interrupted by disconnect.");
        };
        h.settings.setEnableStaking(!staking);
        QVERIFY(!h.settings.apply());
        QVERIFY2(qml_test::PumpUntil([&h] { return h.disconnects > 0; }, 2s), "the lost connection was not told");
        h.harness.node.m_before_change = nullptr;
        qml_test::PumpFor(50ms);
        QCOMPARE(h.disconnects.load(), 1);
        QVERIFY2(qml_test::g_failed.empty(), "a lost connection was reported as a failure");
        QVERIFY(qml_test::g_rethrown.empty());
        QVERIFY(h.settings.saving());

        h.settings.leave();
        QVERIFY2(!h.settings.saving(), "leaving the screen kept the page locked");
        QVERIFY(!h.settings.dirty());
        QCOMPARE(h.settings.enableStaking(), staking);
    }
}

void QmlSettingsAdapterTests::leaveLetsRequestEnd()
{
    qml_test::Watchdog watchdog("QmlSettingsAdapterTests::leaveLetsRequestEnd");
    const QString stored = QStringLiteral("[[(\"enablesidestaking\",\"1\")]]");

    // Left during the lock-state read of a wallet that needs no passphrase:
    // the Save is stored.
    {
        WalletHarness h(false, false, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        // The wallet summary's own read is over before the latch is set.
        QVERIFY(h.drainSerial());
        h.wallet.m_read_latch = &h.read_latch;
        const int reads = h.wallet.lockStateCalls();
        h.settings.setEnableSideStaking(true);
        QVERIFY(h.settings.apply());
        QVERIFY(qml_test::PumpUntil([&] { return h.wallet.lockStateCalls() > reads; }, 2s));
        h.settings.leave();
        QVERIFY(h.settings.saving());
        h.read_latch.open = true;
        QVERIFY(Ended(h.settings));
        QCOMPARE(h.batches(), stored);
        QCOMPARE(h.settings.lastError(), QString());
        QVERIFY(h.drainSerial());
        QVERIFY(h.settings.enableSideStaking());
        QVERIFY(!h.settings.dirty());
    }
    if (QTest::currentTestFailed()) return;

    // Left while the prompt is open, then answered: stored.
    {
        WalletHarness h(true, true, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        h.settings.setEnableSideStaking(true);
        QVERIFY(h.settings.apply());
        const quint64 id = h.prompt();
        QVERIFY(id != 0);
        h.settings.leave();
        QVERIFY(h.settings.saving());
        QVERIFY2(h.gate.answerUnlock(id, PASSPHRASE), "leaving closed the prompt");
        QVERIFY(Ended(h.settings));
        QCOMPARE(h.batches(), stored);
        QCOMPARE(h.settings.lastError(), QString());
    }
    if (QTest::currentTestFailed()) return;

    // Left while the prompt is open, then cancelled: nothing is stored, the
    // staged value is dropped, and the refusal waits for the next opening. A
    // settings notification meanwhile does not count as an opening.
    {
        WalletHarness h(true, true, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        h.settings.setEnableSideStaking(true);
        QVERIFY(h.settings.apply());
        const quint64 id = h.prompt();
        QVERIFY(id != 0);
        h.settings.leave();
        const int before = h.settings.seedGeneration();
        h.harness.node.fireRwSettingsUpdated();
        QVERIFY2(SeedAfter(h.settings, before), "the settings notification posted no seed");
        QVERIFY(h.gate.cancelUnlock(id));
        QVERIFY(!h.settings.saving());
        QCOMPARE(h.batches(), QStringLiteral("[]"));
        QVERIFY(!h.settings.dirty());
        QVERIFY(!h.settings.enableSideStaking());
        QCOMPARE(h.settings.lastError(), SettingsPassphraseText());
        QVERIFY(h.drainSerial());
        QCOMPARE(h.settings.lastError(), SettingsPassphraseText());
        // Shown once: the next closing clears it.
        h.settings.leave();
        QCOMPARE(h.settings.lastError(), QString());
    }
    if (QTest::currentTestFailed()) return;

    // Left and opened again before the end: the staged value stays.
    {
        WalletHarness h(true, true, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        h.settings.setEnableSideStaking(true);
        QVERIFY(h.settings.apply());
        const quint64 id = h.prompt();
        QVERIFY(id != 0);
        h.settings.leave();
        QVERIFY(h.drainSerial());
        QVERIFY(h.gate.cancelUnlock(id));
        QVERIFY(!h.settings.saving());
        QVERIFY(h.settings.enableSideStaking());
        QVERIFY(h.settings.dirty());
    }
    if (QTest::currentTestFailed()) return;

    // Left while the prompt is open, and the write it then allows throws: what
    // is still staged is dropped all the same.
    {
        QVERIFY2(qml_test::g_failed.empty(), "an earlier test left a failure");
        QVERIFY2(qml_test::g_rethrown.empty(), "an earlier test left a rethrown exception");
        qml_test::ScopeExit clear([] {
            qml_test::g_failed.clear();
            qml_test::g_rethrown.clear();
        });
        WalletHarness h(true, true, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        const bool staking = h.settings.enableStaking();
        h.settings.setEnableSideStaking(true);
        h.settings.setEnableStaking(!staking);
        QVERIFY(h.settings.apply());
        const quint64 id = h.prompt();
        QVERIFY(id != 0);
        h.settings.leave();
        QSignalSpy changed(&h.settings, &SettingsAdapter::changed);
        h.harness.node.m_before_change = [] { throw std::runtime_error("the write failed"); };
        QVERIFY(h.gate.answerUnlock(id, PASSPHRASE));
        const bool failed = qml_test::PumpUntil([] { return !qml_test::g_failed.empty(); }, 2s);
        h.harness.node.m_before_change = nullptr;
        QVERIFY2(qml_test::g_rethrown.empty(), "the exception was thrown through Qt's event delivery");
        QVERIFY2(failed, "the exception did not reach fail()");
        QVERIFY(h.settings.saving());
        QVERIFY(!h.settings.dirty());
        QVERIFY(!h.settings.enableSideStaking());
        QCOMPARE(h.settings.enableStaking(), staking);
        QCOMPARE(changed.count(), 1);
        QCOMPARE(h.settings.lastError(), QString());
        QCOMPARE(h.batches(), QStringLiteral("[]"));
    }
    if (QTest::currentTestFailed()) return;

    // A sidestake's request goes on as well.
    for (const bool answered : {false, true}) {
        WalletHarness h(true, true, false);
        QVERIFY2(h.attach(), "the first seed was not delivered");
        const int calls = h.harness.side_stakes.m_edit_calls;
        QVERIFY(!h.list.add(NEW_ADDRESS, QStringLiteral("5"), QString()));
        const quint64 id = h.prompt();
        QVERIFY(id != 0);
        h.settings.leave();
        QVERIFY(answered ? h.gate.answerUnlock(id, PASSPHRASE) : h.gate.cancelUnlock(id));
        QVERIFY(Ended(h.settings));
        QCOMPARE(h.harness.side_stakes.m_edit_calls, calls + (answered ? 2 : 1));
        QCOMPARE(h.list.lastError(), answered ? QString() : SideStakePassphraseText());
    }
}

void QmlSettingsAdapterTests::unrelatedSaveAsksNothing()
{
    // An earlier version could store a proxy address with no port. A Save of
    // something else, or one that drops a kept proxy, does not ask for it.
    for (const bool kept : {false, true}) {
        WalletHarness h(true, true, false);
        const QString use_key = GUIUtil::nodeSettingsKey("fUseProxy");
        QSettings().setValue(use_key, true);
        QSettings().setValue(GUIUtil::nodeSettingsKey("addrProxy"), QStringLiteral("10.0.0.1"));
        if (!kept) h.harness.node.setSetting("proxy", "10.0.0.1:9050");
        QVERIFY2(h.attach(), "the first seed was not delivered");
        QCOMPARE(h.settings.proxyUse(), !kept);
        h.settings.setMinimizeToTray(true);
        if (kept) {
            h.settings.setProxyUse(true);
            h.settings.setProxyUse(false);
        }
        QVERIFY(h.settings.apply());
        QVERIFY2(!h.settings.saving(), "the Save asked for the wallet");
        QCOMPARE(h.settings.lastError(), QString());
        QVERIFY(h.harness.options.getMinimizeToTray());
        QCOMPARE(QSettings().value(use_key).toBool(), !kept);
        QVERIFY(h.drainSerial());
        QCOMPARE(h.prompts.count(), 0);
    }
}

void QmlSettingsAdapterTests::editFollowsMovedRow()
{
    WalletHarness h(false, false, false);
    qml_test::RecordingSideStakeManager& node = h.harness.side_stakes;
    node.m_snapshot.entries = {Entry(ADDRESS.toStdString(), 10.0, false)};
    QVERIFY2(h.attach(), "the first seed was not delivered");

    // Another writer's row comes first by the time the allocation is stored:
    // the description still goes to the row that was edited.
    node.m_after_set_allocation = [&node] {
        node.m_snapshot.entries = {Entry("other", 5.0, false), Entry(ADDRESS.toStdString(), 5.0, false)};
    };
    QVERIFY(h.list.edit(0, QStringLiteral("5"), QStringLiteral("x")));
    QCOMPARE(QString::fromStdString(node.m_last_description_address), ADDRESS);
    QCOMPARE(h.list.lastError(), QString());

    // The row is gone by then: the description is not stored, and that is told.
    const int descriptions = node.m_set_description_calls;
    node.m_after_set_allocation = [&node] { node.m_snapshot.entries.clear(); };
    QVERIFY(!h.list.edit(1, QStringLiteral("6"), QStringLiteral("y")));
    QCOMPARE(h.list.lastError(), NotSavedText());
    QCOMPARE(node.m_set_description_calls, descriptions);
    QVERIFY(!h.settings.saving());
}

void QmlSettingsAdapterTests::mandatoryRowNotEditable()
{
    qml_test::ModelHarness harness;
    harness.side_stakes.m_snapshot.entries = {Entry("mandatory", 5.0, true), Entry(ADDRESS.toStdString(), 10.0, false)};
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SideStakeListModel& list = fe.provider().settings().sideStakeList();
    QCOMPARE(list.rowCount(), 2);
    QVERIFY(!list.data(list.index(0), SideStakeListModel::EditableRole).toBool());
    QVERIFY(list.data(list.index(1), SideStakeListModel::EditableRole).toBool());

    const QString mandatory_text =
        QCoreApplication::translate("OptionsDialog", "A mandatory sidestake cannot be edited or deleted.");
    const bool edited = list.edit(0, QStringLiteral("5"), QStringLiteral("x"));
    const QString edit_error = list.lastError();
    const bool removed = list.remove(0);
    // Refused before any edit or delete reaches the table.
    QCOMPARE(harness.side_stakes.m_set_allocation_calls, 0);
    QCOMPARE(harness.side_stakes.m_set_description_calls, 0);
    QCOMPARE(QString::fromStdString(harness.side_stakes.m_last_deleted_address), QString());
    QVERIFY(!edited);
    QCOMPARE(edit_error, mandatory_text);
    QVERIFY(!removed);
    QCOMPARE(list.lastError(), mandatory_text);

    // A local row is edited: the allocation, then the description.
    QVERIFY(list.edit(1, QStringLiteral("5"), QStringLiteral("x")));
    QCOMPARE(harness.side_stakes.m_set_allocation_calls, 1);
    QCOMPARE(harness.side_stakes.m_set_description_calls, 1);
}

void QmlSettingsAdapterTests::failedRemoveShowsNoStaleStatus()
{
    qml_test::ModelHarness harness;
    harness.side_stakes.m_snapshot.entries = {Entry("mandatory", 5.0, true), Entry(ADDRESS.toStdString(), 10.0, false)};
    harness.side_stakes.m_edit_result.status = interfaces::SideStakeEditStatus::INVALID_ADDRESS;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SideStakeListModel& list = fe.provider().settings().sideStakeList();
    QCOMPARE(list.rowCount(), 2);

    // A refused add shows the table's text.
    QVERIFY(!list.add(ADDRESS, QStringLiteral("5"), QString()));
    QCOMPARE(list.lastError(),
             QCoreApplication::translate("EditSideStakeDialog",
                                         "The entered address \"%1\" is not a valid Gridcoin address.")
                 .arg(ADDRESS));

    // The same canned result refuses the delete of the local row. The
    // Options dialog shows nothing for this reason, so the add's text is not
    // shown again.
    QVERIFY(!list.remove(1));
    QCOMPARE(QString::fromStdString(harness.side_stakes.m_last_deleted_address), ADDRESS);
    QCOMPARE(list.lastError(), QString());
    QCOMPARE(list.rowCount(), 2);
}

void QmlSettingsAdapterTests::rwSettingsUpdateRefreshesUntouched()
{
    // (1) A setting another writer changed is read again.
    {
        qml_test::ModelHarness harness;
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");

        harness.node.setSetting("stakingefficiency", "85");
        const int before = settings.seedGeneration();
        harness.node.fireRwSettingsUpdated();
        QVERIFY2(SeedAfter(settings, before), "the settings notification posted no seed");
        QCOMPARE(settings.stakingEfficiency(), QStringLiteral("85"));
    }

    // (2) A touched value stays staged while an untouched one follows the
    // node: the split flag turns on, so the staged efficiency is submitted.
    {
        qml_test::ModelHarness harness;
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");

        settings.setStakingEfficiency(QStringLiteral("80"));
        harness.node.setSetting("enablestakesplit", "1");
        int before = settings.seedGeneration();
        harness.node.fireRwSettingsUpdated();
        QVERIFY2(SeedAfter(settings, before), "the settings notification posted no seed");
        before = settings.seedGeneration();
        settings.apply();
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[[(\"stakingefficiency\",\"80\")]]"));
    }

    // (3) Writing the value already staged touches nothing, so the property
    // follows the node and is not submitted.
    {
        qml_test::ModelHarness harness;
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
        QCOMPARE(settings.stakingEfficiency(), QStringLiteral("90"));

        QSignalSpy changed(&settings, &SettingsAdapter::changed);
        settings.setStakingEfficiency(QStringLiteral("90"));
        QCOMPARE(changed.count(), 0);
        QVERIFY(!settings.dirty());
        harness.node.setSetting("stakingefficiency", "85");
        int before = settings.seedGeneration();
        harness.node.fireRwSettingsUpdated();
        QVERIFY2(SeedAfter(settings, before), "the settings notification posted no seed");
        QCOMPARE(settings.stakingEfficiency(), QStringLiteral("85"));
        const bool upnp = settings.mapPortUpnp();
        settings.setMapPortUpnp(!upnp);
        before = settings.seedGeneration();
        QVERIFY(settings.apply());
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(Text(harness.node.changeCalls()),
                 QStringLiteral("[[(\"upnp\",\"%1\")]]").arg(upnp ? QStringLiteral("0") : QStringLiteral("1")));
    }

    // (4) A value written away from its seed and back follows the node too.
    {
        qml_test::ModelHarness harness;
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
        QCOMPARE(settings.stakingEfficiency(), QStringLiteral("90"));

        settings.setStakingEfficiency(QStringLiteral("80"));
        settings.setStakingEfficiency(QStringLiteral("90"));
        harness.node.setSetting("stakingefficiency", "85");
        int before = settings.seedGeneration();
        harness.node.fireRwSettingsUpdated();
        QVERIFY2(SeedAfter(settings, before), "the settings notification posted no seed");
        const bool upnp = settings.mapPortUpnp();
        settings.setMapPortUpnp(!upnp);
        before = settings.seedGeneration();
        QVERIFY(settings.apply());
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(Text(harness.node.changeCalls()),
                 QStringLiteral("[[(\"upnp\",\"%1\")]]").arg(upnp ? QStringLiteral("0") : QStringLiteral("1")));
        QCOMPARE(settings.stakingEfficiency(), QStringLiteral("85"));
    }

    // (5) A unit staged and staged back is not submitted.
    {
        qml_test::ModelHarness harness;
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
        QCOMPARE(settings.displayUnit(), int{BitcoinUnits::BTC});

        QSignalSpy unit_spy(&harness.options, &OptionsModel::displayUnitChanged);
        settings.setDisplayUnit(BitcoinUnits::mBTC);
        settings.setDisplayUnit(BitcoinUnits::BTC);
        const int before = settings.seedGeneration();
        QVERIFY(settings.apply());
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(unit_spy.count(), 0);
        QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[]"));
    }
}

void QmlSettingsAdapterTests::seedReadsCoalesce()
{
    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SettingsAdapter& settings = fe.provider().settings();
    QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");

    // Asked for three times behind a held call: the first read waits, and the
    // other two make one more. Only that one is delivered.
    qml_test::Latch latch;
    qml_test::ScopeExit unlatch([&latch] { latch.open = true; });
    QVERIFY(fe.callRunner().postSerial([&latch] { latch.wait(); }, {}));
    const int reads = harness.node.m_disable_update_check_reads;
    const int before = settings.seedGeneration();
    settings.reload();
    settings.reload();
    settings.reload();
    latch.open = true;
    QVERIFY2(SeedAfter(settings, before), "no seed was delivered");
    // A call posted now ends behind every read already posted.
    bool last{false};
    QVERIFY(fe.callRunner().postSerial([] {}, [&last] { last = true; }));
    QVERIFY(qml_test::PumpUntil([&last] { return last; }, 2s));
    QCOMPARE(harness.node.m_disable_update_check_reads - reads, 2);
    QCOMPARE(settings.seedGeneration(), before + 1);
}

void QmlSettingsAdapterTests::otherWriterUnitFollowed()
{
    qml_test::ModelHarness harness;
    harness.node.setSetting("reservebalance", "5.00000000");
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SettingsAdapter& settings = fe.provider().settings();
    QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
    const auto other_writer = [&harness](int unit) {
        harness.options.setData(harness.options.index(OptionsModel::DisplayUnit), unit, Qt::EditRole);
    };

    // An untouched unit follows it, and the reserve is shown in it.
    other_writer(BitcoinUnits::mBTC);
    QCOMPARE(settings.displayUnit(), int{BitcoinUnits::mBTC});
    QCOMPARE(settings.reserveBalance(), BitcoinUnits::format(BitcoinUnits::mBTC, 5 * COIN));
    QVERIFY(!settings.dirty());

    // A staged one stays.
    settings.setDisplayUnit(BitcoinUnits::uBTC);
    other_writer(BitcoinUnits::BTC);
    QCOMPARE(settings.displayUnit(), int{BitcoinUnits::uBTC});
    QCOMPARE(settings.reserveBalance(), BitcoinUnits::format(BitcoinUnits::uBTC, 5 * COIN));
    QVERIFY(settings.dirty());

    // Staged back to the unit from before that write, it is a change still.
    settings.setDisplayUnit(BitcoinUnits::mBTC);
    QVERIFY(settings.dirty());
    QVERIFY(settings.apply());
    QCOMPARE(harness.options.getDisplayUnit(), int{BitcoinUnits::mBTC});
}

void QmlSettingsAdapterTests::windowOptionsPushedOnApply()
{
    // (1) The stored window options reach the shell at attach.
    {
        qml_test::ModelHarness harness;
        harness.options.setData(harness.options.index(OptionsModel::MinimizeOnClose), true, Qt::EditRole);
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        fe.provider().shell().setTrayAvailableProbe([] { return true; });

        QVERIFY(!fe.provider().shell().requestClose());
        QCOMPARE(fe.quits, 0);
    }

    // (2) An applied change reaches the shell with no new attach.
    {
        qml_test::ModelHarness harness;
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        fe.provider().shell().setTrayAvailableProbe([] { return true; });
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
        QVERIFY(!harness.options.getMinimizeOnClose());

        settings.setMinimizeOnClose(true);
        const int before = settings.seedGeneration();
        QVERIFY(settings.apply());
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QVERIFY(!fe.provider().shell().requestClose());
        QCOMPARE(fe.quits, 0);
    }
}

void QmlSettingsAdapterTests::sideStakesRefreshOnAttach()
{
    qml_test::ModelHarness harness;
    harness.side_stakes.m_snapshot.entries = {Entry(ADDRESS.toStdString(), 10.0, false), Entry("second", 20.0, false)};
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SideStakeListModel& list = fe.provider().settings().sideStakeList();

    QCOMPARE(list.rowCount(), 2);
    QVERIFY(harness.side_stakes.m_entries_calls >= 1);
    QCOMPARE(list.data(list.index(0), SideStakeListModel::AddressRole).toString(), ADDRESS);
    QCOMPARE(list.data(list.index(1), SideStakeListModel::AllocationRole).toDouble(), 20.0);
}

void QmlSettingsAdapterTests::sideStakesForwardsLayoutChange()
{
    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SideStakeListModel& list = fe.provider().settings().sideStakeList();
    QCOMPARE(list.rowCount(), 0);

    QSignalSpy reset(&list, &QAbstractItemModel::modelReset);
    harness.side_stakes.m_snapshot.entries = {Entry("first", 1.0, false), Entry("second", 2.0, false),
                                              Entry("third", 3.0, false)};
    // The table's own refresh, as a node notification makes it.
    harness.options.getSideStakeTableModel()->refresh();
    QCOMPARE(reset.count(), 1);
    QCOMPARE(list.rowCount(), 3);
}

void QmlSettingsAdapterTests::languageListFromResource()
{
    InitLocaleResources();
    const QStringList names = QDir(QStringLiteral(":translations")).entryList();
    QVERIFY2(!names.isEmpty(), "the bitcoin_locale resource holds no translation");

    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    const QVariantList languages = fe.provider().settings().languages();

    QVERIFY(languages.size() >= 2);
    const QVariantMap first = languages.at(0).toMap();
    QCOMPARE(first.value(QStringLiteral("value")).toString(), QString());
    QCOMPARE(first.value(QStringLiteral("text")).toString(), QStringLiteral("(default)"));
    QCOMPARE(languages.size(), names.size() + 1);
    for (int i = 0; i < names.size(); ++i) {
        const QVariantMap entry = languages.at(i + 1).toMap();
        QCOMPARE(entry.value(QStringLiteral("value")).toString(), names.at(i));
        QVERIFY2(entry.value(QStringLiteral("text")).toString().endsWith(QStringLiteral("(") + names.at(i) +
                                                                         QStringLiteral(")")),
                 qPrintable(entry.value(QStringLiteral("text")).toString()));
    }
}

void QmlSettingsAdapterTests::reserveAppliedInSatoshis()
{
    // (1) and (2): the reserve is submitted as satoshis, whatever unit it is
    // shown in.
    {
        qml_test::ModelHarness harness;
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
        QCOMPARE(settings.displayUnit(), int{BitcoinUnits::BTC});

        settings.setReserveBalance(QStringLiteral("5"));
        int before = settings.seedGeneration();
        QVERIFY(settings.apply());
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[[(\"reservebalance\",\"5.00000000\")]]"));

        settings.setReserveBalance(QStringLiteral("7"));
        settings.setDisplayUnit(BitcoinUnits::mBTC);
        before = settings.seedGeneration();
        QVERIFY(settings.apply());
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(Text(harness.node.changeCalls()),
                 QStringLiteral("[[(\"reservebalance\",\"5.00000000\")], [(\"reservebalance\",\"7.00000000\")]]"));
    }

    // (3) A negative reserve is refused, and the refusal keeps the text.
    {
        qml_test::ModelHarness harness;
        harness.node.setSetting("reservebalance", "5.00000000");
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");

        settings.setReserveBalance(QStringLiteral("-5"));
        const bool applied = settings.apply();
        QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[]"));
        QVERIFY(!applied);
        QCOMPARE(settings.lastError(), NotSavedText());
        QCOMPARE(harness.options.getReserveBalance(), qint64{5 * COIN});
        QCOMPARE(settings.reserveBalance(), QStringLiteral("-5"));
    }

    // (4) A re-read reserve is shown in the staged unit and is not submitted.
    {
        qml_test::ModelHarness harness;
        harness.node.setSetting("reservebalance", "5.00000000");
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");

        settings.setDisplayUnit(BitcoinUnits::mBTC);
        harness.node.setSetting("stakingefficiency", "85");
        int before = settings.seedGeneration();
        harness.node.fireRwSettingsUpdated();
        QVERIFY2(SeedAfter(settings, before), "the settings notification posted no seed");
        QCOMPARE(settings.reserveBalance(), BitcoinUnits::format(BitcoinUnits::mBTC, 5 * COIN));
        before = settings.seedGeneration();
        QVERIFY(settings.apply());
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        for (const auto& batch : harness.node.changeCalls()) {
            for (const auto& setting : batch) QVERIFY(setting.first != "reservebalance");
        }
    }

    // (5) A text that does not parse gives way to the last amount that did
    // when the unit changes, and Save stores that amount.
    {
        qml_test::ModelHarness harness;
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");

        settings.setReserveBalance(QStringLiteral("7"));
        settings.setReserveBalance(QStringLiteral("7x"));
        QCOMPARE(settings.reserveBalance(), QStringLiteral("7x"));
        settings.setDisplayUnit(BitcoinUnits::mBTC);
        QCOMPARE(settings.reserveBalance(), BitcoinUnits::format(BitcoinUnits::mBTC, 7 * COIN));
        const int before = settings.seedGeneration();
        QVERIFY(settings.apply());
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[[(\"reservebalance\",\"7.00000000\")]]"));
    }
}

void QmlSettingsAdapterTests::availabilityFlags()
{
    // On mainnet the update-check box shows, and the login item is never
    // written from this front end.
    {
        qml_test::ModelHarness harness;
        harness.node.m_mainnet = true;
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");

        QVERIFY(!settings.startupOptionsAvailable());
        QVERIFY(settings.updateCheckOptionAvailable());
        // The seed's answer: QML's read of the property calls no node.
        harness.node.m_mainnet = false;
        QVERIFY(settings.updateCheckOptionAvailable());
        harness.node.m_mainnet = true;
        settings.setStartAtStartup(true);
        const int before = settings.seedGeneration();
        QVERIFY(settings.apply());
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(Text(harness.node.changeCalls()), QStringLiteral("[]"));
        QVERIFY(!QSettings().contains(QStringLiteral("fStartAtStartup")));
    }

    // Off mainnet neither shows.
    {
        qml_test::ModelHarness harness;
        harness.node.m_mainnet = false;
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
        fe.attachModels(harness.bundle());
        SettingsAdapter& settings = fe.provider().settings();
        QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");

        QVERIFY(!settings.startupOptionsAvailable());
        QVERIFY(!settings.updateCheckOptionAvailable());
#ifdef USE_UPNP
        const bool upnp_compiled = true;
#else
        const bool upnp_compiled = false;
#endif
        QCOMPARE(settings.upnpAvailable(), upnp_compiled);
    }
}

void QmlSettingsAdapterTests::configFileFromCore()
{
    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    SettingsAdapter& settings = fe.provider().settings();
    QSignalSpy available_changed(&settings, &SettingsAdapter::configFileAvailableChanged);
    QSignalSpy messages(&fe.provider().shell(), &ShellAdapter::coreMessage);
    UrlRecorder recorder;
    QDesktopServices::setUrlHandler(QStringLiteral("file"), &recorder, "open");
    qml_test::ScopeExit unset([] { QDesktopServices::unsetUrlHandler(QStringLiteral("file")); });
    fe.attachModels(harness.bundle());

    // The core has not told its path.
    QVERIFY(!settings.configFileAvailable());
    QVERIFY(!settings.openConfigFile());
    QCOMPARE(messages.count(), 0);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("core.conf"));
    GuiIpcInfo info;
    info.core_paths.config_file = path.toStdString();
    fe.setIpcConnectionInfo(info);
    QCOMPARE(available_changed.count(), 1);
    QVERIFY(settings.configFileAvailable());

    // The file does not exist.
    QVERIFY(!settings.openConfigFile());
    QCOMPARE(recorder.m_opened.size(), 0);
    QCOMPARE(messages.count(), 1);
    QCOMPARE(messages.at(0).at(0).toString(), QStringLiteral("Core config file"));
    QVERIFY(messages.at(0).at(1).toString().contains(path));

    // It exists, and the core runs under another account.
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    file.close();
    info.core_other_account = true;
    fe.setIpcConnectionInfo(info);
    QVERIFY(!settings.openConfigFile());
    QCOMPARE(recorder.m_opened.size(), 0);
    QCOMPARE(messages.count(), 2);
    QCOMPARE(messages.at(1).at(0).toString(), QStringLiteral("Core config file"));
    QVERIFY(messages.at(1).at(1).toString().contains(path));
    QVERIFY(messages.at(1).at(1).toString() != messages.at(0).at(1).toString());
    // The root logs only messages that are not modal.
    QVERIFY(!messages.at(0).at(2).toBool());
    QVERIFY(!messages.at(1).at(2).toBool());

    // It exists, and this account runs the core.
    info.core_other_account = false;
    fe.setIpcConnectionInfo(info);
    QVERIFY(settings.openConfigFile());
    QCOMPARE(recorder.m_opened, QList<QUrl>{QUrl::fromLocalFile(path)});
    QCOMPARE(messages.count(), 2);

#if !defined(Q_OS_WIN) && !defined(Q_OS_MACOS)
    // Nothing can open it: the handler named here does not exist. Windows and
    // macOS would go on to start their own editor.
    QDesktopServices::setUrlHandler(QStringLiteral("file"), &recorder, "noSuchSlot");
    QVERIFY(!settings.openConfigFile());
    QCOMPARE(recorder.m_opened.size(), 1);
    QCOMPARE(messages.count(), 3);
    QCOMPARE(messages.at(2).at(0).toString(), QStringLiteral("File Association Error"));
    QVERIFY(messages.at(2).at(1).toString().contains(QStringLiteral("config file")));
    QVERIFY(!messages.at(2).at(2).toBool());
#endif
    QCOMPARE(settings.lastError(), QString());
}

void QmlSettingsAdapterTests::cleanupTestCase()
{
    QCOMPARE(qml_test::g_live_harnesses, 0);
}

void QmlSettingsAdapterTests::hoursSetting()
{
    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SettingsAdapter& settings = fe.provider().settings();
    QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
    QCOMPARE(settings.pollExpireNotification(), QStringLiteral("8"));

    for (const char* refused : {"0.24", "168.1", "abc", "nan", ""}) {
        settings.setPollExpireNotification(QString::fromLatin1(refused));
        QVERIFY2(!settings.apply(), refused);
        QCOMPARE(settings.lastError(), QStringLiteral("The supplied time for notification before poll expires must be "
                                                      "between 0.25 and 168 hours."));
        QCOMPARE(harness.options.getPollExpireNotification(), 8.0);
    }
    for (const char* accepted : {"0.25", "168"}) {
        const QString text = QString::fromLatin1(accepted);
        settings.setPollExpireNotification(text);
        const int before = settings.seedGeneration();
        QVERIFY2(Save(settings), accepted);
        QVERIFY2(SeedAfter(settings, before), "apply() posted no seed");
        QCOMPARE(harness.options.getPollExpireNotification(), text.toDouble());
        QCOMPARE(settings.pollExpireNotification(), text);
        QVERIFY(!settings.dirty());
    }

    // The field is hidden while poll notifications are disabled, so what was
    // typed there neither stops the Save nor is stored.
    settings.setPollExpireNotification(QStringLiteral("abc"));
    settings.setDisablePollNotifications(true);
    QVERIFY(Save(settings));
    QVERIFY(harness.options.getDisablePollNotifications());
    QCOMPARE(harness.options.getPollExpireNotification(), 168.0);
    QCOMPARE(settings.pollExpireNotification(), QStringLiteral("168"));
}

void QmlSettingsAdapterTests::limitSetting()
{
    qml_test::StoreTxSource source;
    qml_test::ModelHarness harness(std::make_unique<qt_test::QmlFakeWallet>(), &source);
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.attachModels(harness.bundle());
    SettingsAdapter& settings = fe.provider().settings();
    QVERIFY2(SeedAfter(settings, 0), "the first seed was not delivered");
    source.clearCalls();

    // The scans one Save made: "<on or off> <first day>". The seed that a Save
    // posts comes after them on the serial lane.
    const auto saved = [&] {
        const int before = settings.seedGeneration();
        if (!Save(settings) || !SeedAfter(settings, before)) return QStringLiteral("not saved: ") + settings.lastError();
        QStringList scans;
        for (const auto& call : source.primeCalls()) {
            const QDateTime from = QDateTime::fromSecsSinceEpoch(call.from);
            scans << QStringLiteral("%1 %2").arg(call.limit ? "on" : "off", from.toString(QStringLiteral("yyyy-MM-dd HH:mm")));
        }
        source.clearCalls();
        return scans.join(QStringLiteral(", "));
    };
    const auto stored = [&] { return harness.options.getLimitTxnDate(); };

    // Nothing was ever stored: the day OptionsDialog's field starts with. It is
    // stored with the limit, although nobody edited it.
    QVERIFY(!settings.limitTransactions());
    QVERIFY(!stored().isValid());
    QCOMPARE(settings.limitTransactionsDate(), QStringLiteral("2000-01-01"));
    settings.setLimitTransactions(true);
    QCOMPARE(saved(), QStringLiteral("on 2000-01-01 00:00"));
    QCOMPARE(stored(), QDate(2000, 1, 1));

    // Another day while the limit is on, with spaces around it.
    settings.setLimitTransactionsDate(QStringLiteral(" 2026-03-04 "));
    QCOMPARE(saved(), QStringLiteral("on 2026-03-04 00:00"));
    QCOMPARE(stored(), QDate(2026, 3, 4));
    QCOMPARE(settings.limitTransactionsDate(), QStringLiteral("2026-03-04"));
    QVERIFY(!settings.dirty());

    for (const char* refused : {"2026-02-30", "2026-3-4", "04.03.2026", "abc", ""}) {
        settings.setLimitTransactionsDate(QString::fromLatin1(refused));
        QVERIFY2(!settings.apply(), refused);
        QCOMPARE(settings.lastError(), QStringLiteral("Enter the first day of the transaction list as YYYY-MM-DD."));
        QCOMPARE(stored(), QDate(2026, 3, 4));
    }
    QVERIFY(source.primeCalls().empty());

    // Off: the field is hidden, so what was typed there neither stops the Save
    // nor is stored.
    settings.setLimitTransactions(false);
    QVERIFY(saved().startsWith(QStringLiteral("off ")));
    QVERIFY(!harness.options.getLimitTxnDisplay());
    QCOMPARE(stored(), QDate(2026, 3, 4));
    QCOMPARE(settings.limitTransactionsDate(), QStringLiteral("2026-03-04"));

    // On again together with another day: one scan, with that day.
    settings.setLimitTransactions(true);
    settings.setLimitTransactionsDate(QStringLiteral("2026-05-06"));
    QCOMPARE(saved(), QStringLiteral("on 2026-05-06 00:00"));
    QCOMPARE(stored(), QDate(2026, 5, 6));

    // A Save of something else scans nothing.
    settings.setDisplayAddresses(!settings.displayAddresses());
    QCOMPARE(saved(), QString());
}

void QmlSettingsAdapterTests::limitScanOffTheGuiThread()
{
    qml_test::StoreTxSource source;
    qml_test::ModelHarness harness(std::make_unique<qt_test::QmlFakeWallet>(), &source);
    const auto toggle = [&harness] {
        harness.options.setData(harness.options.index(OptionsModel::LimitTxnDisplay), !harness.options.getLimitTxnDisplay(),
                                Qt::EditRole);
    };
    qt_test::FakeLatch latch;
    {
        std::atomic<int> disconnects{0};
        qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
        qml_test::ScopeExit detach([&] {
            latch.open = true;
            fe.detachModels();
        });
        fe.attachModels(harness.bundle());
        QVERIFY2(SeedAfter(fe.provider().settings(), 0), "the first seed was not delivered");
        source.clearCalls();
        source.before_prime = [&latch] { latch.wait(); };

        // The change returns while the scan is held.
        QSignalSpy counts(&harness.wallet_model, &WalletModel::numTransactionsChanged);
        toggle();
        QVERIFY(qml_test::PumpUntil([&] { return source.primeCalls().size() == 1; }, qml_test::WAIT_BOUND));
        QVERIFY(source.primeCalls().front().thread != std::this_thread::get_id());

        // The list still takes a new row. The number of transactions, whose read
        // would wait for the scan's lock, is left alone.
        harness.wallet_fake->m_num_transactions = 1;
        QVERIFY(source.insert({qml_test::MakeRecord(1, 1700000000, 100)}));
        QVERIFY(qml_test::PumpUntil([&] { return fe.provider().transactionHistory().rowCount() == 1; }, qml_test::WAIT_BOUND));
        QCOMPARE(counts.count(), 0);

        // A second change waits for the first scan and then takes its own value.
        toggle();
        QVERIFY(!qml_test::PumpUntil([&] { return source.primeCalls().size() > 1; }, 200ms));
        latch.open = true;
        QVERIFY(qml_test::PumpUntil([&] { return source.primeCalls().size() == 2; }, qml_test::WAIT_BOUND));
        QVERIFY(source.primeCalls().at(0).limit);
        QVERIFY(!source.primeCalls().at(1).limit);
        QVERIFY(qml_test::PumpUntil([&] { return counts.count() == 1; }, qml_test::WAIT_BOUND));
        QCOMPARE(counts.front().front().toInt(), 1);
    }

    // Without the front end the wallet model scans by itself, as for Widgets.
    source.before_prime = {};
    source.clearCalls();
    toggle();
    QCOMPARE(source.primeCalls().size(), std::size_t{1});
    QVERIFY(source.primeCalls().front().thread == std::this_thread::get_id());
}
