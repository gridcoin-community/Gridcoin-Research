// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/historyexport.h>

#include <qt/bitcoinunits.h>
#include <qt/transactiontablemodel.h>

#include <QCoreApplication>
#include <QDateTime>
#include <QFileInfo>
#include <QIODevice>
#include <QSaveFile>
#include <QStringList>
#include <QTextStream>
#include <QVariant>

namespace {

void WriteLine(QTextStream& out, const QStringList& values)
{
    for (int i = 0; i < values.size(); ++i) {
        if (i > 0) out << ',';
        QString value = values.at(i);
        out << '"' << value.replace(QLatin1Char('"'), QStringLiteral("\"\"")) << '"';
    }
    out << '\n';
}

} // namespace

bool WriteHistoryCsv(const QString& path, const std::vector<TransactionRecord>& records, int display_unit, bool replace)
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) return false;
    QTextStream out(&file);

    WriteLine(out, {
        QCoreApplication::translate("TransactionView", "Confirmed"),
        QCoreApplication::translate("TransactionView", "Date"),
        QCoreApplication::translate("TransactionView", "Type"),
        QCoreApplication::translate("TransactionView", "Label"),
        QCoreApplication::translate("TransactionView", "Address"),
        QCoreApplication::translate("TransactionView", "Amount"),
        QCoreApplication::translate("TransactionView", "ID"),
    });
    for (const TransactionRecord& record : records) {
        WriteLine(out, {
            // QVariant's own texts, which CSVModelWriter writes.
            QVariant(record.status.countsForBalance).toString(),
            QVariant(QDateTime::fromSecsSinceEpoch(record.time)).toString(),
            TransactionTableModel::formatTxType(&record),
            QString::fromStdString(record.label),
            QString::fromStdString(record.address),
            BitcoinUnits::format(display_unit, record.credit + record.debit),
            QString::fromStdString(record.getTxID()),
        });
    }
    out.flush();
    // One that came since the caller looked. `file` then drops what was written.
    if (!replace && QFileInfo::exists(path)) return false;
    return out.status() == QTextStream::Ok && file.commit();
}
