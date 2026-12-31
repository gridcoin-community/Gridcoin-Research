// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_ADDRESSBOOKADAPTER_H
#define BITCOIN_QT_QUICK_ADDRESSBOOKADAPTER_H

#include <qt/quick/addresslistmodel.h>

#include <QtQml/qqmlregistration.h>

#include <QObject>
#include <QString>
#include <QVariantMap>
#include <QStringList>
#include <QtGlobal>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>

class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class WalletModel;
class WalletOpGate;

namespace interfaces {
class Wallet;
} // namespace interfaces

//! The QML singleton `AddressBook`: the receiving and the sending addresses,
//! and the changes to them. It is owned by QmlProvider, which hands QML this
//! instance through create(). The lists read the wallet model's address table,
//! which holds the book in memory and follows the wallet's notifications, so a
//! change shows in them once the wallet has made it.
//!
//! One change runs at a time. Each request returns its id at once. A change ends
//! with finished(), never emitted inside the request, unless detach() drops it;
//! requestUnbooked() is answered with unbookedReady(). A change's wallet calls
//! run on the call runner's serial lane, not on the GUI thread as the table's own
//! edits do, except the gate's passphrase check and those detach() makes. A new
//! receiving address is drawn first and asks for the passphrase, through
//! WalletOps, only when the key pool is empty and the wallet needs one to fill
//! it. A confirmed change that needs neither a key nor a passphrase and is still
//! queued at quit is made by detach().
class AddressBookAdapter : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(AddressBook)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(AddressListModel* receiving READ receiving CONSTANT)
    Q_PROPERTY(AddressListModel* sending READ sending CONSTANT)
    Q_PROPERTY(AddressListModel* picker READ picker CONSTANT)
    Q_PROPERTY(AddressListModel* pickerReceiving READ pickerReceiving CONSTANT)

public:
    //! How a request ended. Done means that the wallet was called: it does not
    //! say whether its database took the change.
    enum Outcome { Done, Unchanged, Invalid, Duplicate, NotMine, Cancelled, Busy, Failed };
    Q_ENUM(Outcome)

    //! `marker` identifies the provider that owns this instance; a new address
    //! that needs the passphrase asks for it through `gate`, which must outlive
    //! this object.
    AddressBookAdapter(int marker, WalletOpGate& gate);
    ~AddressBookAdapter() override;

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static AddressBookAdapter* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! Lists the wallet model's address table. `runner` is the one the gate was
    //! attached with. The model and the runner must outlive the matching
    //! detach().
    void attach(WalletModel& wallet, QmlCallRunner& runner);
    //! Makes a confirmed change that the drained runner never started, on the
    //! GUI thread, empties the lists, and drops the open request without a
    //! signal. Never throws. Called after the runner was drained, so no serial
    //! call runs.
    void detach();

    // The requests. Each returns an id (from 1), or 0 when unattached, while
    // another change runs (but for requestUnbooked()), or when the runner,
    // closed at quit, refuses it.

    //! Draws a new receiving address and books it with `label`, also an empty
    //! one. Busy while a wallet operation such as a send is open.
    Q_INVOKABLE quint64 requestNewReceiving(const QString& label);
    //! Books an address of this wallet that is not in the book yet.
    Q_INVOKABLE quint64 requestAddExisting(const QString& label, const QString& address);
    //! Books an address that is not in the book yet, meant for somebody else's:
    //! it does not check whose it is.
    Q_INVOKABLE quint64 requestNewSending(const QString& label, const QString& address);
    //! Changes the entry `address`: its label, and for a sending entry also its
    //! address.
    Q_INVOKABLE quint64 requestEdit(const QString& address, const QString& new_label, const QString& new_address);
    //! Deletes the sending entry `address`. Nobody waits for the answer: a
    //! failure is told through failedUnattended().
    Q_INVOKABLE quint64 requestDelete(const QString& address);
    //! Reads the wallet's own addresses that hold a balance and are not in the
    //! book, on the pooled lane, and answers with unbookedReady(). It is no
    //! change: it runs beside one.
    Q_INVOKABLE quint64 requestUnbooked();
    //! The entry of `address`, whatever the lists show at the moment: `found`,
    //! `receiving` and `label`, the label as saved.
    Q_INVOKABLE QVariantMap entry(const QString& address) const;
    //! Nobody waits for the request `id` any more: a new address whose first
    //! draw has not ended yet asks for no passphrase, and a failure is told
    //! through failedUnattended().
    //! A change already sent goes on.
    Q_INVOKABLE void abandon(quint64 id);

    int marker() const { return m_marker; }
    bool busy() const { return m_busy; }
    AddressListModel* receiving() const { return m_receiving; }
    AddressListModel* sending() const { return m_sending; }
    //! The sending entries again, with a search and an order of their own.
    AddressListModel* picker() const { return m_picker; }
    //! The receiving entries again, in the same way.
    AddressListModel* pickerReceiving() const { return m_picker_receiving; }

signals:
    void busyChanged();
    //! The request `id` ended. `message` is empty for Done, Unchanged and
    //! Cancelled; `address` is the entry's address when the request was Done.
    void finished(quint64 id, AddressBookAdapter::Outcome outcome, const QString& message, const QString& address);
    void unbookedReady(quint64 id, const QStringList& addresses);
    //! A request that nobody waited for failed.
    void failedUnattended(const QString& title, const QString& message);

private:
    struct Draw;
    struct Change;
    //! The wallet calls of one confirmed change; it asks for nothing and shows
    //! nothing. The serial call and detach() share it, and the one that claims
    //! it first runs it, so it runs once.
    using Write = std::function<Outcome(interfaces::Wallet&)>;

    //! The one open request.
    struct Request {
        quint64 id{0};
        //! Nobody waits for its answer.
        bool unattended{false};
    };

    bool attached() const { return m_wallet && m_runner; }
    //! Opens a request and returns its id, or 0 when unattached or while one is
    //! open.
    quint64 open();
    //! `id` is the open request, and was opened in this attachment.
    bool isOpen(quint64 id, uint64_t epoch) const;
    //! Queues `fn` on the serial lane, and `deliver` after it on the GUI thread
    //! if the request is still open then. False when the runner refuses.
    bool post(quint64 id, std::function<void(interfaces::Wallet&)> fn, std::function<void()> deliver);
    //! Queues `write` for the request `id` and keeps it for detach(). Returns
    //! the id, or 0, with the request dropped, when the runner refuses.
    quint64 postChange(quint64 id, const QString& address, Write write);
    //! Ends the request from the event loop: QML has its id by then.
    void finishLater(quint64 id, Outcome outcome, const QString& message = QString());
    //! Ends the open request, which must be `id`. By value: a slot may start
    //! the next request, and what the caller holds may go with this one.
    void finish(quint64 id, Outcome outcome, QString message = QString(), QString address = QString());
    //! Drops the open request, with no finished().
    void dropRequest();
    void setBusy(bool busy);

    void deliverDraw(quint64 id, const Draw& draw, const std::string& label);
    //! The gate's request `op` may draw: draws once more, then ends `op`.
    void drawGranted(quint64 id, quint64 op, const std::string& label);

    int m_marker;
    WalletOpGate& m_gate;
    //! Children of this object, so QML never owns them.
    AddressListModel* const m_receiving;
    AddressListModel* const m_sending;
    AddressListModel* const m_picker;
    AddressListModel* const m_picker_receiving;
    WalletModel* m_wallet{nullptr};
    QmlCallRunner* m_runner{nullptr};
    //! Moves at every detach(): a delivery from before it does nothing.
    uint64_t m_epoch{0};
    bool m_busy{false};
    //! The last id given out. An id is never used again.
    quint64 m_next_id{0};
    std::optional<Request> m_request;
    //! The open request's change, from its post until its answer.
    std::shared_ptr<Change> m_change;
};

static_assert(!std::is_default_constructible_v<AddressBookAdapter>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_ADDRESSBOOKADAPTER_H
