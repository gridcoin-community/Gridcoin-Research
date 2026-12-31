// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_TRANSACTIONHISTORY_H
#define BITCOIN_QT_QUICK_TRANSACTIONHISTORY_H

#include <interfaces/wallet_tx_channel.h>
#include <interfaces/wallet_tx_filter.h>
#include <interfaces/wallet_tx_record.h>
#include <uint256.h>

#include <QtQml/qqmlregistration.h>

#include <QByteArray>
#include <QDate>
#include <QHash>
#include <QIdentityProxyModel>
#include <QMetaObject>
#include <QPersistentModelIndex>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariant>
#include <QtGlobal>

#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

class DetailedTxModel;
class OptionsModel;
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
//! A change of the filter or of the sort, the search for a transaction's row, and
//! the reads of an export's rows and of a transaction's details run on the call runner's serial lane; the export's
//! file is written on the pooled lane. The DetailedTxModel calls the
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
    Q_PROPERTY(int customDateIndex READ customDateIndex CONSTANT)
    Q_PROPERTY(QString rangeFrom READ rangeFrom NOTIFY rangeChanged)
    Q_PROPERTY(QString rangeTo READ rangeTo NOTIFY rangeChanged)
    Q_PROPERTY(QString rangeText READ rangeText NOTIFY rangeChanged)
    Q_PROPERTY(int typeIndex READ typeIndex WRITE setTypeIndex NOTIFY typeIndexChanged)
    Q_PROPERTY(QString searchText READ searchText WRITE setSearchText NOTIFY searchTextChanged)
    Q_PROPERTY(QString minAmountText READ minAmountText WRITE setMinAmountText NOTIFY minAmountTextChanged)
    Q_PROPERTY(int sortIndex READ sortIndex NOTIFY sortChanged)
    Q_PROPERTY(bool sortAscending READ sortAscending NOTIFY sortChanged)
    Q_PROPERTY(int currentRow READ currentRow WRITE setCurrentRow NOTIFY currentRowChanged)
    Q_PROPERTY(QString currentAddress READ currentAddress NOTIFY currentTextsChanged)
    Q_PROPERTY(QString currentLabel READ currentLabel NOTIFY currentTextsChanged)
    Q_PROPERTY(QString currentAmount READ currentAmount NOTIFY currentTextsChanged)
    Q_PROPERTY(QString currentTxId READ currentTxId NOTIFY currentTextsChanged)
    Q_PROPERTY(bool exporting READ exporting NOTIFY exportingChanged)
    Q_PROPERTY(bool exportFolderOnly READ exportFolderOnly NOTIFY exportFolderOnlyChanged)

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

    //! What became of a call of exportCsv().
    enum ExportAnswer {
        ExportStarted,
        ExportExists,     //!< The file is there, and the call did not allow replacing it.
        ExportBadPath,    //!< Not a full path of a file.
        ExportUnavailable //!< Unattached, another export runs, or the runner is closed.
    };
    Q_ENUM(ExportAnswer)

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
    //! `folder_only`: a typed path could lead into the sandbox the application runs
    //! in, so the page offers the folder dialog alone for an export.
    void attach(WalletModel& wallet, OptionsModel* options, QmlCallRunner& runner, bool folder_only);
    //! Stops serving and destroys the DetailedTxModel, so its destructor
    //! unregisters the view while the transaction source is alive. A detach()
    //! before attach() does nothing. An export ends without a signal. The
    //! runner's drain, which comes before this call at a quit, drops one whose
    //! file is not being written yet.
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

    //! Shows the days from `from` to `to`, both included, given as
    //! "yyyy-MM-dd", and makes customDateIndex() the date choice. False, and
    //! nothing changes, when one is no date or the end is before the start.
    Q_INVOKABLE bool setDateRange(const QString& from, const QString& to);

    //! Writes every transaction the filters show, in the list's order, to the
    //! CSV file `path`, which gets the suffix ".csv" when it has none. The filters
    //! and the sort are those set at this call. An export that has started ends
    //! with exportFinished(), unless detach() or a lost connection comes first.
    //! Without `replace` it fails when a file is there by the time of the write.
    Q_INVOKABLE TransactionHistory::ExportAnswer exportCsv(const QString& path, bool replace);
    //! The file that exportCsv(path) writes, for the user to read; empty when
    //! that is not a full path of a file.
    Q_INVOKABLE QString exportTarget(const QString& path) const;
    //! A path for an export: a file name in the user's documents folder, or the
    //! name alone with exportFolderOnly(), which exportCsv() refuses until a
    //! folder was chosen.
    Q_INVOKABLE QString suggestedExportPath() const;
    //! The file name of `path` in `folder`; empty when `folder` is no folder on
    //! this computer.
    Q_INVOKABLE QString exportPathIn(const QUrl& folder, const QString& path) const;
    //! Where a folder dialog starts for `path`.
    Q_INVOKABLE QUrl exportFolder(const QString& path) const;

    //! Reads the details of the current row's transaction from the wallet, also
    //! after that row moved or its transaction left the wallet, and ends with
    //! detailsReady(), unless a newer request, detach() or a lost connection comes
    //! first. A filter that hides the row leaves none current.
    Q_INVOKABLE void requestDetails();

    //! The time range of the date choice `date_index`, but for
    //! customDateIndex(), on the day `today`, in seconds since the epoch.
    static std::pair<int64_t, int64_t> dateBounds(int date_index, const QDate& today);
    //! The FilterSpec type mask of the type choice `type_index`.
    static uint32_t typeMask(int type_index);
    //! A view change or a search for a row is on its way.
    bool busy() const { return m_changes_in_flight > 0 || m_lookup_in_flight; }
    //! An export has started and its file is not written yet.
    bool exporting() const { return m_exporting; }
    bool exportFolderOnly() const { return m_folder_only; }

    int marker() const { return m_marker; }
    QStringList dateChoices() const;
    QStringList typeChoices() const;
    int dateIndex() const { return m_date_index; }
    //! The date choice whose days are the user's. Choosing it by its index shows
    //! the range set last, at first the day of attach() and the seven before it.
    int customDateIndex() const;
    //! The range set last, as "yyyy-MM-dd".
    QString rangeFrom() const;
    QString rangeTo() const;
    //! The same range for the user, in the short form of the locale.
    QString rangeText() const;
    int typeIndex() const { return m_type_index; }
    QString searchText() const { return m_search_text; }
    QString minAmountText() const { return m_min_amount_text; }
    int sortIndex() const { return m_sort_index; }
    bool sortAscending() const { return m_ascending; }
    int currentRow() const { return m_current_row; }

    //! The current row's transaction, also after its row was scrolled out of the
    //! rows held. Empty without a current row and until its row was read. The
    //! label is the record's snapshot; the amount is in the display unit, without
    //! brackets.
    QString currentAddress() const { return m_current_texts.address; }
    QString currentLabel() const { return m_current_texts.label; }
    QString currentAmount() const;
    QString currentTxId() const { return m_current_texts.txid; }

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
    void currentTextsChanged();
    void rangeChanged();
    void exportingChanged();
    void exportFolderOnlyChanged();
    //! The export that exportCsv() started has ended.
    void exportFinished(bool written);
    //! Comes before exportFinished() when the file was not written. Plain text:
    //! it holds the path.
    void exportFailed(const QString& title, const QString& text);
    //! The details the last requestDetails() asked for, as the Widgets page's HTML:
    //! every text of the wallet's is escaped in it. A text that says so when the
    //! wallet has none, or when no row was chosen.
    void detailsReady(const QString& html);
    //! The list should bring `row` into view.
    void showRow(int row);

private:
    //! A transaction the list looks for; an idx below 0 means any of its parts.
    struct Wanted {
        uint256 hash;
        int idx{-1};
        bool operator==(const Wanted& other) const { return hash == other.hash && idx == other.idx; }
    };

    //! What the actions on the current row use.
    struct Texts {
        QString address;
        QString label;
        QString txid;
        qint64 amount{0};
        bool operator==(const Texts& other) const
        {
            return address == other.address && label == other.label && txid == other.txid && amount == other.amount;
        }
    };

    void resetState();
    //! The current row's transaction, or without a current row that of the
    //! first visible one. None when that row was not read yet.
    std::optional<Wanted> currentOrFirstVisibleKey() const;
    void setCurrent(int row);
    //! Takes the current row's transaction and its texts whenever the row is
    //! held.
    void rememberCurrent();
    void setCurrentTexts(const Texts& texts);
    //! Follows the persistent index after the rows moved.
    void updateCurrentRow();
    void onViewReset();
    void onDisplayUnitChanged();
    //! Re-reads the address text of every row when the changed options rows
    //! include the display-addresses option, which has no signal of its own.
    void onOptionsDataChanged(const QModelIndex& top_left, const QModelIndex& bottom_right);

    void filterChanged();
    //! Posts the changes made since the last post. While one is in flight only
    //! `now` posts another; else the delivery of that one does.
    void postViewChange(bool now = false);
    void deliverViewChange(uint64_t epoch);
    void postLookup();
    void deliverLookup(uint64_t epoch, const Wanted& wanted, int row);
    void postWrite(const QString& path, std::shared_ptr<std::vector<TransactionRecord>> records, int unit, bool replace);
    void deliverWrite(const QString& path, bool written);
    void setExporting(bool exporting);
    void deliverDetails(const GRC::WalletTxDetail& detail);

    int m_marker;
    WalletModel* m_wallet{nullptr};
    OptionsModel* m_options{nullptr};
    QmlCallRunner* m_runner{nullptr};
    std::unique_ptr<DetailedTxModel> m_source;
    std::vector<QMetaObject::Connection> m_connections;
    //! Moved by every detach(); a delivery of an earlier epoch does nothing.
    uint64_t m_epoch{0};

    int m_date_index{0};
    QDate m_range_from;
    QDate m_range_to;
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
    //! Its texts, from the last time its row was held.
    Texts m_current_texts;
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
    int m_changes_in_flight{0};
    bool m_filter_dirty{false};
    bool m_sort_dirty{false};
    //! Moved by every requestDetails(); an earlier one's delivery does nothing.
    uint64_t m_details_request{0};
    bool m_exporting{false};
    bool m_folder_only{false};
};

static_assert(!std::is_default_constructible_v<TransactionHistory>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_TRANSACTIONHISTORY_H
