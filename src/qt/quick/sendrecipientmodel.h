// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_SENDRECIPIENTMODEL_H
#define BITCOIN_QT_QUICK_SENDRECIPIENTMODEL_H

#include <qt/walletmodel.h>

#include <QAbstractListModel>
#include <QByteArray>
#include <QHash>
#include <QList>
#include <QModelIndex>
#include <QString>
#include <QVariant>

//! The send page's rows: a SendCoinsRecipient each, with the amount's text and
//! the marks send() puts on an invalid address or amount, until it is edited.
//! There is always at least one row. SendAdapter is its one writer; QML reads
//! it through the roles.
class SendRecipientModel : public QAbstractListModel
{
    Q_OBJECT

public:
    enum Role {
        RecipientRole = Qt::UserRole + 1,
        LabelRole,
        //! The amount in halfords (qint64).
        AmountRole,
        AmountTextRole,
        MessageRole,
        SubtractFeeRole,
        AddressValidRole,
        AmountValidRole,
    };

    //! One row.
    struct Row {
        SendCoinsRecipient recipient;
        QString amount_text;
        //! The label is the user's or a URI's, not one filled in from the
        //! address book. No role.
        bool label_typed{false};
        bool address_valid{true};
        bool amount_valid{true};
    };

    explicit SendRecipientModel(QObject* parent = nullptr);

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    // For SendAdapter, the one writer. Each emits the model's change signals.

    const Row& row(int row) const { return m_rows.at(row); }
    const QList<Row>& rows() const { return m_rows; }
    //! Replaces the row at `row` (a valid row) and reports `roles` as changed:
    //! a page's field takes its stored value again for a role named here, and
    //! keeps a text not committed yet for any other.
    void setRow(int row, const Row& value, const QList<int>& roles);
    //! Appends `value`.
    void appendRow(const Row& value);
    //! Removes the row at `row` (a valid row, not the last one left).
    void removeRowAt(int row);
    //! Leaves one empty row.
    void reset();

private:
    QList<Row> m_rows;
};

#endif // BITCOIN_QT_QUICK_SENDRECIPIENTMODEL_H
