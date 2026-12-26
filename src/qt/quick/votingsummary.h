// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_VOTINGSUMMARY_H
#define BITCOIN_QT_QUICK_VOTINGSUMMARY_H

#include <QtQml/qqmlregistration.h>

#include <QMetaObject>
#include <QObject>
#include <QString>
#include <QTimer>

#include <chrono>
#include <cstdint>
#include <type_traits>
#include <vector>

class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class VotingModel;

namespace interfaces {
class VotingManager;
} // namespace interfaces

//! The QML singleton `VotingSummary`: the overview's current poll title. It is
//! owned by QmlProvider, which hands QML this instance through create(). The
//! title is VotingManager::currentPollTitle(), read on the call runner's
//! serial lane and shown by VotingModel::getCurrentPollTitle's rule (cut to 80
//! characters, '_' shown as ' '). While polls are available it is read at
//! attach, when they become available, on each new poll, and on a timer, as
//! the Widgets overview refreshes it. Polls wait for the sync:
//! VotingModel::available() is read on the GUI thread, and while it is false
//! no read is posted. When polls stop being available the title is emptied
//! without a read; if a read is in flight then, that happens once the read
//! is delivered, if polls are still unavailable. `available` follows the
//! model at once, so a view can say why there is no title.
class VotingSummary : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(VotingSummary)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(bool available READ available NOTIFY availableChanged)
    Q_PROPERTY(QString currentPollTitle READ currentPollTitle NOTIFY currentPollTitleChanged)

public:
    //! `marker` identifies the provider that owns this instance; the title is
    //! read again every `refresh_interval`.
    explicit VotingSummary(int marker, std::chrono::milliseconds refresh_interval = std::chrono::seconds(60));

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static VotingSummary* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! Reads the title and follows the polls' availability, new polls and the
    //! refresh timer. The model, the manager and the runner must outlive the
    //! matching detach().
    void attach(VotingModel& voting, interfaces::VotingManager& voting_manager, QmlCallRunner& runner);
    //! Disconnects, stops the timer; a read still in flight delivers nothing.
    //! The title is kept; available becomes false. A detach() before attach() does nothing.
    void detach();

    int marker() const { return m_marker; }
    //! VotingModel::available(); false while unattached.
    bool available() const { return m_available; }
    QString currentPollTitle() const { return m_current_poll_title; }

signals:
    void availableChanged();
    void currentPollTitleChanged();

private:
    struct TitleResult;

    void postRead();
    void deliverRead(uint64_t epoch, const TitleResult& result);
    void setAvailable(bool available);
    void setTitle(const QString& title);

    int m_marker;
    VotingModel* m_voting{nullptr};
    interfaces::VotingManager* m_voting_manager{nullptr};
    QmlCallRunner* m_runner{nullptr};
    std::vector<QMetaObject::Connection> m_connections;
    QTimer m_refresh_timer;
    //! Moved by every detach(); a delivery of an earlier epoch does nothing.
    uint64_t m_epoch{0};
    bool m_available{false};
    QString m_current_poll_title;
    bool m_read_in_flight{false};
    bool m_read_dirty{false};
};

static_assert(!std::is_default_constructible_v<VotingSummary>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_VOTINGSUMMARY_H
