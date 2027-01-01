// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_DEBUGINFO_H
#define BITCOIN_QT_QUICK_DEBUGINFO_H

#include <QtQml/qqmlregistration.h>

#include <QAbstractItemModel>
#include <QAbstractListModel>
#include <QByteArray>
#include <QHash>
#include <QMetaObject>
#include <QModelIndex>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant>

#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

class ClientModel;
class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class ShellAdapter;

//! The scraper's log messages, the oldest first, under the role `line`: the last
//! 10000. The Widgets tab keeps 10000 lines, and a message can have several.
class ScraperLogModel : public QAbstractListModel
{
    Q_OBJECT

public:
    using QAbstractListModel::QAbstractListModel;

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    //! Adds a line, and drops the oldest one when there are too many.
    void append(const QString& line);

private:
    QStringList m_lines;
};

//! The QML singleton `DebugInfo`: the facts of the debug window's Information
//! tab, the scraper log, the command-line options text and the debug log
//! button. It is owned by QmlProvider, which hands QML this instance through
//! create(). The node's version and debug log path are read at each attach, on
//! the call runner's serial lane; with a connection to the core the path is the
//! one Shell was told. Everything else comes from the client model and this
//! process, without a node call.
class DebugInfo : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(DebugInfo)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(QString clientName READ clientName NOTIFY factsChanged)
    Q_PROPERTY(QString clientVersion READ clientVersion NOTIFY factsChanged)
    Q_PROPERTY(QString openSslVersion READ openSslVersion NOTIFY factsChanged)
    Q_PROPERTY(QString qtVersion READ qtVersion NOTIFY factsChanged)
    Q_PROPERTY(QString boostVersion READ boostVersion NOTIFY factsChanged)
    Q_PROPERTY(QString startupTime READ startupTime NOTIFY factsChanged)
    Q_PROPERTY(QString lastBlockTimeText READ lastBlockTimeText NOTIFY lastBlockTimeTextChanged)
    Q_PROPERTY(QAbstractItemModel* scraperLog READ scraperLog CONSTANT)
    Q_PROPERTY(QString commandLineHelpHeader READ commandLineHelpHeader CONSTANT)
    Q_PROPERTY(QString commandLineHelpOptions READ commandLineHelpOptions CONSTANT)

public:
    //! `marker` identifies the provider that owns this instance; `shell` tells
    //! the core's paths and shows openDebugLog()'s messages, and must outlive
    //! this object.
    DebugInfo(int marker, ShellAdapter& shell);

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static DebugInfo* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! Fills the facts, follows the model's blocks and scraper log, and posts
    //! the serial read of the node's version and paths. The model and the runner
    //! must outlive the matching detach().
    void attach(ClientModel& client, QmlCallRunner& runner);
    //! A read still in flight delivers nothing; the texts and the log are kept.
    //! A detach() before attach() does nothing.
    void detach();

    //! Opens the core's debug log with the platform's handler, at the path the
    //! core reports. False when it was not opened, which Shell's coreMessage
    //! tells; also while the path is not known, with no message.
    Q_INVOKABLE bool openDebugLog();

    int marker() const { return m_marker; }
    QString clientName() const { return m_client_name; }
    QString clientVersion() const { return m_client_version; }
    QString openSslVersion() const { return m_openssl_version; }
    QString qtVersion() const { return m_qt_version; }
    QString boostVersion() const { return m_boost_version; }
    QString startupTime() const { return m_startup_time; }
    QString lastBlockTimeText() const { return m_last_block_time_text; }
    QAbstractItemModel* scraperLog() { return &m_scraper_log; }
    //! The two texts of GUIUtil::HelpMessageBox, built at the first read.
    QString commandLineHelpHeader();
    QString commandLineHelpOptions();

signals:
    void factsChanged();
    void lastBlockTimeTextChanged();

private:
    struct NodeFacts;

    void deliverNodeFacts(uint64_t epoch, const NodeFacts& facts);
    //! Reads the pushed state; no node call.
    void updateLastBlockTime();
    void buildCommandLineHelp();

    int m_marker;
    ShellAdapter& m_shell;
    ClientModel* m_client{nullptr};
    QmlCallRunner* m_runner{nullptr};
    std::vector<QMetaObject::Connection> m_connections;
    //! Moved by every detach(); a delivery of an earlier epoch does nothing.
    uint64_t m_epoch{0};

    QString m_client_name;
    QString m_client_version;
    QString m_openssl_version;
    QString m_qt_version;
    QString m_boost_version;
    QString m_startup_time;
    QString m_last_block_time_text;
    //! The debug log's path as the node told it; empty until then.
    std::string m_node_debug_log;
    ScraperLogModel m_scraper_log;
    QString m_help_header;
    QString m_help_options;
};

static_assert(!std::is_default_constructible_v<DebugInfo>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_DEBUGINFO_H
