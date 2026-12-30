// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_DIAGNOSTICSADAPTER_H
#define BITCOIN_QT_QUICK_DIAGNOSTICSADAPTER_H

#include <QtQml/qqmlregistration.h>

#include <QAbstractItemModel>
#include <QAbstractListModel>
#include <QByteArray>
#include <QHash>
#include <QList>
#include <QModelIndex>
#include <QObject>
#include <QString>
#include <QVariant>
#include <QtGlobal>

#include <cstdint>
#include <type_traits>
#include <vector>

class ClientModel;
class QmlCallRunner;
class QQmlEngine;
class QJSEngine;

namespace interfaces {
struct DiagnosticResult;
class Node;
} // namespace interfaces

//! The node's diagnostic tests, one row each, in the order of
//! interfaces::DiagnosticTest. Diagnostics is its one writer.
class DiagnosticRowsModel : public QAbstractListModel
{
    Q_OBJECT

public:
    enum Role { TestIdRole = Qt::UserRole + 1, StatusRole, ResultTextRole, TipTextRole };

    struct Row {
        int status{0}; //!< A Diagnostics::Status.
        QString result_text;
        QString tip_text;
    };

    explicit DiagnosticRowsModel(QObject* parent = nullptr);

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    const QList<Row>& rows() const { return m_rows; }
    //! Replaces the row at `row` (a valid row).
    void setRow(int row, const Row& value);

private:
    QList<Row> m_rows;
};

//! The QML singleton `Diagnostics`: the diagnostics window's tests and their
//! outcome. It is owned by QmlProvider, which hands QML this instance through
//! create(). The tests run in the node, in one call on the call runner's pooled
//! lane, since some wait on the network.
class Diagnostics : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(Diagnostics)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(QAbstractItemModel* rows READ rows CONSTANT)
    Q_PROPERTY(bool running READ running NOTIFY runningChanged)
    Q_PROPERTY(Status overallStatus READ overallStatus NOTIFY overallChanged)
    Q_PROPERTY(QString overallText READ overallText NOTIFY overallChanged)
    Q_PROPERTY(QString overallTip READ overallTip NOTIFY overallChanged)

public:
    //! From NA on, in the order of DiagnosticsDialog::DiagnosticResult: the
    //! highest of the tests' is the overall result.
    enum Status { Unknown, Testing, NA, Passed, Warning, Failed };
    Q_ENUM(Status)

    //! `marker` identifies the provider that owns this instance.
    explicit Diagnostics(int marker);

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static Diagnostics* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! The model and the runner must outlive the matching detach(). A run left
    //! pending by an earlier attach, whose results are never delivered, is
    //! cleared.
    void attach(ClientModel& client, QmlCallRunner& runner);
    //! A run still in flight delivers nothing; the rows are kept. A detach()
    //! before attach() does nothing.
    void detach();

    //! Starts the tests and returns the run's id (from 1), or 0 when unattached,
    //! already running or refused by a closed runner.
    Q_INVOKABLE quint64 run();

    int marker() const { return m_marker; }
    QAbstractItemModel* rows() { return &m_rows; }
    bool running() const { return m_pending_run_id != 0; }
    Status overallStatus() const { return m_overall; }
    QString overallText() const;
    QString overallTip() const;

signals:
    void runningChanged();
    void overallChanged();

private:
    void deliverRun(uint64_t epoch, quint64 id, const std::vector<interfaces::DiagnosticResult>& results);
    //! Gives every row `status` and no result.
    void resetRows(Status status);
    //! Recomputes the overall result; emits on a change.
    void updateOverall();

    int m_marker;
    interfaces::Node* m_node{nullptr};
    QmlCallRunner* m_runner{nullptr};
    //! Moved by every detach(); a delivery of an earlier epoch does nothing.
    uint64_t m_epoch{0};
    DiagnosticRowsModel m_rows;
    Status m_overall{Unknown};
    quint64 m_next_run_id{0};
    quint64 m_pending_run_id{0};
};

static_assert(!std::is_default_constructible_v<Diagnostics>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_DIAGNOSTICSADAPTER_H
