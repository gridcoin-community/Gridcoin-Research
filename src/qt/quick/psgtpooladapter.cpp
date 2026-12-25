// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/psgtpooladapter.h>

#include <interfaces/gui_state.h>
#include <interfaces/node.h> // For ChangeType's enumerators.
#include <qt/bitcoinunits.h>
#include <qt/clientmodel.h>
#include <qt/guistatecache.h>
#include <qt/optionsmodel.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>

#include <QCoreApplication>
#include <QDateTime>
#include <QJSEngine>

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <set>
#include <utility>

namespace {

//! The row of `rows` with this revision, or null.
const interfaces::PSGTPoolRow* FindRevision(const std::vector<interfaces::PSGTPoolRow>& rows, const std::string& revision)
{
    const auto it = std::find_if(rows.begin(), rows.end(), [&revision](const interfaces::PSGTPoolRow& row) {
        return row.revision_hex == revision;
    });
    return it == rows.end() ? nullptr : &*it;
}

//! Whether the history holds the entry that left the pool as this revision.
bool IsRecorded(const PSGTPoolTableModel::History& history, const std::string& revision)
{
    return std::any_of(history.Rows().begin(), history.Rows().end(), [&revision](const PSGTPoolTableModel::Row& row) {
        return row.revision_hex == revision;
    });
}

} // namespace

//! A read's changes, with the wallet's answers, and the entries it found. A
//! plain value.
struct PsgtPool::Read {
    std::vector<Change> changes;
    PoolRows rows;
};

PsgtPool::PsgtPool(int marker)
    : QAbstractListModel(nullptr), m_marker(marker)
{
}

PsgtPool::~PsgtPool() = default;

PsgtPool* PsgtPool::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("PsgtPool::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->psgtPool(), QJSEngine::CppOwnership);
    return &provider->psgtPool();
}

void PsgtPool::attach(interfaces::PSGTPoolContext& context, ClientModel& client, QmlCallRunner& runner)
{
    m_context = &context;
    m_client = &client;
    m_options = client.getOptionsModel();
    m_runner = &runner;
    // A read posted by an earlier attach never delivers.
    m_read_in_flight = false;
    m_read_dirty = false;

    m_connections.push_back(connect(&client, &ClientModel::psgtPoolChanged, this, &PsgtPool::onPoolChanged));
    // Keeps the ages current as blocks arrive.
    m_connections.push_back(connect(&client, &ClientModel::numBlocksChanged, this, &PsgtPool::postRead));
    m_connections.push_back(connect(client.guiState(), &GuiStateCache::changed, this, &PsgtPool::updatePoolStatus));
    if (m_options) {
        m_connections.push_back(connect(m_options, &OptionsModel::displayUnitChanged, this, [this] {
            const int rows = rowCount();
            if (rows > 0) emit dataChanged(index(0, 0), index(rows - 1, 0), {AmountTextRole});
        }));
    }
    // A status pushed before this connected emits no signal.
    updatePoolStatus();
    postRead();
}

void PsgtPool::detach()
{
    for (const QMetaObject::Connection& connection : m_connections) disconnect(connection);
    m_connections.clear();
    ++m_epoch;
    m_changes.clear();
    m_context = nullptr;
    m_client = nullptr;
    m_options = nullptr;
    m_runner = nullptr;
}

void PsgtPool::updatePoolStatus()
{
    if (!m_client) return;
    // PSGTPoolPage::updateActiveState's rule and texts.
    const interfaces::PSGTPoolStatus& status = m_client->guiState()->snapshot().psgt_status;
    QString banner;
    if (!status.v15_enabled) {
        banner = QCoreApplication::translate("PSGTPoolPage", "The PSGT pool is not active yet: it activates with the "
                                                             "block v15 network upgrade. Pending multisig transactions "
                                                             "will appear here once it does.");
    } else if (status.out_of_sync) {
        banner = QCoreApplication::translate("PSGTPoolPage", "The PSGT pool is unavailable while this node is syncing. "
                                                             "Pending multisig transactions will appear here once the "
                                                             "node has caught up with the network.");
    }
    if (status.active == m_active && banner == m_banner_text) return;
    m_active = status.active;
    m_banner_text = banner;
    emit poolStatusChanged();
}

void PsgtPool::onPoolChanged(const QString& revision_hash, quint8 change_type, int reason)
{
    Change change;
    change.revision = revision_hash.toStdString();
    change.first = change_type == CT_NEW;
    change.removed = change_type == CT_DELETED;
    change.reason = reason;
    m_changes.push_back(std::move(change));
    postRead();
}

void PsgtPool::postRead()
{
    if (!m_context || !m_runner) return;
    if (m_read_in_flight) {
        m_read_dirty = true;
        return;
    }

    // The context outlives the call, since the lane is drained before it is
    // detached.
    interfaces::PSGTPoolContext& context = *m_context;
    auto read = std::make_shared<Read>();
    read->changes = std::exchange(m_changes, {});
    const uint64_t epoch = m_epoch;
    if (m_runner->postSerial(
            [&context, read] {
                for (Change& change : read->changes) {
                    if (!change.removed) change.wanted = context.walletMustSignRevision(change.revision);
                }
                read->rows = context.entries();
            },
            [this, read, epoch] {
                if (epoch == m_epoch) deliverRead(*read);
            })) {
        m_read_in_flight = true;
        m_read_dirty = false;
    }
}

void PsgtPool::deliverRead(const Read& read)
{
    m_read_in_flight = false;

    const std::vector<const interfaces::PSGTPoolRow*> removed = findRemoved(read);
    recordRemovals(read, removed);
    const int requests = countRequests(read, removed);

    beginResetModel();
    // `removed` points into the rows that move here, and is not used again.
    m_pooled_before = std::move(m_pooled);
    m_pooled = read.rows;
    m_rows.clear();
    for (const interfaces::PSGTPoolRow& row : m_pooled) m_rows.push_back(PSGTPoolTableModel::MapRow(row));
    m_rows.append(m_history.Rows());
    endResetModel();

    for (int i = 0; i < requests; ++i) {
        // BitcoinGUI::handlePSGTPoolChanged's texts.
        emit signatureRequested(QCoreApplication::translate("BitcoinGUI", "Multisig signature requested"),
                                QCoreApplication::translate("BitcoinGUI", "A multisig transaction is waiting for your signature. Open the "
                                                                          "PSGT pool to review and sign it."));
    }
    if (m_read_dirty) postRead();
}

std::vector<const interfaces::PSGTPoolRow*> PsgtPool::findRemoved(const Read& read) const
{
    std::vector<const interfaces::PSGTPoolRow*> removed;
    for (const Change& change : read.changes) {
        const interfaces::PSGTPoolRow* row = nullptr;
        if (change.removed) {
            row = FindRevision(m_pooled, change.revision);
            if (!row) row = FindRevision(m_pooled_before, change.revision);
            // Removed and submitted again before this read.
            if (!row) row = FindRevision(read.rows, change.revision);
        }
        removed.push_back(row);
    }
    return removed;
}

void PsgtPool::recordRemovals(const Read& read, const std::vector<const interfaces::PSGTPoolRow*>& removed)
{
    // The images that need no guess below: still pooled, or named by a removal.
    std::set<std::string> settled;
    for (const interfaces::PSGTPoolRow& row : read.rows) settled.insert(row.image_hex);
    for (const interfaces::PSGTPoolRow* row : removed) {
        if (row) settled.insert(row->image_hex);
    }

    for (std::size_t i = 0; i < read.changes.size(); ++i) {
        if (!read.changes[i].removed) continue;
        const interfaces::PSGTPoolRow* row = removed[i];
        if (!row) {
            // A revision that came and went between two reads. If exactly one
            // of this wallet's entries has left the pool with nothing to say
            // why, this is its removal.
            std::map<std::string, const interfaces::PSGTPoolRow*> unexplained;
            for (const PoolRows* rows : {&m_pooled, &m_pooled_before}) {
                for (const interfaces::PSGTPoolRow& gone : *rows) {
                    if (gone.relevance == interfaces::PSGTRelevance::NOT_MINE || settled.count(gone.image_hex)) continue;
                    if (IsRecorded(m_history, gone.revision_hex)) continue;
                    // The newer row of an image stays.
                    unexplained.emplace(gone.image_hex, &gone);
                }
            }
            if (unexplained.size() != 1) continue;
            row = unexplained.begin()->second;
            settled.insert(row->image_hex);
        }
        m_history.Add(PSGTPoolTableModel::MapRow(*row), read.changes[i].reason);
    }
}

int PsgtPool::countRequests(const Read& read, const std::vector<const interfaces::PSGTPoolRow*>& removed)
{
    std::vector<PSGTToastDamp::Entry> pool;
    for (const interfaces::PSGTPoolRow& row : read.rows) pool.push_back({row.revision_hex, row.tx_hash_hex});

    int requests = 0;
    for (std::size_t i = 0; i < read.changes.size(); ++i) {
        const Change& change = read.changes[i];
        if (change.removed) {
            // The rows were read after every change of the list, so the spend
            // that left may be back in them: it is forgotten all the same, and
            // so counts as the new request it is. Of an unknown revision the
            // spend is unknown too, so all of them are forgotten. That can
            // repeat a notice, and never loses one.
            std::vector<PSGTToastDamp::Entry> kept;
            if (removed[i]) {
                for (const PSGTToastDamp::Entry& entry : pool) {
                    if (entry.tx_hash_hex != removed[i]->tx_hash_hex) kept.push_back(entry);
                }
            }
            m_damp.Prune(kept);
        } else if (change.wanted && m_damp.ShouldToastRevision(pool, change.revision, change.first)) {
            ++requests;
        }
    }
    return requests;
}

int PsgtPool::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

QVariant PsgtPool::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() < 0 || index.row() >= rowCount()) return QVariant();
    const PSGTPoolTableModel::Row& row = m_rows.at(index.row());
    switch (role) {
    case StatusTextRole:
        return PSGTPoolTableModel::StatusText(row.status);
    case DestinationRole:
        return row.destination;
    case AmountTextRole: {
        const int unit = m_options ? m_options->getDisplayUnit() : static_cast<int>(BitcoinUnits::BTC);
        return BitcoinUnits::formatWithUnit(unit, row.amount);
    }
    case SignaturesTextRole:
        return PSGTPoolTableModel::SignaturesText(row);
    case AgeTextRole:
        return PSGTPoolTableModel::AgeText(row.time_received, QDateTime::currentSecsSinceEpoch());
    case AddressRole:
        return QString::fromStdString(row.image_address);
    case PooledRole:
        return row.in_pool;
    default:
        return QVariant();
    }
}

QHash<int, QByteArray> PsgtPool::roleNames() const
{
    return {
        {StatusTextRole, "statusText"},
        {DestinationRole, "destination"},
        {AmountTextRole, "amountText"},
        {SignaturesTextRole, "signaturesText"},
        {AgeTextRole, "ageText"},
        {AddressRole, "address"},
        {PooledRole, "pooled"},
    };
}
