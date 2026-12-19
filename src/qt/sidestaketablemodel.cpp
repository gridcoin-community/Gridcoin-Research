// Copyright (c) 2014-2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/sidestaketablemodel.h>
#include <qt/addresstablemodel.h>
#include <qt/optionsmodel.h>

#include <interfaces/handler.h>
#include <interfaces/sidestake.h>

#include <QDateTime>
#include <QMetaObject>

#include <algorithm>
#include <cassert>
#include <functional>
#include <utility>

namespace {

//! Sorts the unified table's value rows. Address sorts by the encoded address
//! string (what the column displays); Status by the precomputed sort key
//! (mandatory statuses first, local statuses shifted above them).
class SideStakeLessThan
{
public:
    SideStakeLessThan(int column, Qt::SortOrder order,
                      std::function<QString(const QString&)> label_lookup = {})
        : m_column(column)
        , m_order(order)
        , m_label_lookup(std::move(label_lookup))
    {}

    bool operator()(const interfaces::SideStakeEntry& left,
                    const interfaces::SideStakeEntry& right) const
    {
        const interfaces::SideStakeEntry* pLeft = &left;
        const interfaces::SideStakeEntry* pRight = &right;

        if (m_order == Qt::DescendingOrder) {
            std::swap(pLeft, pRight);
        }

        switch (static_cast<SideStakeTableModel::ColumnIndex>(m_column)) {
        case SideStakeTableModel::Address:
            return pLeft->address < pRight->address;
        case SideStakeTableModel::Allocation:
            return pLeft->allocation_percent < pRight->allocation_percent;
        case SideStakeTableModel::Description:
            return pLeft->description < pRight->description;
        case SideStakeTableModel::Status:
            return pLeft->status_sort_key < pRight->status_sort_key;
        case SideStakeTableModel::Remainder:
            return pLeft->is_remainder < pRight->is_remainder;
        case SideStakeTableModel::StartDate:
            return pLeft->start_time < pRight->start_time;
        case SideStakeTableModel::EndDate:
            return pLeft->end_time < pRight->end_time;
        case SideStakeTableModel::Label:
        {
            // Labels live in the address book, so the sort resolves the
            // same text the cells render; with no wallet attached every
            // label is empty and the stable sort keeps the prior order.
            const QString left_label = m_label_lookup
                ? m_label_lookup(QString::fromStdString(pLeft->address))
                : QString();
            const QString right_label = m_label_lookup
                ? m_label_lookup(QString::fromStdString(pRight->address))
                : QString();
            return left_label < right_label;
        }
        } // no default case, so the compiler can warn about missing cases

        assert(false);
        return false;
    }

private:
    int m_column;
    Qt::SortOrder m_order;
    std::function<QString(const QString&)> m_label_lookup;
};

//! Map the interface edit status onto the model's public EditStatus enum
//! (OptionsDialog inspects the latter).
SideStakeTableModel::EditStatus MapEditStatus(interfaces::SideStakeEditStatus status)
{
    switch (status) {
    case interfaces::SideStakeEditStatus::OK:                  return SideStakeTableModel::OK;
    case interfaces::SideStakeEditStatus::NO_CHANGES:          return SideStakeTableModel::NO_CHANGES;
    case interfaces::SideStakeEditStatus::INVALID_ADDRESS:     return SideStakeTableModel::INVALID_ADDRESS;
    case interfaces::SideStakeEditStatus::DUPLICATE_ADDRESS:   return SideStakeTableModel::DUPLICATE_ADDRESS;
    case interfaces::SideStakeEditStatus::INVALID_ALLOCATION:  return SideStakeTableModel::INVALID_ALLOCATION;
    case interfaces::SideStakeEditStatus::INVALID_DESCRIPTION: return SideStakeTableModel::INVALID_DESCRIPTION;
    case interfaces::SideStakeEditStatus::ELEVATION_REQUIRED:  return SideStakeTableModel::ELEVATION_REQUIRED;
    case interfaces::SideStakeEditStatus::INVALID_WINDOW:        return SideStakeTableModel::INVALID_WINDOW;
    case interfaces::SideStakeEditStatus::DUPLICATE_REMAINDER:   return SideStakeTableModel::DUPLICATE_REMAINDER;
    }

    assert(false);
    return SideStakeTableModel::OK;
}

//! Dual-time presentation (the accounting requirement): the window columns
//! render local time in the cell and carry the same instant in UTC as a
//! tooltip. Storage is UTC epoch seconds only (interfaces/sidestake.h).
QString FormatLocalDateTime(int64_t epoch)
{
    return QDateTime::fromSecsSinceEpoch(epoch).toString("yyyy-MM-dd HH:mm");
}

QString FormatUtcDateTime(int64_t epoch)
{
    return QDateTime::fromSecsSinceEpoch(epoch).toUTC().toString("yyyy-MM-dd HH:mm 'UTC'");
}

//! Run one side-stake command, and once more when the node refused it for want
//! of the wallet passphrase and \p options got a Settings capability for it.
template <typename Edit>
interfaces::SideStakeEditResult RunEdit(OptionsModel* options, Edit&& edit)
{
    interfaces::SideStakeEditResult result = edit();

    if (result.status == interfaces::SideStakeEditStatus::ELEVATION_REQUIRED
            && options != nullptr && options->elevateSettingsAfterRefusal()) {
        result = edit();
    }

    return result;
}

} // anonymous namespace

//! Holds the cached value-row snapshot and the current sort, sourced entirely
//! from interfaces::SideStakeManager (no core types).
class SideStakeTablePriv
{
public:
    std::vector<interfaces::SideStakeEntry> m_cached_sidestakes;
    int m_sort_column{-1};
    Qt::SortOrder m_sort_order{Qt::AscendingOrder};
    std::function<QString(const QString&)> m_label_lookup;

    void setEntries(std::vector<interfaces::SideStakeEntry> entries)
    {
        m_cached_sidestakes = std::move(entries);
        applySort();
    }

    void applySort()
    {
        if (m_sort_column >= 0) {
            std::stable_sort(m_cached_sidestakes.begin(), m_cached_sidestakes.end(),
                             SideStakeLessThan(m_sort_column, m_sort_order,
                                                 m_label_lookup));
        }
    }

    int size() const
    {
        return static_cast<int>(m_cached_sidestakes.size());
    }

    const interfaces::SideStakeEntry* at(int idx) const
    {
        if (idx >= 0 && idx < size()) {
            return &m_cached_sidestakes[idx];
        }

        return nullptr;
    }
};

SideStakeTableModel::SideStakeTableModel(interfaces::SideStakeManager& sidestake_manager, OptionsModel* parent)
    : QAbstractTableModel(parent)
    , m_edit_status(OK)
    , m_sidestake_manager(sidestake_manager)
    , m_options_model(parent)
    , m_local_revision_high_water(0)
{
    m_columns << tr("Address")
              << tr("Allocation")
              << tr("Description")
              << tr("Status")
              << tr("Remainder")
              << tr("Start Date")
              << tr("End Date")
              << tr("Label");
    m_priv.reset(new SideStakeTablePriv());

    subscribeToCoreSignals();

    // Deliberately do NOT refresh() here. This model is constructed early in
    // main() (via OptionsModel), before SelectParams(gArgs.GetChainName()) and
    // before the sidestake registry is loaded during node init. Because entries()
    // returns value rows with the address already encoded (EncodeDestination uses
    // the active chain params), an initial refresh under the provisional MAIN
    // params could cache mainnet-prefixed strings on testnet/regtest. The model
    // is empty until its first refresh, which happens when OptionsDialog binds it
    // (OptionsDialog::setModel -> refresh()) — well after final chain selection
    // and registry load. The registry is empty at construction anyway, so nothing
    // is lost by deferring.
}

SideStakeTableModel::~SideStakeTableModel()
{
    unsubscribeFromCoreSignals();
}

void SideStakeTableModel::setAddressTableModel(AddressTableModel* address_table_model)
{
    // Replace any previous attachment: the old wallet's address model dies
    // with the wallet, and its signal must not stay connected here.
    if (m_address_book_connection) {
        disconnect(m_address_book_connection);
        m_address_book_connection = QMetaObject::Connection();
    }

    m_address_table_model = address_table_model;

    // The Label column's sort resolves through the same read the cells
    // use, and clears with the wallet.
    m_priv->m_label_lookup = address_table_model
        ? [this](const QString &address) -> QString {
              return m_address_table_model
                  ? m_address_table_model->labelForAddress(address)
                  : QString();
          }
        : std::function<QString(const QString&)>();

    if (address_table_model) {
        // An address book edit repaints the Label column; the cells read the
        // label live, so only the view's update needs firing.
        m_address_book_connection = connect(
            address_table_model, &QAbstractItemModel::dataChanged, this, [this] {
                if (m_address_table_model && m_priv->size() > 0) {
                    emit dataChanged(index(0, Label, QModelIndex()),
                                     index(m_priv->size() - 1, Label, QModelIndex()),
                                     {Qt::DisplayRole});
                }
            });
    }
}

int SideStakeTableModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return m_priv->size();
}

int SideStakeTableModel::columnCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return m_columns.length();
}

QVariant SideStakeTableModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid()) {
        return QVariant();
    }

    const interfaces::SideStakeEntry* rec = m_priv->at(index.row());

    if (!rec) {
        return QVariant();
    }

    const auto column = static_cast<ColumnIndex>(index.column());
    if (role == Qt::DisplayRole) {
        switch (column) {
        case Address:
            return QString::fromStdString(rec->address);
        case Allocation:
            if (rec->is_remainder) {
                // A remainder rule has no stored percentage; say what it does.
                return tr("remaining");
            }
            return QString().setNum(rec->allocation_percent, 'f', 2) + QString("\%");
        case Description:
            return QString::fromStdString(rec->description);
        case Status:
            return QString::fromStdString(rec->status);
        case Remainder:
            return rec->is_remainder ? tr("yes") : QString();
        case StartDate:
            return rec->start_time != 0 ? FormatLocalDateTime(rec->start_time) : QString();
        case EndDate:
            return rec->end_time != 0 ? FormatLocalDateTime(rec->end_time) : QString();
        case Label:
            // The label is the address book's, read through the wallet's
            // address table model. An empty string (no label yet, or no
            // wallet attached) renders blank, like the optional date columns.
            return m_address_table_model
                ? m_address_table_model->labelForAddress(QString::fromStdString(rec->address))
                : QString();
        } // no default case, so the compiler can warn about missing cases
        assert(false);
    } else if (role == Qt::EditRole) {
        switch (column) {
        case Address:
            return QString::fromStdString(rec->address);
        case Allocation:
            return QString().setNum(rec->allocation_percent, 'f', 2);
        case Description:
            return QString::fromStdString(rec->description);
        case Status:
            return QString::fromStdString(rec->status);
        case Remainder:
            return rec->is_remainder;
        case StartDate:
            return QVariant(static_cast<qint64>(rec->start_time));
        case EndDate:
            return QVariant(static_cast<qint64>(rec->end_time));
        case Label:
            return m_address_table_model
                ? m_address_table_model->labelForAddress(QString::fromStdString(rec->address))
                : QString();
        } // no default case, so the compiler can warn about missing cases
    } else if (role == Qt::ToolTipRole) {
        // The other half of the dual-time presentation: the cell shows local
        // time, the tooltip the same instant in UTC. An unconstrained side
        // says what the stored 0 means.
        switch (column) {
        case StartDate:
            return rec->start_time != 0 ? FormatUtcDateTime(rec->start_time) : tr("from creation");
        case EndDate:
            return rec->end_time != 0 ? FormatUtcDateTime(rec->end_time) : tr("in perpetuity");
        default:
            return QVariant();
        }
    } else if (role == Qt::TextAlignmentRole) {
        switch (column) {
        case Address:
            return QVariant(Qt::AlignLeft | Qt::AlignVCenter);
        case Allocation:
            return QVariant(Qt::AlignRight | Qt::AlignVCenter);
        case Description:
            return QVariant(Qt::AlignLeft | Qt::AlignVCenter);
        case Status:
            return QVariant(Qt::AlignCenter | Qt::AlignVCenter);
        default:
            return QVariant();
        }
    }

    return QVariant();
}

bool SideStakeTableModel::setData(const QModelIndex &index, const QVariant &value, int role)
{
    if (!index.isValid()) {
        return false;
    }

    if (role != Qt::EditRole) {
        return false;
    }

    const interfaces::SideStakeEntry* rec = m_priv->at(index.row());

    if (!rec) {
        return false;
    }

    // Copy the address before any mutation, which invalidates rec via refetch.
    const std::string address = rec->address;

    m_edit_status = OK;

    switch (index.column())
    {
    case Address:
    {
        // The address of a sidestake entry is not editable.
        return false;
    }
    case Allocation:
    {
        bool parse_ok = false;
        const double allocation_percent = value.toDouble(&parse_ok);

        if (!parse_ok) {
            m_edit_status = INVALID_ALLOCATION;
            return false;
        }

        const interfaces::SideStakeEditResult result = RunEdit(m_options_model, [&] {
            return m_sidestake_manager.setAllocation(address, allocation_percent);
        });

        m_edit_status = MapEditStatus(result.status);

        if (result.status != interfaces::SideStakeEditStatus::OK) {
            return false;
        }

        m_local_revision_high_water = std::max(m_local_revision_high_water, result.local_revision);

        break;
    }
    case Description:
    {
        const interfaces::SideStakeEditResult result = RunEdit(m_options_model, [&] {
            return m_sidestake_manager.setDescription(address, value.toString().toStdString());
        });

        m_edit_status = MapEditStatus(result.status);

        if (result.status != interfaces::SideStakeEditStatus::OK) {
            return false;
        }

        m_local_revision_high_water = std::max(m_local_revision_high_water, result.local_revision);

        break;
    }
    case Status:
        // Status is not editable
        return false;
    case Label:
    {
        // The rule never stores a label: one source of truth (issue #3622).
        // Write through the wallet's address table model, which owns the
        // address book's edit path, and repaint this cell from its new value.
        if (!m_address_table_model) {
            return false;
        }

        const QString rule_address = QString::fromStdString(address);

        if (m_address_table_model->lookupAddress(rule_address) >= 0) {
            const QModelIndex label_index =
                m_address_table_model->index(m_address_table_model->lookupAddress(rule_address),
                                             AddressTableModel::Label, QModelIndex());
            if (!m_address_table_model->setData(label_index, value, Qt::EditRole)) {
                return false;
            }
        } else if (m_address_table_model->addRow(AddressTableModel::Send, value.toString(), rule_address).isEmpty()) {
            return false;
        }

        emit dataChanged(index, index, {Qt::DisplayRole});
        return true;
    }
    case Remainder:
    {
        const interfaces::SideStakeEditResult result = RunEdit(m_options_model, [&] {
            return m_sidestake_manager.setRemainder(address, value.toBool());
        });

        m_edit_status = MapEditStatus(result.status);

        if (result.status != interfaces::SideStakeEditStatus::OK) {
            return false;
        }

        m_local_revision_high_water = std::max(m_local_revision_high_water, result.local_revision);

        break;
    }
    case StartDate:
    case EndDate:
    {
        bool parse_ok = false;
        const int64_t epoch = value.toLongLong(&parse_ok);

        if (!parse_ok || epoch < 0) {
            m_edit_status = INVALID_WINDOW;
            return false;
        }

        const bool is_start = (index.column() == StartDate);

        const interfaces::SideStakeEditResult result = RunEdit(m_options_model, [&] {
            return is_start ? m_sidestake_manager.setStartDate(address, epoch)
                            : m_sidestake_manager.setEndDate(address, epoch);
        });

        m_edit_status = MapEditStatus(result.status);

        if (result.status != interfaces::SideStakeEditStatus::OK) {
            return false;
        }

        m_local_revision_high_water = std::max(m_local_revision_high_water, result.local_revision);

        break;
    }
    }

    updateSideStakeTableModel();

    return true;
}

QVariant SideStakeTableModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if(orientation == Qt::Horizontal)
    {
        if(role == Qt::DisplayRole && section < m_columns.size())
        {
            return m_columns[section];
        }
    }
    return QVariant();
}

Qt::ItemFlags SideStakeTableModel::flags(const QModelIndex &index) const
{
    if (!index.isValid()) {
        return Qt::NoItemFlags;
    }

    const interfaces::SideStakeEntry* rec = m_priv->at(index.row());

    if (!rec) {
        return Qt::NoItemFlags;
    }

    Qt::ItemFlags retval = Qt::ItemIsSelectable | Qt::ItemIsEnabled;

    if (!rec->is_mandatory &&
        (index.column() == Allocation || index.column() == Description || index.column() == Label)) {
        retval |= Qt::ItemIsEditable;
    }

    return retval;
}

QModelIndex SideStakeTableModel::index(int row, int column, const QModelIndex &parent) const
{
    Q_UNUSED(parent);

    if (m_priv->at(row)) {
        return createIndex(row, column);
    }

    return QModelIndex();
}

int SideStakeTableModel::rowForAddress(const QString &address) const
{
    const auto& entries = m_priv->m_cached_sidestakes;

    for (int row = 0; row < static_cast<int>(entries.size()); ++row) {
        if (QString::fromStdString(entries[row].address) == address) {
            return row;
        }
    }

    return -1;
}

QString SideStakeTableModel::addRow(const QString &address, const QString &allocation, const QString description,
                                    bool remainder, int64_t start_time, int64_t end_time)
{
    m_edit_status = OK;

    // A reversed window is refused here, before touching the node: addLocal
    // carries no window params, so the node could only reject it on a
    // follow-up command once the row already existed.
    if (start_time != 0 && end_time != 0 && end_time < start_time) {
        m_edit_status = INVALID_WINDOW;
        return QString();
    }

    // Parse the allocation (percent) GUI-side; the node validates address,
    // duplicate, allocation total and description. A remainder rule stores no
    // percentage, so the field is not parsed and the add takes 0.0.
    double allocation_percent = 0.0;

    if (!remainder) {
        bool parse_ok = false;
        allocation_percent = allocation.toDouble(&parse_ok);

        if (!parse_ok) {
            m_edit_status = INVALID_ALLOCATION;
            return QString();
        }
    }

    // A second remainder is refused here, from the snapshot at hand: the add
    // must not create a half-configured row on its way to a refusal it could
    // already see. The registry check stays authoritative — a racing edit may
    // have moved the remainder since this cache refreshed — but no GUI path
    // leaves an orphan behind for it.
    if (remainder) {
        for (const interfaces::SideStakeEntry& entry : m_priv->m_cached_sidestakes) {
            if (entry.is_remainder && !entry.is_mandatory) {
                m_edit_status = DUPLICATE_REMAINDER;
                return QString();
            }
        }
    }

    const interfaces::SideStakeEditResult result = RunEdit(m_options_model, [&] {
        return m_sidestake_manager.addLocal(address.toStdString(), allocation_percent, description.toStdString());
    });

    m_edit_status = MapEditStatus(result.status);

    if (result.status != interfaces::SideStakeEditStatus::OK) {
        return QString();
    }

    m_local_revision_high_water = std::max(m_local_revision_high_water, result.local_revision);

    // addLocal carries no remainder/window params by design, so apply them to
    // the encoded address the add returned, in the dialog's command order.
    // NO_CHANGES counts as done. On a refusal the row just added is deleted
    // again: a half-configured rule the user never asked for is worse than a
    // clean failure, and this approximates the atomicity the node's lock gives
    // a single command. The reported failure stays the follow-up's own status;
    // if even the rollback is refused the row stays, and the versioned
    // RwSettingsUpdated notification keeps the table honest about it.
    const std::string added_address = result.address;

    auto roll_back_add = [&] {
        // The refresh below resets the edit status to OK; capture the
        // follow-up's refusal first so the caller still reports why the add
        // failed instead of falling into the silent unknown-reason path.
        const EditStatus refused = m_edit_status;
        RunEdit(m_options_model, [&] { return m_sidestake_manager.deleteLocal(added_address); });
        updateSideStakeTableModel();
        m_edit_status = refused;
    };

    auto follow_up = [&](auto&& command) -> bool {
        const interfaces::SideStakeEditResult follow = RunEdit(m_options_model, command);

        if (follow.status != interfaces::SideStakeEditStatus::OK
                && follow.status != interfaces::SideStakeEditStatus::NO_CHANGES) {
            m_edit_status = MapEditStatus(follow.status);
            return false;
        }

        m_local_revision_high_water = std::max(m_local_revision_high_water, follow.local_revision);
        return true;
    };

    if (remainder
            && !follow_up([&] { return m_sidestake_manager.setRemainder(added_address, true); })) {
        roll_back_add();
        return QString();
    }

    if (start_time != 0
            && !follow_up([&] { return m_sidestake_manager.setStartDate(added_address, start_time); })) {
        roll_back_add();
        return QString();
    }

    if (end_time != 0
            && !follow_up([&] { return m_sidestake_manager.setEndDate(added_address, end_time); })) {
        roll_back_add();
        return QString();
    }

    updateSideStakeTableModel();

    return QString::fromStdString(added_address);
}

bool SideStakeTableModel::removeRows(int row, int count, const QModelIndex &parent)
{
    Q_UNUSED(parent);

    const interfaces::SideStakeEntry* rec = m_priv->at(row);

    if (count != 1 || !rec || rec->is_mandatory)
    {
        // Can only remove one row at a time, and cannot remove rows not in model.
        // Also refuse to remove mandatory sidestakes.
        return false;
    }

    // Copied: a refetch while the passphrase is asked for would invalidate rec.
    const std::string address = rec->address;

    const interfaces::SideStakeEditResult result = RunEdit(m_options_model, [&] {
        return m_sidestake_manager.deleteLocal(address);
    });

    // OptionsDialog tells the user when the delete needed the passphrase.
    m_edit_status = MapEditStatus(result.status);

    if (result.status != interfaces::SideStakeEditStatus::OK) {
        return false;
    }

    m_local_revision_high_water = std::max(m_local_revision_high_water, result.local_revision);

    updateSideStakeTableModel();

    return true;
}

SideStakeTableModel::EditStatus SideStakeTableModel::getEditStatus() const
{
    return m_edit_status;
}

bool SideStakeTableModel::isMandatory(int row) const
{
    const interfaces::SideStakeEntry* rec = m_priv->at(row);
    return rec && rec->is_mandatory;
}

void SideStakeTableModel::refresh()
{
    Q_EMIT layoutAboutToBeChanged();

    interfaces::SideStakeSnapshot snapshot = m_sidestake_manager.entries();

    m_local_revision_high_water = std::max(m_local_revision_high_water, snapshot.local_revision);

    m_priv->setEntries(std::move(snapshot.entries));

    m_edit_status = OK;

    Q_EMIT layoutChanged();
}

void SideStakeTableModel::sort(int column, Qt::SortOrder order)
{
    // Re-sort the cached rows without refetching from the node.
    Q_EMIT layoutAboutToBeChanged();

    m_priv->m_sort_column = column;
    m_priv->m_sort_order = order;
    m_priv->applySort();

    Q_EMIT layoutChanged();
}

void SideStakeTableModel::updateSideStakeTableModel()
{
    refresh();

    emit updateSideStakeTableModelSig();
}

void SideStakeTableModel::localSideStakeUpdated()
{
    // Read the revision fresh here (not at notification time): this slot runs on
    // the GUI thread after the whole synchronous RwSettingsUpdated emission,
    // including the node's own reload slot, has completed — so it reflects the
    // reload regardless of slot order. Drop stale/coalesced notifications,
    // including the one echoing our own just-applied write (design §4.4);
    // refresh() then advances the high-water mark to the refetched revision.
    if (m_sidestake_manager.localRevision() <= m_local_revision_high_water) {
        return;
    }

    updateSideStakeTableModel();
}

void SideStakeTableModel::mandatorySideStakeChanged()
{
    // Mandatory (contract) changes are rare and carry no revision; always refetch
    // the unified table.
    updateSideStakeTableModel();
}

void SideStakeTableModel::subscribeToCoreSignals()
{
    // Retain the handlers so they are severed in unsubscribeFromCoreSignals()
    // (from ~SideStakeTableModel); each callback captures `this` and a signal
    // firing after this object is gone would otherwise invoke a slot on freed
    // memory. The callbacks only marshal to the GUI thread (issue #3129).
    m_rw_settings_handler = m_sidestake_manager.handleRwSettingsUpdated(m_notify_lifetime.guard(
        [this]() {
            QMetaObject::invokeMethod(this, "localSideStakeUpdated", Qt::QueuedConnection);
        }));

    m_mandatory_handler = m_sidestake_manager.handleMandatorySideStakeChanged(m_notify_lifetime.guard(
        [this]() {
            QMetaObject::invokeMethod(this, "mandatorySideStakeChanged", Qt::QueuedConnection);
        }));
}

void SideStakeTableModel::unsubscribeFromCoreSignals()
{
    // Retire before disconnecting: severing a Handler does not wait for a
    // callback already running on a core thread (qt/notificationlifetime.h).
    m_notify_lifetime.retire();

    // Disconnect from the node: resetting each handler runs its destructor, which
    // disconnects the subscription (issue #3129).
    m_rw_settings_handler.reset();
    m_mandatory_handler.reset();
}
