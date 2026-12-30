// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_ADDRESSLISTMODEL_H
#define BITCOIN_QT_QUICK_ADDRESSLISTMODEL_H

#include <QtQml/qqmlregistration.h>

#include <QByteArray>
#include <QHash>
#include <QModelIndex>
#include <QObject>
#include <QSortFilterProxyModel>
#include <QString>
#include <QVariant>

class AddressTableModel;

//! One list of the address book for QML: the receiving or the sending entries
//! of the wallet model's address table, searched and sorted. The table is held
//! in memory and follows the wallet's notifications, so nothing here makes a
//! wallet call. GUI thread only. Owned by AddressBookAdapter.
class AddressListModel : public QSortFilterProxyModel
{
    Q_OBJECT
    QML_ANONYMOUS
    Q_PROPERTY(QString filterText READ filterText WRITE setFilterText NOTIFY filterTextChanged)
    Q_PROPERTY(int count READ count NOTIFY countChanged)

public:
    enum Role {
        //! The label as saved, empty for an entry without one.
        LabelRole = Qt::UserRole + 1,
        AddressRole,
        //! The table's own description of the row, for a screen reader.
        AccessibleTextRole,
    };

    //! Lists the receiving entries if `receiving`, else the sending ones, by
    //! label, ascending. Empty until setSource().
    explicit AddressListModel(bool receiving, QObject* parent);

    //! The table to list; null empties the list. It must outlive the matching
    //! setSource(nullptr).
    void setSource(AddressTableModel* table);

    //! No role but those above has a value.
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    //! The search: an entry is listed if the text is in its label, as the table
    //! shows it, or in its address, without regard to case.
    QString filterText() const { return m_filter_text; }
    void setFilterText(const QString& text);
    //! The entries listed.
    int count() const { return m_count; }

    //! Sorts by the label (column 0) or the address (column 1), without regard
    //! to case; any other column does nothing.
    Q_INVOKABLE void sortBy(int column, bool ascending);
    //! The row that lists `address`, or -1.
    Q_INVOKABLE int rowOf(const QString& address) const;

signals:
    void filterTextChanged();
    void countChanged();

protected:
    bool filterAcceptsRow(int source_row, const QModelIndex& source_parent) const override;

private:
    void updateCount();

    const bool m_receiving;
    QString m_filter_text;
    int m_count{0};
};

#endif // BITCOIN_QT_QUICK_ADDRESSLISTMODEL_H
