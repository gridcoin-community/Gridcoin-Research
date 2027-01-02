// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_SENDADAPTER_H
#define BITCOIN_QT_QUICK_SENDADAPTER_H

#include <interfaces/wallet.h> // For WalletCoinControl.
#include <qt/quick/sendrecipientmodel.h>
#include <qt/sendfeenegotiator.h>

#include <QtQml/qqmlregistration.h>

#include <QAbstractItemModel>
#include <QList>
#include <QMetaObject>
#include <QObject>
#include <QString>
#include <QVariantMap>
#include <QtGlobal>

#include <functional>
#include <memory>
#include <optional>
#include <type_traits>
#include <vector>

class ClientModel;
class CoinControlAdapter;
class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class WalletModel;
class WalletOpGate;

//! The QML singleton `SendCoins`: the send page. It holds the rows, asks for
//! the send confirmation and any fee above the one accepted so far through
//! signals, and reports each send's outcome, a failed one with the Widgets send
//! dialog's text. It is owned by QmlProvider, which hands QML this instance
//! through create(). Amounts are halfords with a text in the display unit.
//!
//! send() first reads the fee rate the confirmation shows, on the serial lane.
//! That is the adapter's one post of its own: the rest goes through WalletOps,
//! which a confirmed send asks for the wallet, and which may ask for the
//! passphrase. What it authorises is held while a fee question is open. If the
//! wallet sends nothing because it is no longer authorised, the adapter asks
//! WalletOps again and tries again with the fee accepted so far. A URI waits
//! in the core bridge while a send is in progress and is claimed when it
//! finishes.
//!
//! A send takes a copy of CoinControl's coins and change address when it
//! starts, and CoinControl refuses changes to them until it has finished. The
//! settings screen can still show or hide the section, which the send's copy
//! does not follow.
class SendAdapter : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(SendCoins)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(QAbstractItemModel* recipients READ recipients CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool messageAllowed READ messageAllowed NOTIFY messageAllowedChanged)
    Q_PROPERTY(QString unitName READ unitName NOTIFY unitNameChanged)

public:
    enum Outcome { Sent, Aborted, Failed, Busy };
    Q_ENUM(Outcome)

    //! `marker` identifies the provider that owns this instance; every send
    //! attempt goes through `gate`. A send that starts while the coin control
    //! section is shown copies `coin_control`'s. Both must outlive this object.
    SendAdapter(int marker, WalletOpGate& gate, CoinControlAdapter& coin_control);
    ~SendAdapter() override;

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static SendAdapter* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! Follows the wallet model's options (the display unit) and, given a
    //! client model, its block height, from the height it has now. `runner` is
    //! the one the gate was attached with. The models and the runner must
    //! outlive the matching detach().
    void attach(WalletModel& wallet, ClientModel* client, QmlCallRunner& runner);
    //! Marks the adapter unattached, disconnects from the models, drops the
    //! open request without a signal (the rows are kept), clears busy and
    //! drops the URI source.
    void detach();
    //! How the adapter reaches the core bridge's pending URI: `take` returns
    //! and clears it, `put` stores a URI there as a received one.
    void setUriSource(std::function<QString()> take, std::function<void(const QString&)> put);

    //! Row edits; false when refused (unattached, a send in progress, an
    //! invalid row, or the last row), changing nothing then.
    Q_INVOKABLE bool addRecipient();
    Q_INVOKABLE bool removeRecipient(int row);
    Q_INVOKABLE bool clearRecipients();
    //! Sets any of `recipient`, `label`, `amount` (text in the display unit),
    //! `message` and `subtractFee`; an edited field is valid again until the
    //! next send(). When the recipient changes to another address, the
    //! new address's saved label replaces the row's, unless the same edit
    //! types one. Without a saved one, a label that was filled in is emptied.
    Q_INVOKABLE bool updateRecipient(int row, const QVariantMap& fields);
    //! Validates every row, marks the invalid ones and returns 0 if any is
    //! invalid, or if the shown coin control section lacks the address it asks
    //! for (asking nothing); else copies the rows and coin control into a new
    //! request, posts the read of the fee rate and returns the request's id.
    //! The confirmation is asked for once the rate is there. 0 while unattached
    //! or busy, and when the runner, closed at quit, refuses the read.
    Q_INVOKABLE quint64 send();
    //! Answers the confirmation of request `id`. False, and no call, unless
    //! the request is waiting for that answer.
    Q_INVOKABLE bool confirmSend(quint64 id, bool yes);
    //! Answers the fee question of request `id`. False, and no call, unless
    //! the request is waiting for that answer.
    Q_INVOKABLE bool confirmFee(quint64 id, bool yes);
    //! Hands a URL to the core bridge, as a received URI; false without a URI
    //! source.
    Q_INVOKABLE bool acceptUri(const QString& url);
    //! Takes the bridge's pending URI unless a send is in progress: a valid
    //! one fills the page (uriAccepted), any other is rejected (uriRejected).
    Q_INVOKABLE void claimPendingUri();
    //! The Widgets warning shown before the send page while the wallet is not
    //! in sync.
    Q_INVOKABLE QString outOfSyncTitle() const;
    Q_INVOKABLE QString outOfSyncText() const;

    int marker() const { return m_marker; }
    QAbstractItemModel* recipients() const;
    bool busy() const { return m_busy; }
    bool messageAllowed() const { return m_message_allowed; }
    QString unitName() const;

public Q_SLOTS:
    //! Whether a message can be sent at the block after `height`; unattached,
    //! nothing.
    void setChainHeight(int height);

signals:
    void busyChanged();
    void messageAllowedChanged();
    void unitNameChanged();
    void sendConfirmationRequested(quint64 id, const QString& title, const QString& text);
    void feeConfirmationRequested(quint64 id, qint64 fee, const QString& title, const QString& text);
    void finished(quint64 id, SendAdapter::Outcome outcome, const QString& title, const QString& message,
                  const QString& txid);
    void uriAccepted();
    void uriRejected(const QString& title, const QString& text);

private:
    struct AttemptResult;

    enum class State { ReadingFeeRate, AwaitingConfirm, AwaitingGate, AttemptInFlight, AwaitingFee };

    //! The one open request: the rows and the coin control as confirmed, and
    //! the fee loop's state.
    struct Request {
        quint64 id{0};
        State state{State::ReadingFeeRate};
        quint64 gate_id{0};
        bool granted{false};
        QList<SendCoinsRecipient> recipients;
        //! Nothing if the coin control section was hidden at the start.
        std::optional<interfaces::WalletCoinControl> coin_control;
        std::unique_ptr<SendFeeNegotiator> negotiator;
    };

    bool attached() const { return m_wallet != nullptr; }
    bool validRow(int row) const;
    //! The open request if it is `id` and in `state`, else null.
    Request* requestIn(quint64 id, State state);

    void deliverFeeRate(quint64 id, CAmount fee_rate);
    //! The first grant starts the fee loop; a later one, after the passphrase
    //! was asked for again, goes on with it.
    void onGranted(quint64 id, quint64 gate_id);
    void onRefused(quint64 id);
    void postAttempt();
    void deliverAttempt(quint64 id, const AttemptResult& result);
    //! Every exit of a request but detach()'s: ends the gate's request if it was
    //! granted, clears the rows and the ticked coins on Sent, drops the request,
    //! clears busy, emits finished and claims a URI that waited.
    void finish(SendAdapter::Outcome outcome, const QString& title, const QString& message, const QString& txid);
    void setBusy(bool busy);
    void onDisplayUnitChanged(int unit);
    //! The label saved for `address`, empty if there is none. Read from the
    //! address table's rows in memory: labelForAddress() asks the wallet.
    QString bookedLabel(const QString& address) const;
    //! Gives `row` the label saved for its address. If there is none, a typed
    //! label stays and any other is emptied. True if the label changed.
    bool fillLabel(SendRecipientModel::Row& row) const;
    //! Fills the rows from a parsed URI, as SendCoinsDialog::pasteEntry does,
    //! but for the label of a URI without one: that is the saved label.
    void paste(const SendCoinsRecipient& recipient);

    int m_marker;
    WalletOpGate& m_gate;
    CoinControlAdapter& m_coin_control;
    SendRecipientModel m_recipients;
    WalletModel* m_wallet{nullptr};
    QmlCallRunner* m_runner{nullptr};
    std::vector<QMetaObject::Connection> m_connections;
    std::function<QString()> m_take_uri;
    std::function<void(const QString&)> m_put_uri;
    int m_unit;
    bool m_busy{false};
    bool m_message_allowed{true};
    quint64 m_next_id{0};
    std::optional<Request> m_request;
};

static_assert(!std::is_default_constructible_v<SendAdapter>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_SENDADAPTER_H
