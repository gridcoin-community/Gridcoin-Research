// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_PSGTPOOLADAPTER_H
#define BITCOIN_QT_QUICK_PSGTPOOLADAPTER_H

#include <interfaces/psgt.h>
#include <qt/psgtpooltablemodel.h>
#include <qt/psgttoastdamp.h>

#include <QtQml/qqmlregistration.h>

#include <QAbstractListModel>
#include <QByteArray>
#include <QHash>
#include <QList>
#include <QMetaObject>
#include <QModelIndex>
#include <QString>
#include <QVariant>
#include <QtGlobal>

#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

class ClientModel;
class OptionsModel;
class PsgtWorkbench;
class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class WalletOpGate;

//! The QML singleton `PsgtPool`: the network's pool of partially signed
//! transactions (PSGTs) as a list, and the notice that one of them wants this
//! wallet's signature. The pooled entries come first, then the ones of this
//! wallet that have left the pool, newest first. It shows what the Widgets
//! table PSGTPoolTableModel shows, by that class's rules and texts, and follows
//! the pool for the whole session, whether a page shows it or not. It is owned
//! by QmlProvider, which hands QML this instance through create().
//!
//! The pool is read on the call runner's serial lane, one read at a time. A
//! read takes all the changes the client model has reported since the one
//! before: it asks for each new revision whether the wallet has to sign it,
//! then reads the entries once. What the changes mean, for the finished entries
//! and for the notice, is worked out on the GUI thread when it is delivered.
//!
//! It also has the selected row and the page's three actions on it: sign(),
//! remove() and details(). They call the node on the serial lane too, with the
//! texts of the Widgets page PSGTPoolPage, and go on when the page is left.
class PsgtPool : public QAbstractListModel
{
    Q_OBJECT
    QML_NAMED_ELEMENT(PsgtPool)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(bool active READ active NOTIFY poolStatusChanged)
    Q_PROPERTY(QString bannerText READ bannerText NOTIFY poolStatusChanged)
    Q_PROPERTY(int selectedRow READ selectedRow NOTIFY selectedRowChanged)
    Q_PROPERTY(bool canSign READ canSign NOTIFY actionsChanged)
    Q_PROPERTY(bool canRemove READ canRemove NOTIFY actionsChanged)
    Q_PROPERTY(bool canShowDetails READ canShowDetails NOTIFY actionsChanged)

public:
    enum Role {
        StatusTextRole = Qt::UserRole + 1,
        DestinationRole,
        AmountTextRole,
        SignaturesTextRole,
        AgeTextRole,
        AddressRole,
        PooledRole,
        AccessibleTextRole,
    };

    //! `marker` identifies the provider that owns this instance; `gate` and
    //! `workbench` must outlive this object.
    PsgtPool(int marker, WalletOpGate& gate, PsgtWorkbench& workbench);
    ~PsgtPool() override;

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static PsgtPool* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! Reads the pool and follows it; reads it again on each new block too, as
    //! the Widgets page does. `runner` is the one the gate was attached with.
    //! All three must outlive the matching detach().
    void attach(interfaces::PSGTPoolContext& context, ClientModel& client, QmlCallRunner& runner);
    //! Stops following the pool; a read still in flight delivers nothing, and
    //! an action that runs ends without its outcome. The rows are kept. A
    //! detach() before attach() does nothing.
    void detach();

    int marker() const { return m_marker; }
    //! Whether the pool takes part in the network: block v15 has activated and
    //! the node is in sync. False before the core's first push.
    bool active() const { return m_active; }
    //! Why the pool is not active; empty while it is.
    QString bannerText() const { return m_banner_text; }

    //! The selected row, or -1. The selection follows the entry's multisig
    //! arrangement when the rows are read again, and ends when that has gone.
    int selectedRow() const { return m_selected_row; }
    //! Selects `row`; any row that is not there selects none.
    Q_INVOKABLE void select(int row);

    //! Whether each action can start: the pool is active, the selected entry is
    //! still pooled and no signing runs. To sign, the entry must also wait for
    //! this wallet; for the details, the workbench must be free.
    bool canSign() const;
    bool canRemove() const;
    bool canShowDetails() const;

    //! Reads the pool again.
    Q_INVOKABLE void refresh() { postRead(); }
    //! Signs the selected entry, once WalletOps has granted the wallet, and
    //! sends it on or broadcasts it. Ends with actionFinished(), but silently
    //! when the passphrase prompt is cancelled. False when it cannot start.
    Q_INVOKABLE bool sign();
    //! Asks, with removeConfirmationRequested(), whether to remove the selected
    //! entry from this node's pool. False when it cannot start.
    Q_INVOKABLE bool remove();
    //! Answers the question `id`; any but the latest does nothing.
    Q_INVOKABLE void confirmRemove(quint64 id, bool yes);
    //! Reads the selected entry's PSGT and loads it in the workbench. Ends with
    //! detailsReady(), or with actionFinished() when it could not. False when
    //! it cannot start.
    Q_INVOKABLE bool details();
    //! Forgets a details() that has not been answered: the page was left.
    Q_INVOKABLE void dropDetails() { ++m_details; }

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

signals:
    void poolStatusChanged();
    //! A multisig transaction waits for this wallet's signature. Emitted once
    //! per spend, not for each co-signer's signature on it. Both texts are
    //! plain and translated.
    void signatureRequested(const QString& title, const QString& text);
    void selectedRowChanged();
    void actionsChanged();
    //! An action has something to tell. Both texts are plain; the second can
    //! hold the node's words.
    void actionFinished(const QString& title, const QString& text);
    void removeConfirmationRequested(quint64 id, const QString& title, const QString& text);
    //! The workbench has taken the PSGT details() asked for.
    void detailsReady();

private:
    using PoolRows = std::vector<interfaces::PSGTPoolRow>;

    //! One change of the pool, as ClientModel::psgtPoolChanged tells it.
    struct Change {
        std::string revision;
        bool first{false};   //!< The first revision in an empty slot (CT_NEW).
        bool removed{false}; //!< The revision left the pool (CT_DELETED).
        int reason{-1};      //!< Why, for a removal.
        bool wanted{false};  //!< Set by the read: the wallet has to sign it.
    };
    struct Read;

    void onPoolChanged(const QString& revision_hash, quint8 change_type, int reason);
    void updatePoolStatus();
    void postRead();
    void deliverRead(const Read& read);
    //! The rows a read's removals name, one per change: null for a change that
    //! is no removal, and for a removal whose revision was never read.
    std::vector<const interfaces::PSGTPoolRow*> findRemoved(const Read& read) const;
    //! Puts the entries that left the pool in the history.
    void recordRemovals(const Read& read, const std::vector<const interfaces::PSGTPoolRow*>& removed);
    //! How many of a read's changes the user has to be told of.
    int countRequests(const Read& read, const std::vector<const interfaces::PSGTPoolRow*>& removed);

    //! The selected row while the pool's actions can work on it, or null.
    const PSGTPoolTableModel::Row* actionRow() const;
    void postSign(quint64 action, quint64 gate_id, const std::string& image);
    void deliverSign(interfaces::PSGTSignStatus status, const std::string& error, const std::string& txid);
    //! Ends the running signing.
    void endSigning();

    int m_marker;
    WalletOpGate& m_gate;
    PsgtWorkbench& m_workbench;
    interfaces::PSGTPoolContext* m_context{nullptr};
    ClientModel* m_client{nullptr};
    OptionsModel* m_options{nullptr};
    QmlCallRunner* m_runner{nullptr};
    std::vector<QMetaObject::Connection> m_connections;
    //! Moved by every detach(); a delivery of an earlier epoch does nothing.
    uint64_t m_epoch{0};

    bool m_active{false};
    QString m_banner_text;

    //! The changes no read has taken yet, in arrival order.
    std::vector<Change> m_changes;
    bool m_read_in_flight{false};
    bool m_read_dirty{false};

    //! The pool as last read, and as read before that. A read can miss an entry
    //! whose removal is only reported after it: the next read still finds that
    //! entry in the older rows.
    PoolRows m_pooled;
    PoolRows m_pooled_before;
    PSGTPoolTableModel::History m_history;
    PSGTToastDamp m_damp;
    //! The rows shown: the pooled ones, then the history.
    QList<PSGTPoolTableModel::Row> m_rows;

    int m_selected_row{-1};
    quint64 m_last_action{0};
    //! The running signing, 0 when none runs.
    quint64 m_signing{0};
    //! The open question of remove(), 0 when none is, and its entry.
    quint64 m_removal{0};
    std::string m_removal_image;
    //! Moved by every details() and dropDetails(); an answer to an earlier one
    //! is dropped.
    quint64 m_details{0};
};

static_assert(!std::is_default_constructible_v<PsgtPool>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_PSGTPOOLADAPTER_H
