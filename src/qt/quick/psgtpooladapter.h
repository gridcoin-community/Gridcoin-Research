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
class QmlCallRunner;
class QQmlEngine;
class QJSEngine;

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
class PsgtPool : public QAbstractListModel
{
    Q_OBJECT
    QML_NAMED_ELEMENT(PsgtPool)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(bool active READ active NOTIFY poolStatusChanged)
    Q_PROPERTY(QString bannerText READ bannerText NOTIFY poolStatusChanged)

public:
    enum Role {
        StatusTextRole = Qt::UserRole + 1,
        DestinationRole,
        AmountTextRole,
        SignaturesTextRole,
        AgeTextRole,
        AddressRole,
        PooledRole,
    };

    //! `marker` identifies the provider that owns this instance.
    explicit PsgtPool(int marker);
    ~PsgtPool() override;

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static PsgtPool* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! Reads the pool and follows it; reads it again on each new block too, as
    //! the Widgets page does. All three must outlive the matching detach().
    void attach(interfaces::PSGTPoolContext& context, ClientModel& client, QmlCallRunner& runner);
    //! Stops following the pool; a read still in flight delivers nothing. The
    //! rows are kept. A detach() before attach() does nothing.
    void detach();

    int marker() const { return m_marker; }
    //! Whether the pool takes part in the network: block v15 has activated and
    //! the node is in sync. False before the core's first push.
    bool active() const { return m_active; }
    //! Why the pool is not active; empty while it is.
    QString bannerText() const { return m_banner_text; }

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

signals:
    void poolStatusChanged();
    //! A multisig transaction waits for this wallet's signature. Emitted once
    //! per spend, not for each co-signer's signature on it. Both texts are
    //! plain and translated.
    void signatureRequested(const QString& title, const QString& text);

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

    int m_marker;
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
};

static_assert(!std::is_default_constructible_v<PsgtPool>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_PSGTPOOLADAPTER_H
