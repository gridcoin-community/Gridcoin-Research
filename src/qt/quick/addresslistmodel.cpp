// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/addresslistmodel.h>

#include <qt/addresstablemodel.h>

#include <QAbstractItemModel>

AddressListModel::AddressListModel(bool receiving, QObject* parent)
    : QSortFilterProxyModel(parent), m_receiving(receiving)
{
    setSortCaseSensitivity(Qt::CaseInsensitive);
    setDynamicSortFilter(true);
    connect(this, &QAbstractItemModel::rowsInserted, this, &AddressListModel::updateCount);
    connect(this, &QAbstractItemModel::rowsRemoved, this, &AddressListModel::updateCount);
    connect(this, &QAbstractItemModel::modelReset, this, &AddressListModel::updateCount);
    sortBy(AddressTableModel::Label, true);
}

void AddressListModel::setSource(AddressTableModel* table)
{
    setSourceModel(table);
}

QVariant AddressListModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid()) return QVariant();
    switch (role) {
    case LabelRole:
        // EditRole: the display text of an entry without a label is
        // "(no label)".
        return QSortFilterProxyModel::data(index.siblingAtColumn(AddressTableModel::Label), Qt::EditRole);
    case AddressRole:
        return QSortFilterProxyModel::data(index.siblingAtColumn(AddressTableModel::Address), Qt::EditRole);
    case AccessibleTextRole:
        return QSortFilterProxyModel::data(index.siblingAtColumn(AddressTableModel::Label), Qt::AccessibleTextRole);
    }
    return QVariant();
}

QHash<int, QByteArray> AddressListModel::roleNames() const
{
    return {
        {LabelRole, "label"},
        {AddressRole, "address"},
        {AccessibleTextRole, "accessibleText"},
    };
}

void AddressListModel::setFilterText(const QString& text)
{
    if (text == m_filter_text) return;
    m_filter_text = text;
    invalidateFilter();
    emit filterTextChanged();
}

void AddressListModel::sortBy(int column, bool ascending)
{
    if (column != AddressTableModel::Label && column != AddressTableModel::Address) return;
    sort(column, ascending ? Qt::AscendingOrder : Qt::DescendingOrder);
}

int AddressListModel::rowOf(const QString& address) const
{
    for (int row = 0; row < rowCount(); ++row) {
        if (data(index(row, AddressTableModel::Address), AddressRole).toString() == address) return row;
    }
    return -1;
}

bool AddressListModel::filterAcceptsRow(int source_row, const QModelIndex& source_parent) const
{
    const QAbstractItemModel* table = sourceModel();
    const QModelIndex label = table->index(source_row, AddressTableModel::Label, source_parent);
    const QString& wanted = m_receiving ? AddressTableModel::Receive : AddressTableModel::Send;
    if (label.data(AddressTableModel::TypeRole).toString() != wanted) return false;
    if (m_filter_text.isEmpty()) return true;
    const QModelIndex address = table->index(source_row, AddressTableModel::Address, source_parent);
    return label.data(Qt::DisplayRole).toString().contains(m_filter_text, Qt::CaseInsensitive) ||
           address.data(Qt::DisplayRole).toString().contains(m_filter_text, Qt::CaseInsensitive);
}

void AddressListModel::updateCount()
{
    const int count = rowCount();
    if (count == m_count) return;
    m_count = count;
    emit countChanged();
}
