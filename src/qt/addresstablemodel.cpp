#include "addresstablemodel.h"
#include "qt/guiipcworker.h"
#include "qt/guilog.h"
#include "guiutil.h"
#include "walletmodel.h"

#include "interfaces/wallet.h"

#include <QFont>
#include <QColor>

const QString AddressTableModel::Send = "S";
const QString AddressTableModel::Receive = "R";
const QString AddressTableModel::ReceiveExisting = "RE";

struct AddressTableEntry
{
    enum Type {
        Sending,
        Receiving
    };

    Type type;
    QString label;
    QString address;

    AddressTableEntry() {}
    AddressTableEntry(Type type, const QString &label, const QString &address):
        type(type), label(label), address(address) {}
};

struct AddressTableEntryLessThan
{
    bool operator()(const AddressTableEntry &a, const AddressTableEntry &b) const
    {
        return a.address < b.address;
    }
    bool operator()(const AddressTableEntry &a, const QString &b) const
    {
        return a.address < b;
    }
    bool operator()(const QString &a, const AddressTableEntry &b) const
    {
        return a < b.address;
    }
};

// Private implementation
class AddressTablePriv
{
public:
    WalletModel *walletModel;
    QList<AddressTableEntry> cachedAddressTable;
    AddressTableModel *parent;

    AddressTablePriv(WalletModel *walletModel, AddressTableModel *parent):
        walletModel(walletModel), parent(parent) {}

    void refreshAddressTable()
    {
        cachedAddressTable.clear();
        for (const interfaces::WalletAddress& address : walletModel->wallet().getAddresses())
        {
            cachedAddressTable.append(AddressTableEntry(address.is_mine ? AddressTableEntry::Receiving : AddressTableEntry::Sending,
                              QString::fromStdString(address.label),
                              QString::fromStdString(address.address)));
        }
        // std::lower_bound() and std::upper_bound() require our cachedAddressTable list to be sorted in asc order
        std::sort(cachedAddressTable.begin(), cachedAddressTable.end(), AddressTableEntryLessThan());
    }

    void updateEntry(const QString &address, const QString &label, bool isMine, int status)
    {
        // Find address / label in model
        QList<AddressTableEntry>::iterator lower = std::lower_bound(
            cachedAddressTable.begin(), cachedAddressTable.end(), address, AddressTableEntryLessThan());
        QList<AddressTableEntry>::iterator upper = std::upper_bound(
            cachedAddressTable.begin(), cachedAddressTable.end(), address, AddressTableEntryLessThan());
        int lowerIndex = (lower - cachedAddressTable.begin());
        int upperIndex = (upper - cachedAddressTable.begin());
        bool inModel = (lower != upper);
        AddressTableEntry::Type newEntryType = isMine ? AddressTableEntry::Receiving : AddressTableEntry::Sending;

        switch(status)
        {
        case CT_NEW:
            if(inModel)
            {
                GUILogPrintf("Warning: AddressTablePriv::updateEntry: Got CT_NEW, but entry is already in model");
                break;
            }
            parent->beginInsertRows(QModelIndex(), lowerIndex, lowerIndex);
            cachedAddressTable.insert(lowerIndex, AddressTableEntry(newEntryType, label, address));
            parent->endInsertRows();
            break;
        case CT_UPDATED:
            if(!inModel)
            {
                GUILogPrintf("Warning: AddressTablePriv::updateEntry: Got CT_UPDATED, but entry is not in model");
                break;
            }
            lower->type = newEntryType;
            lower->label = label;
            parent->emitDataChanged(lowerIndex);
            break;
        case CT_DELETED:
            if(!inModel)
            {
                GUILogPrintf("Warning: AddressTablePriv::updateEntry: Got CT_DELETED, but entry is not in model");
                break;
            }
            parent->beginRemoveRows(QModelIndex(), lowerIndex, upperIndex-1);
            cachedAddressTable.erase(lower, upper);
            parent->endRemoveRows();
            break;
        }
    }

    int size()
    {
        return cachedAddressTable.size();
    }

    AddressTableEntry *index(int idx)
    {
        if(idx >= 0 && idx < cachedAddressTable.size())
        {
            return &cachedAddressTable[idx];
        }
        else
        {
            return nullptr;
        }
    }
};

AddressTableModel::AddressTableModel(WalletModel* parent)
               : QAbstractTableModel(parent)
               , walletModel(parent)
               , priv(nullptr)
{
    columns << tr("Label") << tr("Address");
    priv = new AddressTablePriv(parent, this);
    priv->refreshAddressTable();
}

AddressTableModel::~AddressTableModel()
{
    if (m_unbooked_done.valid()) {
        m_unbooked_done.wait();
    }
    delete priv;
}

int AddressTableModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return priv->size();
}

int AddressTableModel::columnCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return columns.length();
}

QVariant AddressTableModel::data(const QModelIndex &index, int role) const
{
    if(!index.isValid())
        return QVariant();

    AddressTableEntry *rec = static_cast<AddressTableEntry*>(index.internalPointer());

    const auto column = static_cast<ColumnIndex>(index.column());
    if (role == Qt::DisplayRole || role == Qt::EditRole) {
        switch (column) {
        case Label:
            if (rec->label.isEmpty() && role == Qt::DisplayRole) {
                return tr("(no label)");
            } else {
                return rec->label;
            }
        case Address:
            return rec->address;
        } // no default case, so the compiler can warn about missing cases
        assert(false);
    } else if (role == Qt::FontRole) {
        QFont font;
        if(index.column() == Address)
        {
            font = GUIUtil::bitcoinAddressFont();
        }
        return font;
    } else if (role == Qt::AccessibleTextRole) {
        // For screen readers (issue #2604). Column 0 (Label) returns a full row
        // description ("Label \"<label>\", address <address>") so a screen-reader
        // user gets the row context with one announcement; column 1 (Address)
        // returns just the address with its column header for per-cell navigation.
        const QString label = rec->label.isEmpty() ? tr("(no label)") : rec->label;
        switch (column) {
        case Label:
            return tr("Label \"%1\", address %2").arg(label, rec->address);
        case Address:
            return tr("Address: %1").arg(rec->address);
        } // no default case, so the compiler can warn about missing cases
        assert(false);
    } else if (role == TypeRole) {
        switch(rec->type)
        {
        case AddressTableEntry::Sending:
            return Send;
        case AddressTableEntry::Receiving:
            return Receive;
        } // no default case, so the compiler can warn about missing cases
        assert(false);
    }
    return QVariant();
}

bool AddressTableModel::setData(const QModelIndex &index, const QVariant &value, int role)
{
    if(!index.isValid())
        return false;
    AddressTableEntry *rec = static_cast<AddressTableEntry*>(index.internalPointer());

    editStatus = OK;

    if (role == Qt::EditRole)
    {
        switch(index.column())
        {
        case Label:
            // Do nothing, if old label == new label
            if(rec->label == value.toString())
            {
                editStatus = NO_CHANGES;
                return false;
            }
            walletModel->wallet().setAddressBook(rec->address.toStdString(), value.toString().toStdString());
            break;
        case Address:
        {
            std::string existingLabel;
            // Do nothing, if old address == new address. (Compares the canonical
            // encoded strings; the same destination re-typed in a non-canonical
            // form falls through to the duplicate check below, which rejects it.)
            if(rec->address == value.toString())
            {
                editStatus = NO_CHANGES;
                return false;
            }
            // Refuse to set invalid address, set error status and return false
            else if(!walletModel->validateAddress(value.toString()))
            {
                editStatus = INVALID_ADDRESS;
                return false;
            }
            // Check for duplicate addresses to prevent accidental deletion of addresses, if you try
            // to paste an existing address over another address (with a different label)
            else if(walletModel->wallet().getAddressLabel(value.toString().toStdString(), existingLabel))
            {
                editStatus = DUPLICATE_ADDRESS;
                return false;
            }
            // Double-check that we're not overwriting a receiving address
            else if(rec->type == AddressTableEntry::Sending)
            {
                // Add the new entry first, and remove the old one only when the wallet holds the new one. The
                // wallet may refuse to book an address, and setAddressBook() does not say so: removing first
                // would lose the entry and its label.
                const std::string old_address = rec->address.toStdString();
                const std::string new_address = value.toString().toStdString();
                const std::string label = rec->label.toStdString();

                walletModel->wallet().setAddressBook(new_address, label);

                std::string booked_label;
                if (!walletModel->wallet().getAddressLabel(new_address, booked_label))
                {
                    editStatus = INVALID_ADDRESS;
                    return false;
                }

                walletModel->wallet().delAddressBook(old_address);
            }
            break;
        }
        }
        return true;
    }
    return false;
}

QVariant AddressTableModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if(orientation == Qt::Horizontal)
    {
        if(role == Qt::DisplayRole)
        {
            return columns[section];
        }
    }
    return QVariant();
}

Qt::ItemFlags AddressTableModel::flags(const QModelIndex &index) const
{
    if(!index.isValid())
        return Qt::NoItemFlags;
    AddressTableEntry *rec = static_cast<AddressTableEntry*>(index.internalPointer());

    Qt::ItemFlags retval = Qt::ItemIsSelectable | Qt::ItemIsEnabled;
    // Can edit address and label for sending addresses,
    // and only label for receiving addresses.
    if(rec->type == AddressTableEntry::Sending ||
      (rec->type == AddressTableEntry::Receiving && index.column()==Label))
    {
        retval |= Qt::ItemIsEditable;
    }
    return retval;
}

QModelIndex AddressTableModel::index(int row, int column, const QModelIndex &parent) const
{
    Q_UNUSED(parent);
    AddressTableEntry *data = priv->index(row);
    if(data)
    {
        return createIndex(row, column, priv->index(row));
    }
    else
    {
        return QModelIndex();
    }
}

void AddressTableModel::updateEntry(const QString &address, const QString &label, bool isMine, int status)
{
    // Update address book model from Bitcoin core
    priv->updateEntry(address, label, isMine, status);
}

QString AddressTableModel::addRow(const QString &type, const QString &label, const QString &address)
{
    std::string strLabel = label.toStdString();
    std::string strAddress = address.toStdString();

    editStatus = OK;

    if(type == Send)
    {
        if(!walletModel->validateAddress(address))
        {
            editStatus = INVALID_ADDRESS;
            return QString();
        }
        // Check for duplicate addresses
        std::string existingLabel;
        if(walletModel->wallet().getAddressLabel(strAddress, existingLabel))
        {
            editStatus = DUPLICATE_ADDRESS;
            return QString();
        }
    }
    else if(type == Receive)
    {
        // Generate a new address to associate with given label. It comes from
        // the key pool, which needs no passphrase while it has keys, so draw
        // first. Only an empty pool on a wallet locked or unlocked for staking
        // only needs one: under a capability the pool may be refilled, so ask,
        // and draw once more. The kind is the one under which a send refills
        // the pool for its change key.
        if(!walletModel->wallet().getNewReceiveAddress(strAddress))
        {
            const WalletModel::EncryptionStatus status = walletModel->getEncryptionStatus();
            if(status != WalletModel::Locked && status != WalletModel::UnlockedForStakingOnly)
            {
                editStatus = KEY_GENERATION_FAILURE;
                return QString();
            }

            WalletModel::UnlockContext ctx(walletModel->requestUnlock(CapabilityKind::Send));
            if(!ctx.isValid())
            {
                // Unlock wallet failed or was cancelled
                editStatus = WALLET_UNLOCK_FAILURE;
                return QString();
            }
            if(!walletModel->wallet().getNewReceiveAddress(strAddress))
            {
                editStatus = KEY_GENERATION_FAILURE;
                return QString();
            }
        }
    }
    else if(type == ReceiveExisting)
    {
        if(!walletModel->validateAddress(address))
        {
            editStatus = INVALID_ADDRESS;
            return QString();
        }
        if(!walletModel->wallet().isMine(strAddress))
        {
            editStatus = NOT_MINE;
            return QString();
        }
        std::string existingLabel;
        if(walletModel->wallet().getAddressLabel(strAddress, existingLabel))
        {
            editStatus = DUPLICATE_ADDRESS;
            return QString();
        }
    }
    else
    {
        return QString();
    }

    // Add entry. The wallet may refuse to book an address, and setAddressBook() does not say so: the entry is
    // added only when the wallet holds it afterwards.
    walletModel->wallet().setAddressBook(strAddress, strLabel);

    std::string booked_label;
    if (!walletModel->wallet().getAddressLabel(strAddress, booked_label))
    {
        editStatus = INVALID_ADDRESS;
        return QString();
    }

    return QString::fromStdString(strAddress);
}

bool AddressTableModel::removeRows(int row, int count, const QModelIndex &parent)
{
    Q_UNUSED(parent);
    AddressTableEntry *rec = priv->index(row);
    if(count != 1 || !rec || rec->type == AddressTableEntry::Receiving)
    {
        // Can only remove one row at a time, and cannot remove rows not in model.
        // Also refuse to remove receiving addresses.
        return false;
    }
    walletModel->wallet().delAddressBook(rec->address.toStdString());
    return true;
}

void AddressTableModel::requestUnbookedReceiveAddresses()
{
    // The wallet reads each transaction's finality and depth for these, under
    // cs_main, so they are read on the process's modal worker: the GUI thread
    // never waits for a core lock. The job reports to this model, queued, so
    // Qt drops the report if the model is gone first, and the model's
    // destructor waits for the job. A read that throws, as one across IPC does
    // when the core drops the connection, reports an empty list.
    interfaces::Wallet* const wallet = &walletModel->wallet();
    GuiIpcWorker* const worker = GuiIpcWorker::Current(GuiIpcWorker::Role::Modal);

    std::future<void> done = worker ? worker->Post([this, wallet] {
        QStringList result;

        try {
            for (const std::string& address : wallet->getUnbookedReceiveAddresses()) {
                result.append(QString::fromStdString(address));
            }
        } catch (const std::exception& e) {
            GUILogPrintf("WARN: AddressTableModel: the unbooked receiving addresses could not be read: %s", e.what());
            result.clear();
        } catch (...) {
            GUILogPrintf("WARN: AddressTableModel: the unbooked receiving addresses could not be read");
            result.clear();
        }

        result.sort();
        QMetaObject::invokeMethod(this, [this, result] { emit unbookedReceiveAddressesReady(result); },
                                  Qt::QueuedConnection);
    }) : std::future<void>();

    if (!done.valid()) {
        GUILogPrintf("ERROR: AddressTableModel: no thread is running to read the unbooked receiving addresses");
        QMetaObject::invokeMethod(this, [this] { emit unbookedReceiveAddressesReady({}); }, Qt::QueuedConnection);
        return;
    }

    m_unbooked_done = std::move(done);
}

/* Look up label for address in address book, if not found return empty string.
 */
QString AddressTableModel::labelForAddress(const QString &address) const
{
    std::string label;
    if (walletModel->wallet().getAddressLabel(address.toStdString(), label))
    {
        return QString::fromStdString(label);
    }
    return QString();
}

int AddressTableModel::lookupAddress(const QString &address) const
{
    QModelIndexList lst = match(index(0, Address, QModelIndex()),
                                Qt::EditRole, address, 1, Qt::MatchExactly);
    if(lst.isEmpty())
    {
        return -1;
    }
    else
    {
        return lst.at(0).row();
    }
}

void AddressTableModel::emitDataChanged(int idx)
{
    emit dataChanged(index(idx, 0, QModelIndex()), index(idx, columns.length()-1, QModelIndex()));
}
