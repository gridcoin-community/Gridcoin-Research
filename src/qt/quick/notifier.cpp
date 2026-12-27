// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/notifier.h>

#include <interfaces/wallet_tx_channel.h>
#include <interfaces/wallet_tx_record.h>
#include <qt/bitcoinunits.h>
#include <qt/clientmodel.h>
#include <qt/notificator.h>
#include <qt/optionsmodel.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/shelladapter.h>
#include <qt/transactiontablemodel.h>
#include <qt/walletmodel.h>

#include <QCoreApplication>
#include <QJSEngine>
#include <QVariant>

#include <memory>
#include <utility>
#include <variant>

Notifier::Notifier(int marker, ShellAdapter& shell)
    : QObject(nullptr), m_marker(marker), m_shell(shell)
{
}

Notifier* Notifier::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("Notifier::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->notifier(), QJSEngine::CppOwnership);
    return &provider->notifier();
}

Notifier::Route Notifier::notify(Kind kind, const QString& title, const QString& text)
{
    if (m_backend.available && m_backend.available()) {
        m_backend.send(kind, title, text);
        return System;
    }
    if (trayShowsMessages()) {
        emit trayNotice(kind, title, text);
        return Tray;
    }
    if (kind == Information) return Dropped;
    m_shell.notifyCoreMessage(title, text, false);
    return Window;
}

void Notifier::setBackend(Backend backend)
{
    m_backend = std::move(backend);
}

void Notifier::setTrayIcon(QObject* tray_icon)
{
    if (tray_icon == m_tray_icon) return;
    m_tray_icon = tray_icon;
    emit trayIconChanged();
}

bool Notifier::trayShowsMessages() const
{
    return m_tray_icon && m_tray_icon->property("available").toBool() &&
           m_tray_icon->property("supportsMessages").toBool();
}

void Notifier::attach(ClientModel& client, WalletModel& wallet)
{
    detach();
    m_client = &client;
    m_wallet = &wallet;
    m_wallet_events = connect(&wallet, &WalletModel::walletEventsDrained, this, &Notifier::onWalletEvents);
}

void Notifier::detach()
{
    disconnect(m_wallet_events);
    m_client = nullptr;
    m_wallet = nullptr;
}

void Notifier::onWalletEvents(const std::vector<GRC::WalletEvent>& events)
{
    OptionsModel* options = m_wallet->getOptionsModel();
    const TransactionTableModel* formatter = m_wallet->getTransactionTableModel();
    if (!options || !formatter) return;
    if (m_client->inInitialBlockDownload() || options->getDisableTrxNotifications()) return;

    // BitcoinGUI::processDrainedTransactions: the unfiltered view's inserts,
    // one notice for each new transaction, from its first record.
    for (const GRC::WalletEvent& event : events) {
        const auto* insert = std::get_if<GRC::RowsInsertedPayload>(&event.payload);
        if (!insert || insert->viewId != GRC::VIEW_FULL || insert->records.empty()) continue;

        const TransactionRecord& record = insert->records.front();
        const auto format = [&](int column, int role) { return formatter->formatRole(&record, column, role); };
        const qint64 amount = format(TransactionTableModel::Amount, Qt::EditRole).toLongLong();
        const QString title = amount < 0 ? QCoreApplication::translate("BitcoinGUI", "Sent transaction")
                                         : QCoreApplication::translate("BitcoinGUI", "Incoming transaction");
        // While the values are masked, the overview hides its transactions
        // behind this text. The notice hides every detail but its title.
        if (options->getMaskValues()) {
            notify(Information, title, QCoreApplication::translate("NoResult", "Privacy Enabled..."));
            continue;
        }

        // The address text with the record's own label: the display text asks
        // the wallet for it.
        const QString text = QCoreApplication::translate("BitcoinGUI", "Date: %1\n"
                                                                       "Amount: %2\n"
                                                                       "Type: %3\n"
                                                                       "Address: %4")
                                 .arg(format(TransactionTableModel::Date, Qt::DisplayRole).toString(),
                                      BitcoinUnits::formatWithUnit(options->getDisplayUnit(), amount, true),
                                      format(TransactionTableModel::Type, Qt::DisplayRole).toString(),
                                      format(TransactionTableModel::ToAddress, TransactionTableModel::RecordAddressTextRole).toString());
        notify(Information, title, text);
    }
}

Notifier::Backend MakeSystemNotifierBackend()
{
    // With no tray icon and no parent, its back end is the system's service or
    // none. With none it answers an error with a blocking message box, so
    // available() keeps every notice away from it.
    auto notificator = std::make_shared<std::unique_ptr<Notificator>>();
    Notifier::Backend backend;
    backend.available = [notificator] {
        if (!*notificator) {
            *notificator = std::make_unique<Notificator>(QCoreApplication::applicationName(), nullptr, nullptr);
        }
        return (*notificator)->hasBackend();
    };
    backend.send = [notificator](Notifier::Kind kind, const QString& title, const QString& text) {
        Notificator::Class cls = Notificator::Information;
        switch (kind) {
        case Notifier::Information: break;
        case Notifier::Warning: cls = Notificator::Warning; break;
        case Notifier::Error: cls = Notificator::Critical; break;
        }
        (*notificator)->notify(cls, title, text);
    };
    return backend;
}
