// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/addressbookadapter.h>

#include <interfaces/wallet.h>
#include <key_io.h>
#include <qt/addresstablemodel.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/walletopgate.h>
#include <qt/walletmodel.h>
#include <util.h> /* for LogPrintf */

#include <QChar>
#include <QCoreApplication>
#include <QJSEngine>
#include <QMetaObject>
#include <QModelIndex>

#include <atomic>
#include <exception>
#include <utility>
#include <vector>

namespace {

//! `address` as typed, without the characters BitcoinAddressValidator removes.
//! Any other wrong character stays, and makes the address invalid.
QString Clean(const QString& address)
{
    QString clean;
    for (const QChar ch : address) {
        if (ch.unicode() == 0x200B || ch.unicode() == 0xFEFF || ch.isSpace()) continue;
        clean.append(ch);
    }
    return clean;
}

//! `address` as the wallet encodes the destination it reads from it, which is
//! how the address book holds it; empty if it is not an address.
QString Canonical(const QString& address)
{
    const CTxDestination destination = DecodeDestination(address.toStdString());
    return IsValidDestination(destination) ? QString::fromStdString(EncodeDestination(destination)) : QString();
}

QString InvalidText(const QString& address)
{
    return QCoreApplication::translate("EditAddressDialog", "The entered address \"%1\" is not a valid Gridcoin address.")
        .arg(address);
}

QString KeyText()
{
    return QCoreApplication::translate("EditAddressDialog", "New key generation failed.");
}

QString BusyText()
{
    return QCoreApplication::translate("SendCoinsDialog", "Another wallet operation is in progress. Please try again when it has finished.");
}

QString GoneText()
{
    return QCoreApplication::translate("AddressBookAdapter", "This address is no longer in the address book.");
}

QString ReceivingText()
{
    return QCoreApplication::translate("AddressBookAdapter", "A receiving address cannot be changed or deleted.");
}

//! The text for what a change's wallet calls found, as EditAddressDialog words
//! it.
QString TextFor(AddressBookAdapter::Outcome outcome, const QString& address)
{
    switch (outcome) {
    case AddressBookAdapter::Duplicate:
        return QCoreApplication::translate("EditAddressDialog", "The entered address \"%1\" is already in the address book.")
            .arg(address);
    case AddressBookAdapter::NotMine:
        return QCoreApplication::translate("EditAddressDialog", "The entered address \"%1\" is not owned by this wallet.")
            .arg(address);
    case AddressBookAdapter::Done:
    case AddressBookAdapter::Unchanged:
    case AddressBookAdapter::Invalid:
    case AddressBookAdapter::Cancelled:
    case AddressBookAdapter::Busy:
    case AddressBookAdapter::Failed:
        // A change's wallet calls end in none of these but Done.
        break;
    }
    return QString();
}

} // namespace

//! What a serial draw found.
struct AddressBookAdapter::Draw {
    std::string address;
    bool drawn{false};
    interfaces::WalletLockState lock_state;
};

struct AddressBookAdapter::Change {
    explicit Change(Write write_in) : write(std::move(write_in)) {}

    const Write write;
    std::atomic<bool> claimed{false};
    Outcome outcome{Failed};
};

AddressBookAdapter::AddressBookAdapter(int marker, WalletOpGate& gate)
    : QObject(nullptr),
      m_marker(marker),
      m_gate(gate),
      m_receiving(new AddressListModel(true, this)),
      m_sending(new AddressListModel(false, this)),
      m_picker(new AddressListModel(false, this)),
      m_picker_receiving(new AddressListModel(true, this))
{
}

AddressBookAdapter::~AddressBookAdapter() = default;

AddressBookAdapter* AddressBookAdapter::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("AddressBookAdapter::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->addressBook(), QJSEngine::CppOwnership);
    return &provider->addressBook();
}

void AddressBookAdapter::attach(WalletModel& wallet, QmlCallRunner& runner)
{
    m_wallet = &wallet;
    m_runner = &runner;
    AddressTableModel* table = wallet.getAddressTableModel();
    m_receiving->setSource(table);
    m_sending->setSource(table);
    m_picker->setSource(table);
    m_picker_receiving->setSource(table);
}

void AddressBookAdapter::detach()
{
    // The runner is drained, so no serial call runs. A confirmed change it
    // never started is made here, or it would be lost at quit without a word.
    // One change is open at a time, so there is no second one to put in order.
    // One that started is not run again, also when it threw.
    if (m_wallet && m_change && !m_change->claimed.exchange(true)) {
        try {
            if (m_change->write(m_wallet->wallet()) != Done) {
                LogPrintf("WARN: AddressBook: the wallet refused a change that was queued at quit");
            }
        } catch (const std::exception& e) {
            LogPrintf("WARN: AddressBook: a change queued at quit was not completed: %s", e.what());
        } catch (...) {
            LogPrintf("WARN: AddressBook: a change queued at quit was not completed");
        }
    }
    m_change.reset();
    ++m_epoch;
    m_receiving->setSource(nullptr);
    m_sending->setSource(nullptr);
    m_picker->setSource(nullptr);
    m_picker_receiving->setSource(nullptr);
    // No signal for the request: it ends silently, as SendAdapter's does.
    m_request.reset();
    setBusy(false);
    m_wallet = nullptr;
    m_runner = nullptr;
}

quint64 AddressBookAdapter::open()
{
    if (!attached() || m_request) return 0;
    Request request;
    request.id = ++m_next_id;
    m_request = request;
    setBusy(true);
    return request.id;
}

bool AddressBookAdapter::isOpen(quint64 id, uint64_t epoch) const
{
    return epoch == m_epoch && m_request && m_request->id == id;
}

bool AddressBookAdapter::post(quint64 id, std::function<void(interfaces::Wallet&)> fn, std::function<void()> deliver)
{
    // The wallet outlives the call, since the lane is drained before the wallet
    // is detached.
    interfaces::Wallet& wallet = m_wallet->wallet();
    const uint64_t epoch = m_epoch;
    return m_runner->postSerial([&wallet, fn = std::move(fn)] { fn(wallet); },
                                [this, id, epoch, deliver = std::move(deliver)] {
                                    if (isOpen(id, epoch)) deliver();
                                });
}

quint64 AddressBookAdapter::postChange(quint64 id, const QString& address, Write write)
{
    auto change = std::make_shared<Change>(std::move(write));
    const bool posted = post(id,
        [change](interfaces::Wallet& wallet) {
            if (!change->claimed.exchange(true)) change->outcome = change->write(wallet);
        },
        [this, id, address, change] {
            finish(id, change->outcome, TextFor(change->outcome, address), address);
        });
    if (!posted) {
        dropRequest();
        return 0;
    }
    m_change = std::move(change);
    return id;
}

void AddressBookAdapter::finishLater(quint64 id, Outcome outcome, const QString& message)
{
    const uint64_t epoch = m_epoch;
    QMetaObject::invokeMethod(this,
                              [this, id, epoch, outcome, message] {
                                  if (isOpen(id, epoch)) finish(id, outcome, message);
                              },
                              Qt::QueuedConnection);
}

void AddressBookAdapter::finish(quint64 id, Outcome outcome, QString message, QString address)
{
    const bool unattended = m_request->unattended;
    // Closed before the signals: a slot may start the next request at once.
    m_change.reset();
    dropRequest();
    emit finished(id, outcome, message, address);
    if (unattended && outcome != Done && outcome != Unchanged && outcome != Cancelled) {
        emit failedUnattended(QCoreApplication::translate("AddressBookPage", "Address Book"), message);
    }
}

void AddressBookAdapter::dropRequest()
{
    m_request.reset();
    setBusy(false);
}

void AddressBookAdapter::setBusy(bool busy)
{
    if (busy == m_busy) return;
    m_busy = busy;
    emit busyChanged();
}

quint64 AddressBookAdapter::requestNewReceiving(const QString& label)
{
    const quint64 id = open();
    if (id == 0) return 0;
    // An open wallet operation may hold a capability, and the draw would use
    // it; its prompt promised to authorise that operation only.
    if (m_gate.busy()) {
        finishLater(id, Busy, BusyText());
        return id;
    }
    const std::string text = label.toStdString();
    auto draw = std::make_shared<Draw>();
    const bool posted = post(id,
        [draw, text](interfaces::Wallet& wallet) {
            draw->drawn = wallet.getNewReceiveAddress(draw->address);
            if (draw->drawn) {
                wallet.setAddressBook(draw->address, text);
            } else {
                draw->lock_state = wallet.getLockState();
            }
        },
        [this, id, draw, text] { deliverDraw(id, *draw, text); });
    if (posted) return id;
    dropRequest();
    return 0;
}

void AddressBookAdapter::deliverDraw(quint64 id, const Draw& draw, const std::string& label)
{
    if (draw.drawn) return finish(id, Done, QString(), QString::fromStdString(draw.address));
    const interfaces::WalletLockState& state = draw.lock_state;
    const bool needs_passphrase = state.crypted && (state.locked || state.unlocked_for_staking_only);
    if (!needs_passphrase) return finish(id, Failed, KeyText());
    // Nobody waits for the address any more: no prompt.
    if (m_request->unattended) return finish(id, Cancelled);
    const uint64_t epoch = m_epoch;
    const quint64 op = m_gate.begin(CapabilityKind::Send,
        [this, id, epoch, label](quint64 granted) {
            if (isOpen(id, epoch)) drawGranted(id, granted, label);
        },
        [this, id, epoch](quint64, WalletOpGate::Result) {
            if (isOpen(id, epoch)) finish(id, Cancelled);
        });
    if (op == 0) finish(id, Busy, BusyText());
}

void AddressBookAdapter::drawGranted(quint64 id, quint64 op, const std::string& label)
{
    const uint64_t epoch = m_epoch;
    auto draw = std::make_shared<Draw>();
    const bool posted = m_gate.post(op,
        [draw, label](interfaces::Wallet& wallet) {
            draw->drawn = wallet.getNewReceiveAddress(draw->address);
            if (draw->drawn) wallet.setAddressBook(draw->address, label);
        },
        [this, id, op, epoch, draw] {
            // First, and whatever the draw gave: the capability must not
            // outlive this request.
            m_gate.end(op);
            if (!isOpen(id, epoch)) return;
            if (draw->drawn) {
                finish(id, Done, QString(), QString::fromStdString(draw->address));
            } else {
                finish(id, Failed, KeyText());
            }
        });
    if (posted) return;
    m_gate.end(op);
    finish(id, Failed, KeyText());
}

quint64 AddressBookAdapter::requestAddExisting(const QString& label, const QString& address)
{
    const quint64 id = open();
    if (id == 0) return 0;
    const QString clean = Clean(address);
    if (!m_wallet->validateAddress(clean)) {
        finishLater(id, Invalid, InvalidText(clean));
        return id;
    }
    const QString booked = Canonical(clean);
    const std::string to = booked.toStdString();
    const std::string text = label.toStdString();
    return postChange(id, booked, [to, text](interfaces::Wallet& wallet) {
        if (!wallet.isMine(to)) return NotMine;
        std::string found;
        if (wallet.getAddressLabel(to, found)) return Duplicate;
        wallet.setAddressBook(to, text);
        return Done;
    });
}

quint64 AddressBookAdapter::requestNewSending(const QString& label, const QString& address)
{
    const quint64 id = open();
    if (id == 0) return 0;
    const QString clean = Clean(address);
    if (!m_wallet->validateAddress(clean)) {
        finishLater(id, Invalid, InvalidText(clean));
        return id;
    }
    const QString booked = Canonical(clean);
    const std::string to = booked.toStdString();
    const std::string text = label.toStdString();
    return postChange(id, booked, [to, text](interfaces::Wallet& wallet) {
        std::string found;
        if (wallet.getAddressLabel(to, found)) return Duplicate;
        wallet.setAddressBook(to, text);
        return Done;
    });
}

quint64 AddressBookAdapter::requestEdit(const QString& address, const QString& new_label, const QString& new_address)
{
    const quint64 id = open();
    if (id == 0) return 0;
    // By its address, not by a row number, so a change made elsewhere meanwhile
    // cannot turn the edit to another entry.
    const AddressTableModel* table = m_wallet->getAddressTableModel();
    const int row = table->lookupAddress(address);
    if (row < 0) {
        finishLater(id, Failed, GoneText());
        return id;
    }
    const QModelIndex entry = table->index(row, AddressTableModel::Label, QModelIndex());
    const bool same_label = table->data(entry, Qt::EditRole).toString() == new_label;
    const std::string from = address.toStdString();
    const std::string label = new_label.toStdString();
    const QString clean = Clean(new_address);
    const QString booked = Canonical(clean);

    if (booked == address) {
        if (same_label) {
            finishLater(id, Unchanged);
            return id;
        }
        return postChange(id, address, [from, label](interfaces::Wallet& wallet) {
            wallet.setAddressBook(from, label);
            return Done;
        });
    }

    if (table->data(entry, AddressTableModel::TypeRole).toString() == AddressTableModel::Receive) {
        finishLater(id, Failed, ReceivingText());
        return id;
    }
    if (!m_wallet->validateAddress(clean)) {
        finishLater(id, Invalid, InvalidText(clean));
        return id;
    }
    const std::string to = booked.toStdString();
    return postChange(id, booked, [from, to, label](interfaces::Wallet& wallet) {
        std::string found;
        if (wallet.getAddressLabel(to, found)) return Duplicate;
        // The new entry first: a connection lost between the two calls leaves
        // both entries, never none.
        wallet.setAddressBook(to, label);
        wallet.delAddressBook(from);
        return Done;
    });
}

quint64 AddressBookAdapter::requestDelete(const QString& address)
{
    const quint64 id = open();
    if (id == 0) return 0;
    m_request->unattended = true;
    const AddressTableModel* table = m_wallet->getAddressTableModel();
    const int row = table->lookupAddress(address);
    if (row < 0) {
        finishLater(id, Failed, GoneText());
        return id;
    }
    const QModelIndex entry = table->index(row, AddressTableModel::Label, QModelIndex());
    if (table->data(entry, AddressTableModel::TypeRole).toString() == AddressTableModel::Receive) {
        finishLater(id, Failed, ReceivingText());
        return id;
    }
    const std::string from = address.toStdString();
    return postChange(id, address, [from](interfaces::Wallet& wallet) {
        // Its result is ignored, as in Widgets: false does not say whether the
        // entry is still there.
        wallet.delAddressBook(from);
        return Done;
    });
}

quint64 AddressBookAdapter::requestUnbooked()
{
    if (!attached()) return 0;
    const quint64 id = ++m_next_id;
    // The pooled lane: the read may wait for a core lock, and the status reads
    // on the serial one would wait behind it. The front end's exit waits
    // for pooled calls while the wallet is still there.
    interfaces::Wallet& wallet = m_wallet->wallet();
    const uint64_t epoch = m_epoch;
    auto found = std::make_shared<std::vector<std::string>>();
    const bool posted = m_runner->postPooled([&wallet, found] { *found = wallet.getUnbookedReceiveAddresses(); },
                                             [this, id, epoch, found] {
                                                 if (epoch != m_epoch) return;
                                                 QStringList addresses;
                                                 for (const std::string& address : *found) {
                                                     addresses.append(QString::fromStdString(address));
                                                 }
                                                 addresses.sort();
                                                 emit unbookedReady(id, addresses);
                                             });
    return posted ? id : 0;
}

QVariantMap AddressBookAdapter::entry(const QString& address) const
{
    const AddressTableModel* table = m_wallet ? m_wallet->getAddressTableModel() : nullptr;
    const int row = table && !address.isEmpty() ? table->lookupAddress(address) : -1;
    const QModelIndex label = row < 0 ? QModelIndex() : table->index(row, AddressTableModel::Label, QModelIndex());
    return {
        {QStringLiteral("found"), label.isValid()},
        {QStringLiteral("receiving"), label.data(AddressTableModel::TypeRole).toString() == AddressTableModel::Receive},
        {QStringLiteral("label"), label.data(Qt::EditRole).toString()},
    };
}

void AddressBookAdapter::abandon(quint64 id)
{
    if (isOpen(id, m_epoch)) m_request->unattended = true;
}
