// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "notifiertests.h"

#include "interfacefakes_qml.h"
#include "modelharness.h"
#include "qmltestutil.h"

#include <interfaces/wallet_tx_channel.h>
#include <interfaces/wallet_tx_record.h>
#include <qt/bitcoinunits.h>
#include <qt/quick/notifier.h>
#include <qt/quick/qmlfrontend.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/shelladapter.h>
#include <qt/transactiontablemodel.h>

#include <QApplication>
#include <QQmlEngine>
#include <QQmlError>
#include <QQmlExpression>
#include <QSignalSpy>
#include <QUrl>
#include <QVariant>

#include <atomic>
#include <string>
#include <utility>
#include <vector>

//!
//! \file notifiertests.cpp
//! \brief The desktop notices: the route each one takes, the transaction
//! notices, and the root's part, driven through the real QmlFrontEnd with a
//! recording service in place of the system's.
//!

namespace {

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

void QmlNotifierTests::rootShowsNotices()
{
    NoQuitOnLastWindow no_quit;
    std::atomic<int> disconnects{0};
    qml_test::CountingQuitFrontEnd fe(ROOT_URL, qml_test::CountingCallbacks(disconnects));
    fe.construct();
    QVERIFY2(fe.rootObject(), "the root did not load");
    fe.showMain(false);

    // The root follows its tray icon. The offscreen platform has none that
    // shows messages.
    QObject* tray_icon = fe.provider().notifier().trayIcon();
    QVERIFY(tray_icon);
    QCOMPARE(tray_icon->objectName(), QStringLiteral("trayIcon"));
    QVERIFY(!(tray_icon->property("available").toBool() && tray_icon->property("supportsMessages").toBool()));
    // Qt.labs.platform's Information, Warning and Critical.
    QString error;
    const std::vector<std::pair<Notifier::Kind, int>> icons{
        {Notifier::Information, 1}, {Notifier::Warning, 2}, {Notifier::Error, 3}};
    for (const auto& [kind, icon] : icons) {
        QCOMPARE(Evaluate(fe, QStringLiteral("trayMessageIcon(%1)").arg(static_cast<int>(kind)), error).toInt(), icon);
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }
}
