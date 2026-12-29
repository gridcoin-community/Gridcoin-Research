// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/debuginfo.h>

#include <clientversion.h>
#include <interfaces/node.h>
#include <qt/clientmodel.h>
#include <qt/quick/corefile.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/shelladapter.h>
#include <util.h>

#include <openssl/crypto.h>

#include <QCoreApplication>
#include <QDateTime>
#include <QJSEngine>

#include <memory>

namespace {

//! The scraper tab's maximumBlockCount in the Widgets debug window.
constexpr int SCRAPER_LOG_LINES = 10000;
constexpr int LINE_ROLE = Qt::UserRole + 1;

} // namespace

int ScraperLogModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_lines.size());
}

QVariant ScraperLogModel::data(const QModelIndex& index, int role) const
{
    if (role != LINE_ROLE || !index.isValid() || index.row() >= m_lines.size()) return QVariant();
    return m_lines.at(index.row());
}

QHash<int, QByteArray> ScraperLogModel::roleNames() const
{
    return {{LINE_ROLE, QByteArrayLiteral("line")}};
}

void ScraperLogModel::append(const QString& line)
{
    const int row = static_cast<int>(m_lines.size());
    beginInsertRows(QModelIndex(), row, row);
    m_lines.append(line);
    endInsertRows();
    if (m_lines.size() <= SCRAPER_LOG_LINES) return;
    beginRemoveRows(QModelIndex(), 0, 0);
    m_lines.removeFirst();
    endRemoveRows();
}

//! What the read at attach reads. A plain value.
struct DebugInfo::NodeFacts {
    std::string client_version;
    std::string debug_log;
};

DebugInfo::DebugInfo(int marker, ShellAdapter& shell)
    : QObject(nullptr), m_marker(marker), m_shell(shell)
{
}

DebugInfo* DebugInfo::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("DebugInfo::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->debugInfo(), QJSEngine::CppOwnership);
    return &provider->debugInfo();
}

void DebugInfo::attach(ClientModel& client, QmlCallRunner& runner)
{
    m_client = &client;
    m_runner = &runner;
    m_connections = {
        connect(&client, &ClientModel::numBlocksChanged, this, [this] { updateLastBlockTime(); }),
        connect(&client, &ClientModel::updateScraperLog, this,
                [this](const QString& message) { m_scraper_log.append(message); }),
    };

    // RPCConsole's constructor and setClientModel.
    m_client_name = client.clientName();
    m_openssl_version = QString::fromLatin1(OpenSSL_version(OPENSSL_VERSION));
    m_qt_version = QStringLiteral("Qt %1 (built against %2)")
                       .arg(QString::fromLatin1(qVersion()), QStringLiteral(QT_VERSION_STR));
    m_boost_version = client.formatBoostVersion();
    m_startup_time = client.formatClientStartupTime();
    emit factsChanged();
    updateLastBlockTime();

    interfaces::Node& node = client.node();
    auto facts = std::make_shared<NodeFacts>();
    const uint64_t epoch = m_epoch;
    // A closed runner refuses the post; the version and the path then stay as
    // they are.
    (void)m_runner->postSerial(
        [&node, facts] {
            facts->client_version = node.getClientVersion();
            facts->debug_log = node.getCorePaths().debug_log;
        },
        [this, facts, epoch] { deliverNodeFacts(epoch, *facts); });
}

void DebugInfo::detach()
{
    ++m_epoch;
    for (const QMetaObject::Connection& connection : m_connections) disconnect(connection);
    m_connections.clear();
    m_client = nullptr;
    m_runner = nullptr;
    m_node_debug_log.clear();
}

void DebugInfo::deliverNodeFacts(uint64_t epoch, const NodeFacts& facts)
{
    if (epoch != m_epoch) return;
    m_node_debug_log = facts.debug_log;
    m_client_version = QStringLiteral("%1-%2")
                           .arg(QString::fromStdString(facts.client_version), QString::number(CLIENT_VERSION_MINOR));
    emit factsChanged();
}

void DebugInfo::updateLastBlockTime()
{
    // Its two callers run only while attached.
    const QString text = m_client->getLastBlockDate().toString();
    if (text == m_last_block_time_text) return;
    m_last_block_time_text = text;
    emit lastBlockTimeTextChanged();
}

bool DebugInfo::openDebugLog()
{
    const GuiIpcInfo& info = m_shell.ipcInfo();
    const std::string& path = info.active ? info.core_paths.debug_log : m_node_debug_log;
    if (path.empty()) return false;
    return OpenCoreFile(m_shell, path, info.core_other_account, QCoreApplication::translate("QObject", "debug log"));
}

void DebugInfo::buildCommandLineHelp()
{
    if (!m_help_header.isEmpty()) return;
    // GUIUtil::HelpMessageBox's constructor.
    const auto translate = [](const char* text) { return QCoreApplication::translate("GUIUtil::HelpMessageBox", text); };
    m_help_header = QStringLiteral("gridcoinresearch ") + translate("version") + QStringLiteral(": ") +
                    QString::fromStdString(FormatFullVersion()) + QStringLiteral("\n\n") + translate("Usage:") +
                    QStringLiteral(" gridcoinresearch [") + translate("command-line options") + QStringLiteral("]\n");
    m_help_options = QString::fromStdString(gArgs.GetHelpMessage());
}

QString DebugInfo::commandLineHelpHeader()
{
    buildCommandLineHelp();
    return m_help_header;
}

QString DebugInfo::commandLineHelpOptions()
{
    buildCommandLineHelp();
    return m_help_options;
}
