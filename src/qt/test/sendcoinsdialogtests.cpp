// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/test/sendcoinsdialogtests.h"

#include "qt/bitcoinunits.h"
#include "qt/sendcoinsdialog.h"
#include "qt/sendcoinsentry.h"
#include "qt/walletmodel.h"

#include <QAbstractButton>
#include <QCoreApplication>
#include <QEvent>
#include <QLayout>
#include <QLineEdit>
#include <QList>
#include <QPointer>
#include <QString>

namespace {
const QString ADDRESS_A = QStringLiteral("S9FYyGQK14zzXFnSqPLuXSGREfDjDr2G9s");
const QString ADDRESS_B = QStringLiteral("SBvCq9hD7WtYpRk3mXnJ5fLgZ2aEu8VsQo");
const QString ADDRESS_CHANGE = QStringLiteral("S7rQnXz4HcMd2LwTq8VbYe5GfJk3PaUh6N");
constexpr qint64 FEE_RATE = 100000;

QList<SendCoinsRecipient> MakeRecipients()
{
    SendCoinsRecipient a;
    a.address = ADDRESS_A;
    a.label = QStringLiteral("Alice <b>");
    a.amount = 100000000;

    SendCoinsRecipient b;
    b.address = ADDRESS_B;
    b.amount = 200000000;
    b.fSubtractFeeFromAmount = true;

    return {a, b};
}
} // namespace

void SendCoinsDialogTests::initTestCase()
{
    // SendCoinsDialog processes pending events when it adds a recipient. Drop a quit
    // that an earlier test left queued: delivered there, it would mark the application
    // as quitting for the tests that follow.
    QCoreApplication::removePostedEvents(QCoreApplication::instance(), QEvent::Quit);
}

void SendCoinsDialogTests::confirmationShowsEveryFullAddressAndTheFeeRate()
{
    const QString text = SendCoinsDialog::FormatSendConfirmation(MakeRecipients(), FEE_RATE, QString());

    QVERIFY(text.contains(ADDRESS_A));
    QVERIFY(text.contains(ADDRESS_B));
    QVERIFY(text.contains(QStringLiteral("Alice &lt;b&gt;")));
    QVERIFY(text.contains(BitcoinUnits::formatWithUnit(BitcoinUnits::BTC, FEE_RATE)));
    QVERIFY(text.contains(QStringLiteral("per kB")));
    QVERIFY(!text.contains(QStringLiteral("Change to")));
}

void SendCoinsDialogTests::confirmationShowsACustomChangeAddress()
{
    const QString text = SendCoinsDialog::FormatSendConfirmation(MakeRecipients(), FEE_RATE, ADDRESS_CHANGE);

    QVERIFY(text.contains(QStringLiteral("Change to:")));
    QVERIFY(text.contains(ADDRESS_CHANGE));
    QVERIFY(text.contains(ADDRESS_A));
    QVERIFY(text.contains(ADDRESS_B));
}

void SendCoinsDialogTests::confirmationEscapesMarkupInTheAddresses()
{
    // The text is rich text, so markup in an address or the change address is
    // shown as written rather than rendered.
    QList<SendCoinsRecipient> recipients = MakeRecipients();
    recipients[0].address = QStringLiteral("S9FY<i>recipient</i>");

    const QString text = SendCoinsDialog::FormatSendConfirmation(
        recipients, FEE_RATE, QStringLiteral("S7rQ<img src=x>change"));

    QVERIFY(text.contains(QStringLiteral("S9FY&lt;i&gt;recipient&lt;/i&gt;")));
    QVERIFY(!text.contains(QStringLiteral("<i>recipient")));
    QVERIFY(text.contains(QStringLiteral("S7rQ&lt;img src=x&gt;change")));
    QVERIFY(!text.contains(QStringLiteral("<img")));
}

void SendCoinsDialogTests::clearLeavesOneEmptyRecipient()
{
    // If clear() drops the layout items, only the leak checker reports it.
    SendCoinsDialog dialog;
    for (const SendCoinsRecipient& recipient : MakeRecipients()) {
        dialog.addEntry()->setValue(recipient);
    }

    const auto* const entries = dialog.findChild<QLayout*>(QStringLiteral("entries"));
    QVERIFY(entries);
    QCOMPARE(entries->count(), 3);

    dialog.clear();

    QCOMPARE(entries->count(), 1);
    const QList<SendCoinsEntry*> rows = dialog.findChildren<SendCoinsEntry*>();
    QCOMPARE(rows.size(), 1);

    const auto* const pay_to = rows.first()->findChild<QLineEdit*>(QStringLiteral("payTo"));
    QVERIFY(pay_to);
    QVERIFY(pay_to->text().isEmpty());

    const auto* const remove = rows.first()->findChild<QAbstractButton*>(QStringLiteral("deleteButton"));
    QVERIFY(remove);
    QVERIFY(!remove->isEnabled());
}

void SendCoinsDialogTests::removedRecipientOutlivesTheClick()
{
    SendCoinsDialog dialog;
    dialog.addEntry();

    const auto* const entries = dialog.findChild<QLayout*>(QStringLiteral("entries"));
    QVERIFY(entries);
    QCOMPARE(entries->count(), 2);

    const QPointer<SendCoinsEntry> removed = qobject_cast<SendCoinsEntry*>(entries->itemAt(0)->widget());
    QVERIFY(removed);
    auto* const button = removed->findChild<QAbstractButton*>(QStringLiteral("deleteButton"));
    QVERIFY(button);
    QVERIFY(button->isEnabled());

    button->click();

    // Deleting the entry in the click would free the button while it handles it.
    QVERIFY(removed);
    QVERIFY(removed->isHidden());
    QCOMPARE(entries->count(), 1);

    // The recipient that is left cannot be removed.
    const auto* const last = entries->itemAt(0)->widget()->findChild<QAbstractButton*>(QStringLiteral("deleteButton"));
    QVERIFY(last);
    QVERIFY(!last->isEnabled());

    QCoreApplication::sendPostedEvents(removed, QEvent::DeferredDelete);
    QVERIFY(!removed);
}
