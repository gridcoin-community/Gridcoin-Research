// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "notifiertests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"

#include <interfaces/wallet_tx_channel.h>
#include <interfaces/wallet_tx_record.h>
#include <logging.h>
#include <qt/bitcoinunits.h>
#include <qt/quick/appnap.h>
#include <qt/quick/clientstatus.h>
#include <qt/quick/notifier.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/settingsadapter.h>
#include <qt/quick/shelladapter.h>
#include <qt/transactiontablemodel.h>
#include <util/time.h>

#include <QApplication>
#include <QGuiApplication>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QQmlEngine>
#include <QQmlError>
#include <QQmlExpression>
#include <QQuickWindow>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QUrl>
#include <QVariant>

#include <atomic>
#include <chrono>
#include <exception>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

//!
//! \file notifiertests.cpp
//! \brief The desktop notices: the route each one takes, the transaction
//! notices, macOS's App Nap rule, and the root's part, driven through the real
//! QmlFrontEnd with a recording service in place of the system's.
//!

namespace {

using namespace std::chrono_literals;

//! The carried root, as gridcoinresearch-qml loads it.
const QUrl ROOT_URL{QStringLiteral("qrc:/qt/qml/Gridcoin/App/WindowManager.qml")};

struct Notice
{
    Notifier::Kind kind;
    QString title;
    QString text;
};

//! A recording notification service. It must outlive the notifier's use of it.
class RecordingService
{
public:
    bool m_available{true};
    std::vector<Notice> m_notices;

    Notifier::Backend backend()
    {
        Notifier::Backend result;
        result.available = [this] { return m_available; };
        result.send = [this](Notifier::Kind kind, const QString& title, const QString& text) {
            m_notices.push_back({kind, title, text});
        };
        return result;
    }
};

//! Counts the core logger's lines that hold a text.
class LogCounter
{
public:
    explicit LogCounter(std::string needle)
        : m_needle(std::move(needle)), m_callback(LogInstance().PushBackCallback([this](const std::string& line) {
              // Runs under the logger's own lock, so it must not log.
              std::lock_guard<std::mutex> lock(m_mutex);
              if (line.find(m_needle) != std::string::npos) ++m_count;
          }))
    {
    }
    ~LogCounter() { LogInstance().DeleteCallback(m_callback); }
    LogCounter(const LogCounter&) = delete;
    LogCounter& operator=(const LogCounter&) = delete;

    int count() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_count;
    }

private:
    mutable std::mutex m_mutex;
    const std::string m_needle;
    int m_count{0};
    std::list<std::function<void(const std::string&)>>::iterator m_callback;
};

//! Qt quits its event loop when the last window closes unless told otherwise.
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

TransactionRecord Record(TransactionRecord::Type type, const std::string& label, const std::string& address,
                         int64_t credit)
{
    TransactionRecord record;
    record.type = type;
    record.label = label;
    record.address = address;
    record.credit = credit;
    return record;
}

GRC::WalletEvent Insert(int view, std::vector<TransactionRecord> records)
{
    GRC::RowsInsertedPayload payload;
    payload.position = 0;
    payload.records = std::move(records);
    payload.viewId = view;
    return GRC::WalletEvent{1, 0, std::move(payload)};
}

//! Evaluates `expression` in the root's own context; `error` holds the
//! engine's message when it fails.
QVariant Evaluate(QmlFrontEnd& fe, const QString& expression, QString& error)
{
    QObject* root = fe.rootObject();
    QQmlExpression expr(QQmlEngine::contextForObject(root), root, expression);
    QVariant value = expr.evaluate();
    error = expr.hasError() ? expr.error().toString() : QString();
    return value;
}

QQuickWindow* RootWindow(QmlFrontEnd& fe, const char* name)
{
    QObject* root = fe.rootObject();
    return root ? qobject_cast<QQuickWindow*>(root->property(name).value<QObject*>()) : nullptr;
}

} // namespace

void QmlNotifierTests::oneRouteEach_data()
{
    QTest::addColumn<bool>("service");
    QTest::addColumn<bool>("tray");
    QTest::addColumn<Notifier::Kind>("kind");
    QTest::addColumn<Notifier::Route>("route");

    QTest::newRow("service, information") << true << true << Notifier::Information << Notifier::System;
    QTest::newRow("service, error") << true << true << Notifier::Error << Notifier::System;
    QTest::newRow("service without tray") << true << false << Notifier::Error << Notifier::System;
    QTest::newRow("tray, information") << false << true << Notifier::Information << Notifier::Tray;
    QTest::newRow("tray, error") << false << true << Notifier::Error << Notifier::Tray;
    QTest::newRow("neither, information") << false << false << Notifier::Information << Notifier::Dropped;
    QTest::newRow("neither, warning") << false << false << Notifier::Warning << Notifier::Window;
    QTest::newRow("neither, error") << false << false << Notifier::Error << Notifier::Window;
}

void QmlNotifierTests::oneRouteEach()
{
    QFETCH(bool, service);
    QFETCH(bool, tray);
    QFETCH(Notifier::Kind, kind);
    QFETCH(Notifier::Route, route);

    qml_test::QueuingFrontEnd fe;
    QmlProvider provider(fe);
    Notifier& notifier = provider.notifier();
    RecordingService recorder;
    recorder.m_available = service;
    notifier.setBackend(recorder.backend());
    QObject tray_icon;
    notifier.setTrayIcon(&tray_icon);
    tray_icon.setProperty("supportsMessages", true);
    // Set after the notifier has the icon, as when a desktop starts its tray late.
    tray_icon.setProperty("available", tray);
    QSignalSpy to_tray(&notifier, &Notifier::trayNotice);
    QSignalSpy to_window(&provider.shell(), &ShellAdapter::coreMessage);

    // A tray that shows no messages is no route.
    if (!service && tray) {
        tray_icon.setProperty("supportsMessages", false);
        QVERIFY(notifier.notify(Notifier::Information, QStringLiteral("title"), QStringLiteral("text")) == Notifier::Dropped);
        tray_icon.setProperty("supportsMessages", true);
    }
    QCOMPARE(notifier.notify(kind, QStringLiteral("title"), QStringLiteral("text")), route);

    QCOMPARE(static_cast<int>(recorder.m_notices.size()), route == Notifier::System ? 1 : 0);
    QCOMPARE(to_tray.count(), route == Notifier::Tray ? 1 : 0);
    QCOMPARE(to_window.count(), route == Notifier::Window ? 1 : 0);
    if (route == Notifier::System) {
        QCOMPARE(recorder.m_notices.at(0).kind, kind);
        QCOMPARE(recorder.m_notices.at(0).title, QStringLiteral("title"));
        QCOMPARE(recorder.m_notices.at(0).text, QStringLiteral("text"));
    }
    if (route == Notifier::Tray) {
        QCOMPARE(to_tray.at(0).at(0).value<Notifier::Kind>(), kind);
        QCOMPARE(to_tray.at(0).at(1).toString(), QStringLiteral("title"));
        QCOMPARE(to_tray.at(0).at(2).toString(), QStringLiteral("text"));
    }
    if (route == Notifier::Window) {
        QCOMPARE(to_window.at(0).at(0).toString(), QStringLiteral("title"));
        QCOMPARE(to_window.at(0).at(1).toString(), QStringLiteral("text"));
        QCOMPARE(to_window.at(0).at(2).toBool(), false);
    }
}

void QmlNotifierTests::coreMessageRoutes()
{
    qml_test::QueuingFrontEnd fe;
    QmlProvider provider(fe);
    QmlCoreBridge bridge(provider.shell(), &provider.notifier());
    RecordingService recorder;
    provider.notifier().setBackend(recorder.backend());
    QSignalSpy to_window(&provider.shell(), &ShellAdapter::coreMessage);
    LogCounter log("core message: caption");

    // Not modal: one error notice, logged once.
    bridge.error(QStringLiteral("caption"), QStringLiteral("text"), false);
    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 1);
    QCOMPARE(recorder.m_notices.at(0).kind, Notifier::Error);
    QCOMPARE(recorder.m_notices.at(0).title, QStringLiteral("caption"));
    QCOMPARE(recorder.m_notices.at(0).text, QStringLiteral("text"));
    QCOMPARE(to_window.count(), 0);
    QCOMPARE(log.count(), 1);

    // Modal: a window, even with a service.
    bridge.error(QStringLiteral("caption"), QStringLiteral("text"), true);
    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 1);
    QCOMPARE(to_window.count(), 1);
    QCOMPARE(to_window.at(0).at(2).toBool(), true);

    // Not modal and no service: a window, which the root logs.
    recorder.m_available = false;
    bridge.error(QStringLiteral("caption"), QStringLiteral("text"), false);
    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 1);
    QCOMPARE(to_window.count(), 2);
    QCOMPARE(to_window.at(1).at(2).toBool(), false);
    QCOMPARE(log.count(), 1);
    QVERIFY(!qobject_cast<QMessageBox*>(QApplication::activeModalWidget()));
}

void QmlNotifierTests::unansweredClickKeepsItsWindow()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    std::atomic<int> disconnects{0};
    RecordingService recorder;
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    fe.provider().notifier().setBackend(recorder.backend());
    fe.attachModels(harness.bundle());
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    GuiIpcInfo info;
    info.core_paths.config_file = dir.filePath(QStringLiteral("missing.conf")).toStdString();
    fe.setIpcConnectionInfo(info);
    QSignalSpy to_window(&fe.provider().shell(), &ShellAdapter::coreMessage);

    // The answer to the user's own click is a window, not a notice that can
    // pass unseen.
    QVERIFY(!fe.provider().settings().openConfigFile());
    QCOMPARE(to_window.count(), 1);
    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 0);
}

void QmlNotifierTests::oneNoticePerTransaction()
{
    qml_test::ModelHarness harness;
    harness.pushSynced();
    qml_test::QueuingFrontEnd fe;
    QmlProvider provider(fe);
    Notifier& notifier = provider.notifier();
    RecordingService recorder;
    notifier.setBackend(recorder.backend());
    notifier.attach(harness.client, harness.wallet_model);
    qml_test::ScopeExit detach([&] { notifier.detach(); });
    const int label_calls = harness.wallet().m_address_label_calls.load();

    std::vector<GRC::WalletEvent> events;
    events.push_back(Insert(GRC::VIEW_OVERVIEW, {Record(TransactionRecord::RecvWithAddress, "", "overview", COIN)}));
    events.push_back(Insert(GRC::VIEW_FULL, {Record(TransactionRecord::RecvWithAddress, "", "first", COIN),
                                             Record(TransactionRecord::RecvWithAddress, "", "second", COIN),
                                             Record(TransactionRecord::RecvWithAddress, "", "third", COIN)}));
    events.push_back(Insert(GRC::VIEW_FULL, {}));
    events.push_back(GRC::WalletEvent{
        1, 0, GRC::RowsChangedPayload{GRC::VIEW_FULL, 0, 0, 1, {Record(TransactionRecord::RecvWithAddress, "", "changed", COIN)}}});
    emit harness.wallet_model.walletEventsDrained(events);

    // The one insert into the unfiltered view that holds records, by its first.
    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 1);
    QVERIFY2(recorder.m_notices.at(0).text.contains(QStringLiteral("first")), qPrintable(recorder.m_notices.at(0).text));

    // Two transactions in one batch: two notices, in order.
    events.clear();
    events.push_back(Insert(GRC::VIEW_FULL, {Record(TransactionRecord::RecvWithAddress, "", "one", COIN)}));
    events.push_back(Insert(GRC::VIEW_FULL, {Record(TransactionRecord::RecvWithAddress, "", "two", COIN)}));
    emit harness.wallet_model.walletEventsDrained(events);
    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 3);
    QVERIFY(recorder.m_notices.at(1).text.contains(QStringLiteral("one")));
    QVERIFY(recorder.m_notices.at(2).text.contains(QStringLiteral("two")));

    // No label was looked up in the wallet.
    QCOMPARE(harness.wallet().m_address_label_calls.load(), label_calls);
}

void QmlNotifierTests::noticeTexts()
{
    qml_test::ModelHarness harness;
    harness.pushSynced();
    qml_test::QueuingFrontEnd fe;
    QmlProvider provider(fe);
    Notifier& notifier = provider.notifier();
    RecordingService recorder;
    notifier.setBackend(recorder.backend());
    notifier.attach(harness.client, harness.wallet_model);
    qml_test::ScopeExit detach([&] { notifier.detach(); });

    TransactionRecord received = Record(TransactionRecord::RecvWithAddress, "<b>Alice</b>", "addrA", 2 * COIN);
    TransactionRecord sent = Record(TransactionRecord::SendToAddress, "", "addrB", 0);
    sent.debit = -3 * COIN;
    TransactionRecord none = Record(TransactionRecord::SendToSelf, "", "addrC", 0);
    received.time = sent.time = none.time = 1700000000;
    emit harness.wallet_model.walletEventsDrained(
        {Insert(GRC::VIEW_FULL, {received}), Insert(GRC::VIEW_FULL, {sent}), Insert(GRC::VIEW_FULL, {none})});

    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 3);
    for (const Notice& notice : recorder.m_notices) QCOMPARE(notice.kind, Notifier::Information);
    QCOMPARE(recorder.m_notices.at(0).title, QStringLiteral("Incoming transaction"));
    QCOMPARE(recorder.m_notices.at(1).title, QStringLiteral("Sent transaction"));
    // As in the Widgets front end, only a negative amount counts as sent.
    QCOMPARE(recorder.m_notices.at(2).title, QStringLiteral("Incoming transaction"));

    const TransactionTableModel& formatter = *harness.wallet_model.getTransactionTableModel();
    const QString date = formatter.formatRole(&received, TransactionTableModel::Date, Qt::DisplayRole).toString();
    const QString received_type = formatter.formatRole(&received, TransactionTableModel::Type, Qt::DisplayRole).toString();
    const QString sent_type = formatter.formatRole(&sent, TransactionTableModel::Type, Qt::DisplayRole).toString();
    const int unit = harness.options.getDisplayUnit();
    QCOMPARE(recorder.m_notices.at(0).text,
             QStringLiteral("Date: %1\nAmount: %2\nType: %3\nAddress: <b>Alice</b> ")
                 .arg(date, BitcoinUnits::formatWithUnit(unit, 2 * COIN, true), received_type));
    QCOMPARE(recorder.m_notices.at(1).text,
             QStringLiteral("Date: %1\nAmount: %2\nType: %3\nAddress: addrB")
                 .arg(date, BitcoinUnits::formatWithUnit(unit, -3 * COIN, true), sent_type));
}

void QmlNotifierTests::onlyTheTitleWhileMasked()
{
    qml_test::ModelHarness harness;
    harness.pushSynced();
    qml_test::QueuingFrontEnd fe;
    QmlProvider provider(fe);
    Notifier& notifier = provider.notifier();
    RecordingService recorder;
    notifier.setBackend(recorder.backend());
    notifier.attach(harness.client, harness.wallet_model);
    qml_test::ScopeExit detach([&] { notifier.detach(); });

    const TransactionRecord received = Record(TransactionRecord::RecvWithAddress, "Alice", "addrA", 77 * COIN);
    TransactionRecord sent = Record(TransactionRecord::SendToAddress, "", "addrB", 0);
    sent.debit = -77 * COIN;
    const bool was_masked = harness.options.getMaskValues();
    qml_test::ScopeExit restore([&] { harness.options.setMaskValues(was_masked); });

    // The option is read for each notice, so a change takes effect at once.
    for (const bool masked : {true, false, true}) {
        recorder.m_notices.clear();
        harness.options.setMaskValues(masked);
        emit harness.wallet_model.walletEventsDrained(
            {Insert(GRC::VIEW_FULL, {received}), Insert(GRC::VIEW_FULL, {sent})});
        QCOMPARE(static_cast<int>(recorder.m_notices.size()), 2);
        for (const Notice& notice : recorder.m_notices) {
            QCOMPARE(notice.kind, Notifier::Information);
            // The whole text, so no detail can stand beside it.
            QCOMPARE(notice.text == QStringLiteral("Privacy Enabled..."), masked);
        }
        QCOMPARE(recorder.m_notices.at(0).title, QStringLiteral("Incoming transaction"));
        QCOMPARE(recorder.m_notices.at(1).title, QStringLiteral("Sent transaction"));
        if (masked) continue;
        QVERIFY(recorder.m_notices.at(0).text.contains(QStringLiteral("Alice")));
        QVERIFY(recorder.m_notices.at(1).text.contains(QStringLiteral("addrB")));
    }
}

void QmlNotifierTests::silentWhenAsked()
{
    qml_test::ModelHarness harness;
    qml_test::QueuingFrontEnd fe;
    QmlProvider provider(fe);
    Notifier& notifier = provider.notifier();
    RecordingService recorder;
    notifier.setBackend(recorder.backend());
    notifier.attach(harness.client, harness.wallet_model);
    qml_test::ScopeExit detach([&] { notifier.detach(); });
    const std::vector<GRC::WalletEvent> events{
        Insert(GRC::VIEW_FULL, {Record(TransactionRecord::RecvWithAddress, "", "addr", COIN)})};

    // The initial block download.
    harness.push([](interfaces::GuiStateSnapshot& next) { next.initial_download = true; });
    emit harness.wallet_model.walletEventsDrained(events);
    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 0);

    harness.pushSynced();
    emit harness.wallet_model.walletEventsDrained(events);
    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 1);

    // The user's option.
    const QModelIndex option = harness.options.index(OptionsModel::DisableTrxNotifications);
    harness.options.setData(option, true, Qt::EditRole);
    emit harness.wallet_model.walletEventsDrained(events);
    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 1);
    harness.options.setData(option, false, Qt::EditRole);
    emit harness.wallet_model.walletEventsDrained(events);
    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 2);
}

void QmlNotifierTests::silentAfterDetach()
{
    NoQuitOnLastWindow no_quit;
    qml_test::ModelHarness harness;
    harness.pushSynced();
    std::atomic<int> disconnects{0};
    RecordingService recorder;
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    fe.provider().notifier().setBackend(recorder.backend());
    fe.attachModels(harness.bundle());
    qml_test::ScopeExit detach([&fe] { fe.detachModels(); });
    const std::vector<GRC::WalletEvent> events{
        Insert(GRC::VIEW_FULL, {Record(TransactionRecord::RecvWithAddress, "", "addr", COIN)})};

    emit harness.wallet_model.walletEventsDrained(events);
    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 1);
    fe.detachModels();
    emit harness.wallet_model.walletEventsDrained(events);
    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 1);
}

void QmlNotifierTests::appNapFollowsStatus()
{
    QVERIFY(!AppNapAllowed(true, true));
    QVERIFY(!AppNapAllowed(true, false));
    QVERIFY(!AppNapAllowed(false, false));
    QVERIFY(AppNapAllowed(false, true));

    qml_test::ModelHarness harness;
    QmlCallRunner runner(QmlCallRunner::DisconnectPolicy{[](const std::string&) { return false; },
                                                         [](const std::string&) {}, [](std::exception_ptr) {}});
    ClientStatus status(1);
    std::vector<bool> calls;
    AppNapControl control(status, [&calls](bool allow) { calls.push_back(allow); });
    qml_test::ScopeExit detach([&] {
        runner.drain();
        status.detach();
    });
    QCOMPARE(calls, std::vector<bool>({false}));

    harness.node.m_node_count = 3;
    harness.pushTip(100, GetAdjustedTime());
    status.attach(harness.client, runner);
    emit harness.client.numConnectionsChanged(3);
    emit harness.client.numBlocksChanged(100, 100);
    QVERIFY2(qml_test::PumpUntil([&] { return calls == std::vector<bool>({false, true}); }, 2s),
             "in sync and not staking did not allow App Nap");

    emit harness.client.minerStatusChanged(true, 1.0, 1.0, 1.0);
    QCOMPARE(calls, std::vector<bool>({false, true, false}));
    emit harness.client.minerStatusChanged(false, 1.0, 1.0, 1.0);
    QCOMPARE(calls, std::vector<bool>({false, true, false, true}));
    // Behind its peers again.
    emit harness.client.numBlocksChanged(100, 200);
    QVERIFY2(qml_test::PumpUntil([&] { return calls == std::vector<bool>({false, true, false, true, false}); }, 2s),
             "falling out of sync did not stop App Nap");
}

void QmlNotifierTests::rootShowsNotices()
{
    NoQuitOnLastWindow no_quit;
    std::atomic<int> disconnects{0};
    RecordingService recorder;
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    fe.provider().notifier().setBackend(recorder.backend());
    fe.construct();
    QVERIFY2(fe.rootObject(), "the root did not load");
    fe.showMain(false);

    // The one function a view shows a notice with.
    QString error;
    for (const char* kind : {"information", "warning", "error"}) {
        Evaluate(fe, QStringLiteral("showNotice(\"%1\", \"t\", \"x\")").arg(QLatin1String(kind)), error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }
    QCOMPARE(static_cast<int>(recorder.m_notices.size()), 3);
    QCOMPARE(recorder.m_notices.at(0).kind, Notifier::Information);
    QCOMPARE(recorder.m_notices.at(1).kind, Notifier::Warning);
    QCOMPARE(recorder.m_notices.at(2).kind, Notifier::Error);

    // The root follows its tray icon. The offscreen platform has none that
    // shows messages, so with no service an error ends in a window, its markup
    // shown as text.
    QObject* tray_icon = fe.provider().notifier().trayIcon();
    QVERIFY(tray_icon);
    QCOMPARE(tray_icon->objectName(), QStringLiteral("trayIcon"));
    QVERIFY(!(tray_icon->property("available").toBool() && tray_icon->property("supportsMessages").toBool()));
    // Qt.labs.platform's Information, Warning and Critical.
    const std::vector<std::pair<Notifier::Kind, int>> icons{
        {Notifier::Information, 1}, {Notifier::Warning, 2}, {Notifier::Error, 3}};
    for (const auto& [kind, icon] : icons) {
        QCOMPARE(Evaluate(fe, QStringLiteral("trayMessageIcon(%1)").arg(static_cast<int>(kind)), error).toInt(), icon);
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }
    recorder.m_available = false;
    Evaluate(fe, QStringLiteral("showNotice(\"error\", \"<b>t</b>\", \"<b>x</b>\")"), error);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY2(qml_test::PumpUntil([&] {
                 QQuickWindow* window = RootWindow(fe, "coreMessageWindow");
                 return window && window->isVisible();
             }, 2s),
             "the notice had no window");
    QCOMPARE(RootWindow(fe, "coreMessageWindow")->property("text").toString(), QStringLiteral("<b>x</b>"));
    QObject* caption = RootWindow(fe, "coreMessageWindow")->findChild<QObject*>(QStringLiteral("coreMessageCaption"));
    QVERIFY(caption);
    QCOMPARE(caption->property("text").toString(), QStringLiteral("<b>t</b>"));
    QCOMPARE(caption->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));
}

void QmlNotifierTests::updateNotice()
{
    NoQuitOnLastWindow no_quit;
    std::atomic<int> disconnects{0};
    qml_test::ForwardingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QObject* bridge = fe.construct();
    QVERIFY2(fe.rootObject(), "the root did not load");
    fe.showMain(false);
    QCOMPARE(fe.rootObject()->property("updateNoticeDelay").toInt(), 5000);
    fe.rootObject()->setProperty("updateNoticeDelay", 300);

    const auto update = [&](const char* version) {
        return QMetaObject::invokeMethod(bridge, "update", Qt::DirectConnection,
                                         Q_ARG(QString, QStringLiteral("New Version Available")),
                                         Q_ARG(QString, QString::fromLatin1(version)), Q_ARG(int, 2),
                                         Q_ARG(QString, QStringLiteral("<b>details</b>")));
    };
    QVERIFY(update("v1"));
    qml_test::PumpFor(50ms);
    QVERIFY2(!RootWindow(fe, "updateWindow"), "the notice did not wait");
    QVERIFY2(qml_test::PumpUntil([&] {
                 QQuickWindow* window = RootWindow(fe, "updateWindow");
                 return window && window->isVisible();
             }, 3s),
             "the notice was not shown");
    QPointer<QQuickWindow> first = RootWindow(fe, "updateWindow");
    QCOMPARE(first->title(), QStringLiteral("New Version Available"));
    QCOMPARE(first->modality(), Qt::NonModal);
    QCOMPARE(first->property("version").toString(), QStringLiteral("v1"));
    QCOMPARE(first->property("upgradeType").toInt(), 2);
    QObject* details = first->findChild<QObject*>(QStringLiteral("versionInfoDetails"));
    QVERIFY(details);
    QCOMPARE(details->property("text").toString(), QStringLiteral("<b>details</b>"));
    QCOMPARE(details->property("textFormat").toInt(), static_cast<int>(Qt::PlainText));

    // A later one replaces it.
    QVERIFY(update("v2"));
    QVERIFY2(qml_test::PumpUntil([&] {
                 QQuickWindow* window = RootWindow(fe, "updateWindow");
                 return window && window->property("version").toString() == QStringLiteral("v2");
             }, 3s),
             "the later notice was not shown");
    QVERIFY2(qml_test::PumpUntil([&] { return first.isNull(); }, 2s), "the earlier notice stayed");

    // The root hides it with its other windows.
    fe.provider().shell().notifyHideMain();
    QVERIFY(!RootWindow(fe, "updateWindow")->isVisible());

    // None after a quit.
    QVERIFY(update("v3"));
    fe.requestQuit();
    qml_test::PumpFor(600ms);
    QCOMPARE(RootWindow(fe, "updateWindow")->property("version").toString(), QStringLiteral("v2"));
}

void QmlNotifierTests::updateNoticeBelowCoreMessage()
{
    NoQuitOnLastWindow no_quit;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    QObject* bridge = fe.construct();
    QVERIFY2(fe.rootObject(), "the root did not load");
    fe.showMain(false);
    fe.rootObject()->setProperty("updateNoticeDelay", 1);
    const auto update = [&](const QString& details) {
        return QMetaObject::invokeMethod(bridge, "update", Qt::DirectConnection,
                                         Q_ARG(QString, QStringLiteral("New Version Available")),
                                         Q_ARG(QString, QStringLiteral("v1")), Q_ARG(int, 2), Q_ARG(QString, details));
    };
    const auto active = [&](const char* name) {
        return qml_test::PumpUntil([&] {
            QQuickWindow* window = RootWindow(fe, name);
            return window && window->isVisible() && QGuiApplication::focusWindow() == window;
        }, 3s);
    };

    // Notes longer than the window can be scrolled.
    QVERIFY(update(QStringLiteral("a line\n").repeated(200)));
    QVERIFY2(active("updateWindow"), "the notice is not the active window");
    QObject* scroll = RootWindow(fe, "updateWindow")->findChild<QObject*>(QStringLiteral("versionInfoScroll"));
    QVERIFY(scroll);
    QVERIFY(qml_test::PumpUntil([&] {
        return scroll->property("height").toReal() > 0 &&
               scroll->property("contentHeight").toReal() > 2 * scroll->property("height").toReal();
    }, 2s));

    // With a modal message on screen, the notice leaves it the active window.
    fe.provider().shell().notifyCoreMessage(QStringLiteral("caption"), QStringLiteral("text"), true);
    QVERIFY2(active("coreMessageWindow"), "the message is not the active window");
    QPointer<QQuickWindow> first = RootWindow(fe, "updateWindow");
    QVERIFY(update(QStringLiteral("short")));
    QVERIFY(qml_test::PumpUntil([&] { return first.isNull() && RootWindow(fe, "updateWindow")->isVisible(); }, 3s));
    qml_test::PumpFor(100ms);
    QCOMPARE(QGuiApplication::focusWindow(), RootWindow(fe, "coreMessageWindow"));
}
