// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/diagnosticsadapter.h>

#include <interfaces/node.h>
#include <qt/clientmodel.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>

#include <QCoreApplication>
#include <QJSEngine>

#include <algorithm>
#include <memory>

namespace {

//! DiagnosticTest is numbered from 0 without gaps, and CheckETTS is its last.
constexpr int TEST_COUNT = static_cast<int>(interfaces::DiagnosticTest::CheckETTS) + 1;

//! The dialog's mapping of interfaces::DiagnosticStatus.
Diagnostics::Status MapStatus(int status)
{
    switch (static_cast<interfaces::DiagnosticStatus>(status)) {
    case interfaces::DiagnosticStatus::FAIL: return Diagnostics::Failed;
    case interfaces::DiagnosticStatus::WARNING: return Diagnostics::Warning;
    case interfaces::DiagnosticStatus::PASS: return Diagnostics::Passed;
    case interfaces::DiagnosticStatus::NONE: return Diagnostics::NA;
    }
    return Diagnostics::NA;
}

//! DiagnosticsDialog::SetResultLabel's words.
QString StatusWord(Diagnostics::Status status)
{
    switch (status) {
    case Diagnostics::Unknown: return QString();
    case Diagnostics::Testing: return QCoreApplication::translate("DiagnosticsDialog", "Testing...");
    case Diagnostics::NA: return QCoreApplication::translate("DiagnosticsDialog", "N/A");
    case Diagnostics::Passed: return QCoreApplication::translate("DiagnosticsDialog", "Passed");
    case Diagnostics::Warning: return QCoreApplication::translate("DiagnosticsDialog", "Warning");
    case Diagnostics::Failed: return QCoreApplication::translate("DiagnosticsDialog", "Failed");
    }
    return QString();
}

} // namespace

DiagnosticRowsModel::DiagnosticRowsModel(QObject* parent)
    : QAbstractListModel(parent), m_rows(TEST_COUNT)
{
}

int DiagnosticRowsModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

QVariant DiagnosticRowsModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() >= m_rows.size()) return QVariant();
    const Row& row = m_rows.at(index.row());
    switch (role) {
    case TestIdRole: return index.row();
    case StatusRole: return row.status;
    case ResultTextRole: return row.result_text;
    case TipTextRole: return row.tip_text;
    }
    return QVariant();
}

QHash<int, QByteArray> DiagnosticRowsModel::roleNames() const
{
    return {
        {TestIdRole, QByteArrayLiteral("testId")},
        {StatusRole, QByteArrayLiteral("status")},
        {ResultTextRole, QByteArrayLiteral("resultText")},
        {TipTextRole, QByteArrayLiteral("tipText")},
    };
}

void DiagnosticRowsModel::setRow(int row, const Row& value)
{
    m_rows[row] = value;
    emit dataChanged(index(row), index(row));
}

Diagnostics::Diagnostics(int marker)
    : QObject(nullptr), m_marker(marker)
{
}

Diagnostics* Diagnostics::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("Diagnostics::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->diagnostics(), QJSEngine::CppOwnership);
    return &provider->diagnostics();
}

void Diagnostics::attach(ClientModel& client, QmlCallRunner& runner)
{
    m_node = &client.node();
    m_runner = &runner;
    if (m_pending_run_id == 0) return;
    m_pending_run_id = 0;
    resetRows(Unknown);
    emit runningChanged();
}

void Diagnostics::detach()
{
    ++m_epoch;
    m_node = nullptr;
    m_runner = nullptr;
}

quint64 Diagnostics::run()
{
    if (!m_node || !m_runner || m_pending_run_id != 0) return 0;

    interfaces::Node& node = *m_node;
    auto results = std::make_shared<std::vector<interfaces::DiagnosticResult>>();
    const uint64_t epoch = m_epoch;
    const quint64 id = m_next_run_id + 1;
    // Some of the tests wait on the network, so the pooled lane.
    if (!m_runner->postPooled([&node, results] { *results = node.runDiagnostics(); },
                              [this, results, epoch, id] { deliverRun(epoch, id, *results); })) {
        return 0;
    }
    m_next_run_id = id;
    m_pending_run_id = id;
    resetRows(Testing);
    emit runningChanged();
    return id;
}

void Diagnostics::deliverRun(uint64_t epoch, quint64 id, const std::vector<interfaces::DiagnosticResult>& results)
{
    if (epoch != m_epoch || id != m_pending_run_id) return;
    for (const interfaces::DiagnosticResult& result : results) {
        if (result.test_id < 0 || result.test_id >= TEST_COUNT) continue;
        const Status status = MapStatus(result.status);
        const QString text = QString::fromStdString(result.result_string);
        m_rows.setRow(result.test_id, {status, text.isEmpty() ? StatusWord(status) : text,
                                       QString::fromStdString(result.tip_string)});
    }
    updateOverall();
    m_pending_run_id = 0;
    emit runningChanged();
}

void Diagnostics::resetRows(Status status)
{
    for (int row = 0; row < TEST_COUNT; ++row) m_rows.setRow(row, {status, StatusWord(status), QString()});
    updateOverall();
}

void Diagnostics::updateOverall()
{
    // One row without a result keeps the whole at Testing, or at Unknown before
    // the first run and after an attach that cleared a cut-off run.
    int lowest = Failed;
    int highest = Unknown;
    for (const DiagnosticRowsModel::Row& row : m_rows.rows()) {
        lowest = std::min(lowest, row.status);
        highest = std::max(highest, row.status);
    }
    const Status overall = static_cast<Status>(lowest < NA ? lowest : highest);
    if (overall == m_overall) return;
    m_overall = overall;
    emit overallChanged();
}

QString Diagnostics::overallText() const
{
    return StatusWord(m_overall);
}

QString Diagnostics::overallTip() const
{
    // The texts of DiagnosticsDialog::DisplayOverallDiagnosticResult; none while a
    // result is missing.
    switch (m_overall) {
    case Warning:
        return QCoreApplication::translate(
            "DiagnosticsDialog", "One or more tests have generated a warning status. Wallet operation may be degraded. Please see "
                                 "the individual test tooltips for details and recommended action(s).");
    case Failed:
        return QCoreApplication::translate(
            "DiagnosticsDialog", "One or more tests have failed. Proper wallet operation may be significantly degraded or impossible. "
                                 "Please see the individual test tooltips for details and recommended action(s).");
    case Passed:
        return QCoreApplication::translate("DiagnosticsDialog", "All tests passed. Your wallet operation is normal.");
    case Unknown:
    case Testing:
    case NA:
        break;
    }
    return QString();
}
