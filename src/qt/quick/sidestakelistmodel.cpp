// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/sidestakelistmodel.h>

#include <qt/quick/settingsadapter.h>
#include <qt/sidestaketablemodel.h>

#include <QCoreApplication>

SideStakeListModel::SideStakeListModel(SettingsAdapter& settings)
    : QAbstractListModel(nullptr),
      m_settings(settings)
{
}

void SideStakeListModel::attach(SideStakeTableModel* table)
{
    detach();
    if (!table) return;
    // Every change of the table's rows (a refresh, a sort, a command's
    // refetch) is a layout change there; a reset here is the simplest exact
    // copy of it.
    m_about_to_change = connect(table, &QAbstractItemModel::layoutAboutToBeChanged, this,
                                [this] { beginResetModel(); });
    m_changed = connect(table, &QAbstractItemModel::layoutChanged, this, [this] { endResetModel(); });
    beginResetModel();
    m_table = table;
    endResetModel();
    m_table->refresh();
}

void SideStakeListModel::detach()
{
    if (!m_table) return;
    disconnect(m_about_to_change);
    disconnect(m_changed);
    beginResetModel();
    m_table = nullptr;
    endResetModel();
}

int SideStakeListModel::rowCount(const QModelIndex& parent) const
{
    if (parent.isValid() || !m_table) return 0;
    return m_table->rowCount(QModelIndex());
}

QVariant SideStakeListModel::data(const QModelIndex& index, int role) const
{
    if (!m_table || !index.isValid() || index.row() < 0 || index.row() >= rowCount()) return QVariant();
    const int row = index.row();
    const auto cell = [this, row](SideStakeTableModel::ColumnIndex column, int cell_role) {
        return m_table->data(m_table->index(row, column, QModelIndex()), cell_role);
    };
    switch (role) {
    case AddressRole:
        return cell(SideStakeTableModel::Address, Qt::DisplayRole);
    case AllocationTextRole:
        return cell(SideStakeTableModel::Allocation, Qt::DisplayRole);
    case AllocationRole:
        return cell(SideStakeTableModel::Allocation, Qt::EditRole).toString().toDouble();
    case DescriptionRole:
        return cell(SideStakeTableModel::Description, Qt::DisplayRole);
    case StatusRole:
        return cell(SideStakeTableModel::Status, Qt::DisplayRole);
    case MandatoryRole:
        return m_table->isMandatory(row);
    case EditableRole:
        return !m_table->isMandatory(row);
    default:
        return QVariant();
    }
}

QHash<int, QByteArray> SideStakeListModel::roleNames() const
{
    return {
        {AddressRole, "address"},
        {AllocationTextRole, "allocationText"},
        {AllocationRole, "allocation"},
        {DescriptionRole, "description"},
        {StatusRole, "status"},
        {MandatoryRole, "mandatory"},
        {EditableRole, "editable"},
    };
}

bool SideStakeListModel::add(const QString& address, const QString& allocation, const QString& description)
{
    if (!m_table || m_settings.saving()) return false;
    return run([this, address, allocation, description](QString& error) {
        if (m_table->addRow(address, allocation, description).isEmpty()) {
            error = editStatusText(address);
            return false;
        }
        emit added();
        return true;
    });
}

bool SideStakeListModel::edit(int row, const QString& allocation, const QString& description)
{
    if (!m_table || m_settings.saving() || row < 0 || row >= rowCount()) return false;
    if (m_table->isMandatory(row)) {
        refuseMandatory();
        return false;
    }
    return run([this, address = rowAddress(row), allocation, description](QString& error) {
        const int current = localRow(address);
        if (current < 0) {
            error = SettingsAdapter::notSavedText();
            return false;
        }
        // EditSideStakeDialog::saveCurrentRow's order: the description is set
        // only when the allocation step answered OK or no change. Repeated
        // after the passphrase, a stored allocation answers no change.
        const auto accepted = [this] {
            const SideStakeTableModel::EditStatus status = m_table->getEditStatus();
            return status == SideStakeTableModel::OK || status == SideStakeTableModel::NO_CHANGES;
        };
        m_table->setData(m_table->index(current, SideStakeTableModel::Allocation, QModelIndex()), allocation,
                         Qt::EditRole);
        if (accepted()) {
            // A stored allocation reads the rows again, and another writer may
            // have moved this one.
            const int again = localRow(address);
            if (again < 0) {
                error = SettingsAdapter::notSavedText();
                return false;
            }
            m_table->setData(m_table->index(again, SideStakeTableModel::Description, QModelIndex()), description,
                             Qt::EditRole);
            if (accepted()) return true;
        }
        error = editStatusText(address);
        return false;
    });
}

bool SideStakeListModel::remove(int row)
{
    if (!m_table || m_settings.saving() || row < 0 || row >= rowCount()) return false;
    if (m_table->isMandatory(row)) {
        refuseMandatory();
        return false;
    }
    return run([this, address = rowAddress(row)](QString& error) {
        const int current = localRow(address);
        if (current < 0) {
            // Not proof of a delete: the node leaves local sidestakes out of
            // the list while side staking is off.
            error = SettingsAdapter::notSavedText();
            return false;
        }
        if (m_table->removeRows(current, 1)) return true;
        // As the Options dialog, which shows a refused delete only when it
        // needed the wallet passphrase.
        if (m_table->getEditStatus() == SideStakeTableModel::ELEVATION_REQUIRED) error = editStatusText(address);
        return false;
    });
}

bool SideStakeListModel::run(const Command& command)
{
    QString error;
    bool stored = false;
    if (!m_settings.guardCall([&] { stored = command(error); })) {
        setLastError(QString());
        return false;
    }
    if (!stored && m_table->getEditStatus() == SideStakeTableModel::ELEVATION_REQUIRED) {
        // The refusal's text is kept for a cancelled prompt: a refresh
        // meanwhile resets the table's status.
        const bool asked = m_settings.requestWallet(
            [this, command] {
                // The gate asks once: a second refusal is only told.
                QString repeat_error;
                command(repeat_error);
                setLastError(repeat_error);
            },
            [this, error] { setLastError(error); });
        error = asked ? QString() : SettingsAdapter::walletBusyText();
    }
    setLastError(error);
    return stored;
}

int SideStakeListModel::localRow(const QString& address) const
{
    for (int row = 0; row < rowCount(); ++row) {
        if (!m_table->isMandatory(row) && rowAddress(row) == address) return row;
    }
    return -1;
}

QString SideStakeListModel::rowAddress(int row) const
{
    return m_table->data(m_table->index(row, SideStakeTableModel::Address, QModelIndex()), Qt::EditRole).toString();
}

void SideStakeListModel::refresh()
{
    if (m_table) m_settings.guardCall([this] { m_table->refresh(); });
}

void SideStakeListModel::setLastError(const QString& text)
{
    if (m_last_error == text) return;
    m_last_error = text;
    emit lastErrorChanged();
}

QString SideStakeListModel::editStatusText(const QString& address) const
{
    // EditSideStakeDialog::accept's texts.
    switch (m_table->getEditStatus()) {
    case SideStakeTableModel::INVALID_ADDRESS:
        return QCoreApplication::translate("EditSideStakeDialog", "The entered address \"%1\" is not "
                                                                  "a valid Gridcoin address.")
            .arg(address);
    case SideStakeTableModel::DUPLICATE_ADDRESS:
        return QCoreApplication::translate("EditSideStakeDialog", "The entered address \"%1\" already "
                                                                  "has a local sidestake entry.")
            .arg(address);
    case SideStakeTableModel::INVALID_ALLOCATION:
        return QCoreApplication::translate("EditSideStakeDialog",
                                           "The entered allocation is not valid. Check to make sure that the "
                                           "allocation is greater than zero and when added to the other "
                                           "allocations totals less than 100.");
    case SideStakeTableModel::INVALID_DESCRIPTION:
        return QCoreApplication::translate("EditSideStakeDialog",
                                           "The entered description is not valid. Check to make sure that the "
                                           "description only contains letters, numbers, spaces, periods, or "
                                           "underscores.");
    case SideStakeTableModel::ELEVATION_REQUIRED:
        return QCoreApplication::translate("EditSideStakeDialog", "Changing side stakes needs your wallet passphrase. "
                                                                  "The change was not saved.");
    case SideStakeTableModel::OK:
    case SideStakeTableModel::NO_CHANGES:
        break;
    }
    return QString();
}

void SideStakeListModel::refuseMandatory()
{
    setLastError(QCoreApplication::translate("OptionsDialog", "A mandatory sidestake cannot be edited or deleted."));
}
