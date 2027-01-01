// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_SIDESTAKELISTMODEL_H
#define BITCOIN_QT_QUICK_SIDESTAKELISTMODEL_H

#include <QAbstractListModel>
#include <QByteArray>
#include <QHash>
#include <QMetaObject>
#include <QModelIndex>
#include <QString>
#include <QVariant>

#include <functional>

class SettingsAdapter;
class SideStakeTableModel;

//! The sidestake table as a list model with one role per column, for the
//! settings screen. It follows SideStakeTableModel, which holds the rows, and
//! forwards its commands to it on the GUI thread, as the Widgets dialogs do.
//! A command the node refuses for want of the wallet passphrase is repeated
//! once SettingsAdapter's request at the wallet-operation gate is granted;
//! while a request of that adapter is open, every command is refused without
//! a call. Owned by SettingsAdapter.
class SideStakeListModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)

public:
    enum Role {
        AddressRole = Qt::UserRole + 1,
        AllocationTextRole,
        AllocationRole,
        DescriptionRole,
        StatusRole,
        MandatoryRole,
        EditableRole,
    };

    //! `settings` owns this model and the request its commands ask through.
    explicit SideStakeListModel(SettingsAdapter& settings);

    //! Follows `table` from now on: its layout signals reset this model. The
    //! signals are connected before the table is refreshed, so the refresh
    //! reaches this model. The table must outlive the matching detach().
    void attach(SideStakeTableModel* table);
    //! Stops following the table and resets to no rows. A detach() before
    //! attach() does nothing.
    void detach();

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    //! Adds a local sidestake; true when it is stored at once. False, with
    //! lastError set, when the table refuses it; also false, with no text yet,
    //! when the passphrase is asked for. added() tells of a stored one in both
    //! cases. False while detached.
    Q_INVOKABLE bool add(const QString& address, const QString& allocation, const QString& description);
    //! Sets a local row's allocation, then its description when the first
    //! step answered OK or no change. A mandatory row is refused before any
    //! edit reaches the table. False while detached, and while the passphrase
    //! is asked for, as for add().
    Q_INVOKABLE bool edit(int row, const QString& allocation, const QString& description);
    //! Deletes a local row. A mandatory row is refused before any delete
    //! reaches the table. A delete the table refuses returns false, with
    //! lastError set only when it needed the wallet passphrase and was not
    //! given it. False while detached, and while the passphrase is asked for.
    Q_INVOKABLE bool remove(int row);
    //! Re-reads the table's rows; does nothing while detached.
    Q_INVOKABLE void refresh();

    QString lastError() const { return m_last_error; }

signals:
    void lastErrorChanged();
    //! add() stored its sidestake, at once or after the passphrase.
    void added();

private:
    //! One whole command: true when the table took it, otherwise false with the
    //! refusal's text, or none.
    using Command = std::function<bool(QString& error)>;

    //! Runs `command`, and again once the wallet request is granted when the
    //! table refused it for want of the passphrase. Returns the first run's
    //! result.
    bool run(const Command& command);
    //! The row now holding the local sidestake `address`, or -1. A mandatory
    //! one can have the same address.
    int localRow(const QString& address) const;
    //! The address of row `row`.
    QString rowAddress(int row) const;
    void setLastError(const QString& text);
    //! The text for the table's last edit status; empty for OK and no change.
    QString editStatusText(const QString& address) const;
    //! The refusal text for a mandatory row.
    void refuseMandatory();

    SettingsAdapter& m_settings;
    SideStakeTableModel* m_table{nullptr};
    QMetaObject::Connection m_about_to_change;
    QMetaObject::Connection m_changed;
    QString m_last_error;
};

#endif // BITCOIN_QT_QUICK_SIDESTAKELISTMODEL_H
