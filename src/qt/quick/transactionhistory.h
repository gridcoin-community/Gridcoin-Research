// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TRANSACTIONHISTORY_H
#define BITCOIN_QT_QUICK_TRANSACTIONHISTORY_H

#include <interfaces/wallet_tx_filter.h>
#include <uint256.h>

#include <QtQml/qqmlregistration.h>

#include <QByteArray>
#include <QHash>
#include <QIdentityProxyModel>
#include <QMetaObject>
#include <QPersistentModelIndex>
#include <QString>
#include <QStringList>
#include <QVariant>

#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

class DetailedTxModel;
class OptionsModel;
class QDate;
class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class WalletModel;

//! The QML singleton `TransactionHistory`: the wallet's transactions with the
//! filters, the sort and the current row of the history page, a proxy over a
//! DetailedTxModel (the VIEW_DETAILED cursor) that the adapter builds at attach
//! and destroys at detach. It is owned by QmlProvider, which hands QML this
//! instance through create(). It serves exactly twelve roles, and none of them
//! looks up an address label in the wallet: a label is the record's snapshot.
//!
//! Only a window of the rows is in the GUI: near the visible ones, near a row
//! just found, or the first 200 after an attach or a Reset. For any other row
//! `loaded` is false and the other roles give an empty value of their type.
//!
//! A change of the filter or of the sort, and the search for a transaction's
//! row, run on the call runner's serial lane. The DetailedTxModel calls the
//! transaction source on the GUI thread: its constructor registers the view and
//! reads the first rows; a Reset reads rows again, and so does a change of the
//! visible rows or a found row when rows it needs are not held; its destructor
//! unregisters the view.
class TransactionHistory : public QIdentityProxyModel
{
    Q_OBJECT
    QML_NAMED_ELEMENT(TransactionHistory)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(QStringList dateChoices READ dateChoices CONSTANT)
    Q_PROPERTY(QStringList typeChoices READ typeChoices CONSTANT)
    Q_PROPERTY(int dateIndex READ dateIndex WRITE setDateIndex NOTIFY dateIndexChanged)
    Q_PROPERTY(int typeIndex READ typeIndex WRITE setTypeIndex NOTIFY typeIndexChanged)
    Q_PROPERTY(QString searchText READ searchText WRITE setSearchText NOTIFY searchTextChanged)
    Q_PROPERTY(QString minAmountText READ minAmountText WRITE setMinAmountText NOTIFY minAmountTextChanged)
    Q_PROPERTY(int sortIndex READ sortIndex NOTIFY sortChanged)
    Q_PROPERTY(bool sortAscending READ sortAscending NOTIFY sortChanged)
    Q_PROPERTY(int currentRow READ currentRow WRITE setCurrentRow NOTIFY currentRowChanged)

public:
    enum Role {
        LoadedRole = Qt::UserRole + 1,
        StatusIconRole,
        StatusTextRole,
        DateRole,
        TypeTextRole,
        TypeIconRole,
        AddressTextRole,
        AmountTextRole,
        NegativeRole,
        CountedRole,
        ToolTipTextRole,
        AccessibleTextRole,
    };

    //! `marker` identifies the provider that owns this instance.
    explicit TransactionHistory(int marker);
    ~TransactionHistory() override;

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static TransactionHistory* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! Sets every choice back to its default, builds the DetailedTxModel over
    //! `wallet`'s transaction source, which registers the default view, and
    //! serves it; follows the options model's unit and display-addresses
    //! option. The models and the runner must outlive the matching detach().
    void attach(WalletModel& wallet, OptionsModel* options, QmlCallRunner& runner);
    //! Stops serving and destroys the DetailedTxModel, so its destructor
    //! unregisters the view while the transaction source is alive. A detach()
    //! before attach() does nothing.
    void detach();

    //! Sorts by the column `index` (0 status, 1 date, 2 type, 3 address,
    //! 4 amount). The current row, or without one the first visible row, is
    //! current afterwards and showRow() names its new place. No row is current
    //! when it is not found or was not read yet, when the list keeps moving under
    //! the search, or when the filter changes meanwhile; a row chosen meanwhile
    //! stays if it was read.
    Q_INVOKABLE void setSort(int index, bool ascending);
    //! Makes the transaction `txid` (64 hex digits) current and emits
    //! showRow(). Does nothing for one the filters hide.
    Q_INVOKABLE void focusTransaction(const QString& txid);
    //! The list shows the rows `first` to `last`; they are read if needed.
    Q_INVOKABLE void reportVisibleRows(int first, int last);

    //! The time range of the date choice `date_index` on the day `today`, in
    //! seconds since the epoch.
    static std::pair<int64_t, int64_t> dateBounds(int date_index, const QDate& today);
    //! The FilterSpec type mask of the type choice `type_index`.
    static uint32_t typeMask(int type_index);
    //! A view change or a search for a row is on its way.
    bool busy() const { return m_change_in_flight || m_lookup_in_flight; }

    int marker() const { return m_marker; }
    QStringList dateChoices() const;
    QStringList typeChoices() const;
    int dateIndex() const { return m_date_index; }
    int typeIndex() const { return m_type_index; }
    QString searchText() const { return m_search_text; }
    QString minAmountText() const { return m_min_amount_text; }
    int sortIndex() const { return m_sort_index; }
    bool sortAscending() const { return m_ascending; }
    int currentRow() const { return m_current_row; }

    void setDateIndex(int index);
    void setTypeIndex(int index);
    void setSearchText(const QString& text);
    void setMinAmountText(const QString& text);
    //! A user's choice of a row; -1 for none.
    void setCurrentRow(int row);

    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

signals:
    void dateIndexChanged();
    void typeIndexChanged();
    void searchTextChanged();
    void minAmountTextChanged();
    void sortChanged();
    void currentRowChanged();
    //! The list should bring `row` into view.
    void showRow(int row);

private:
    //! A transaction the list looks for; an idx below 0 means any of its parts.
    struct Wanted {
        uint256 hash;
        int idx{-1};
        bool operator==(const Wanted& other) const { return hash == other.hash && idx == other.idx; }
    };

    void resetState();
    //! The current row's transaction, or without a current row that of the
    //! first visible one. None when that row was not read yet.
    std::optional<Wanted> currentOrFirstVisibleKey() const;
    void setCurrent(int row);
    //! Takes the current row's transaction once the row has been read.
    void rememberCurrentKey();
    //! Follows the persistent index after the rows moved.
    void updateCurrentRow();
    void onViewReset();
    void onDisplayUnitChanged();
    //! Re-reads the address text of every row when the changed options rows
    //! include the display-addresses option, which has no signal of its own.
    void onOptionsDataChanged(const QModelIndex& top_left, const QModelIndex& bottom_right);

    void filterChanged();
    void postViewChange();
    void deliverViewChange(uint64_t epoch);
    void postLookup();
    void deliverLookup(uint64_t epoch, const Wanted& wanted, int row);

    int m_marker;
    WalletModel* m_wallet{nullptr};
    OptionsModel* m_options{nullptr};
    QmlCallRunner* m_runner{nullptr};
    std::unique_ptr<DetailedTxModel> m_source;
    std::vector<QMetaObject::Connection> m_connections;
    //! Moved by every detach(); a delivery of an earlier epoch does nothing.
    uint64_t m_epoch{0};

    int m_date_index{0};
    int m_type_index{0};
    QString m_search_text;
    QString m_min_amount_text;
    int m_sort_index{1};
    bool m_ascending{false};
    //! The filter the choices above add up to.
    GRC::FilterSpec m_spec;

    //! The current row on this proxy. It follows the inserts and removes of
    //! other rows; a row that moves is removed and inserted, and is lost.
    QPersistentModelIndex m_current;
    //! Its transaction, from the first time its row is held.
    std::optional<Wanted> m_current_key;
    //! The row currentRowChanged() was last emitted for.
    int m_current_row{-1};
    int m_first_visible{-1};

    //! The transaction a sort keeps in view, or the one chosen while a view
    //! change is on its way.
    std::optional<Wanted> m_anchor;
    //! The transaction focusTransaction() was asked for. A lookup serves it
    //! first.
    std::optional<Wanted> m_focus;
    int m_lookup_tries{0};
    bool m_lookup_in_flight{false};
    bool m_change_in_flight{false};
    bool m_filter_dirty{false};
    bool m_sort_dirty{false};
};

static_assert(!std::is_default_constructible_v<TransactionHistory>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_TRANSACTIONHISTORY_H
