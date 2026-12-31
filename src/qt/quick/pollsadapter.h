// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_POLLSADAPTER_H
#define BITCOIN_QT_QUICK_POLLSADAPTER_H

#include <qt/quick/polllistmodel.h>

#include <QtQml/qqmlregistration.h>

#include <QAbstractItemModel>
#include <QMetaObject>
#include <QObject>
#include <QSet>
#include <QSortFilterProxyModel>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>
#include <QtGlobal>

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <type_traits>
#include <vector>

class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class OptionsModel;
class VotingModel;

namespace interfaces {
class VotingManager;
} // namespace interfaces

//! The QML singleton `Polls`: the active and the completed polls, with the
//! page's search, sort and tab, which outlive the page. It is owned by
//! QmlProvider, which hands QML this instance through create().
//!
//! The polls are read with VotingManager::buildPollTable on the call runner's
//! pooled lane, because a read can take minutes. Each list has at most one
//! read in flight; a trigger that arrives meanwhile causes one more. As in the
//! Widgets voting page, the active polls are read when polls become available,
//! on a new poll or vote and every minute, and the completed ones only by
//! refresh(). While VotingModel::available() is false nothing is read and the
//! lists keep what they had. A read that fails is logged and keeps the lists;
//! one that lost the connection is the runner's to report.
//!
//! It also tells what the Widgets front end tells of polls with notices, while
//! the user has them enabled: a new poll, and once per run each poll that is
//! about to end without the user's vote.
class PollsAdapter : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(Polls)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(bool available READ available NOTIFY availableChanged)
    Q_PROPERTY(QAbstractItemModel* activePolls READ activePolls CONSTANT)
    Q_PROPERTY(QAbstractItemModel* completedPolls READ completedPolls CONSTANT)
    Q_PROPERTY(int activeCount READ activeCount NOTIFY countsChanged)
    Q_PROPERTY(int completedCount READ completedCount NOTIFY countsChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool completedShown READ completedShown WRITE setCompletedShown NOTIFY completedShownChanged)
    Q_PROPERTY(QString searchText READ searchText WRITE setSearchText NOTIFY searchTextChanged)
    Q_PROPERTY(QStringList columnNames READ columnNames CONSTANT)
    Q_PROPERTY(int sortColumn READ sortColumn NOTIFY sortChanged)
    Q_PROPERTY(bool sortAscending READ sortAscending NOTIFY sortChanged)

public:
    //! `marker` identifies the provider that owns this instance; tick() runs
    //! every `tick_interval` while attached.
    explicit PollsAdapter(int marker, std::chrono::milliseconds tick_interval = std::chrono::seconds(60));

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static PollsAdapter* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! Starts with empty lists, and reads the active polls if polls are
    //! available. The model, the manager and the runner must outlive the
    //! matching detach().
    //! `is_disconnect` recognises a lost connection to the core by the text of
    //! the exception.
    void attach(VotingModel& voting, interfaces::VotingManager& voting_manager, QmlCallRunner& runner,
                std::function<bool(const std::string&)> is_disconnect);
    //! Disconnects and stops the timer; a read still in flight delivers
    //! nothing. The lists are kept. A detach() before attach() does nothing.
    void detach();

    //! Reads the polls of the tab on show.
    Q_INVOKABLE void refresh();
    //! Sorts both lists by `column`, a PollListModel::Column: ascending, or the
    //! other way round when they are sorted by it already.
    Q_INVOKABLE void chooseSort(int column);
    //! The poll `id` as plain values for a window: a copy that later reads do
    //! not change. Empty when no list holds the poll.
    Q_INVOKABLE QVariantMap snapshot(const QString& id) const;

    //! What the timer does: tells the remaining times anew, reads the active
    //! polls and gives notice of those about to end, among the ones held now
    //! and, once the read has been delivered, among the ones it found.
    void tick();
    //! Replaces the system clock, which tells Unix seconds.
    void setClock(std::function<qint64()> clock);

    int marker() const { return m_marker; }
    bool available() const { return m_available; }
    QAbstractItemModel* activePolls() { return &m_active.view; }
    QAbstractItemModel* completedPolls() { return &m_completed.view; }
    //! How many polls the last read found, whatever the search hides; -1
    //! while the list has not been read.
    int activeCount() const { return m_active.count(); }
    int completedCount() const { return m_completed.count(); }
    //! Whether the polls of the tab on show are being read.
    bool busy() const { return shown().in_flight; }
    bool completedShown() const { return m_completed_shown; }
    void setCompletedShown(bool shown);
    QString searchText() const { return m_search_text; }
    void setSearchText(const QString& text);
    QStringList columnNames() const { return PollListModel::columnNames(); }
    int sortColumn() const { return m_sort_column; }
    bool sortAscending() const { return m_sort_ascending; }

signals:
    void availableChanged();
    void countsChanged();
    void busyChanged();
    void completedShownChanged();
    void searchTextChanged();
    void sortChanged();
    //! A notice to show the user. The text can hold polls' titles, which anyone
    //! can write, so it is plain text.
    void notice(const QString& title, const QString& text);

private:
    //! One tab: its polls, the sorted and searched view of them, and its read.
    struct List
    {
        explicit List(int filter_flags) : flags(filter_flags) {}
        int count() const { return read ? model.rowCount() : -1; }

        const int flags;
        PollListModel model;
        QSortFilterProxyModel view;
        //! A read has been delivered since the list was last emptied.
        bool read{false};
        bool in_flight{false};
        //! A trigger arrived while a read was in flight.
        bool dirty{false};
        //! The polls voted on since the read in flight was posted.
        QSet<QString> voted;
    };
    struct ReadResult;

    const List& shown() const { return m_completed_shown ? m_completed : m_active; }
    void onAvailableChanged();
    void onNewPoll();
    void onNewVote(const QString& id);
    //! Gives one notice of the active polls that are about to end.
    void nameExpiring();
    void readActive() { postRead(m_active); }
    void postRead(List& list);
    void deliverRead(List& list, uint64_t epoch, const ReadResult& result);
    void empty(List& list);
    void applySort();

    int m_marker;
    VotingModel* m_voting{nullptr};
    OptionsModel* m_options{nullptr};
    interfaces::VotingManager* m_voting_manager{nullptr};
    QmlCallRunner* m_runner{nullptr};
    std::function<bool(const std::string&)> m_is_disconnect;
    std::vector<QMetaObject::Connection> m_connections;
    QTimer m_tick_timer;
    std::function<qint64()> m_clock;
    //! Moved by every attach() and detach(); a delivery of an earlier epoch
    //! does nothing.
    uint64_t m_epoch{0};
    List m_active;
    List m_completed;
    bool m_available{false};
    //! The ids of the polls a notice has named; kept for the life of the process.
    QSet<QString> m_named;
    //! The next active polls that arrive are to be judged for a notice. Set by
    //! the timer, and kept when its read fails.
    bool m_name_after_read{false};
    bool m_completed_shown{false};
    QString m_search_text;
    int m_sort_column{PollListModel::Expiration};
    bool m_sort_ascending{true};
};

static_assert(!std::is_default_constructible_v<PollsAdapter>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_POLLSADAPTER_H
