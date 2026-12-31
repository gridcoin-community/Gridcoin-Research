// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/transactionhistory.h>

#include <interfaces/wallet_tx_channel.h>
#include <interfaces/wallet_tx_record.h>
#include <interfaces/wallet_tx_source.h>
#include <qt/bitcoinunits.h>
#include <qt/detailedtxmodel.h>
#include <qt/guiutil.h>
#include <qt/optionsmodel.h>
#include <qt/quick/historyexport.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/quick/transactionicons.h>
#include <qt/transactiondesc.h>
#include <qt/transactiontablemodel.h>
#include <qt/walletmodel.h>
#include <util/strencodings.h>

#include <QCoreApplication>
#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJSEngine>
#include <QLocale>
#include <QRegularExpression>
#include <QStandardPaths>

#include <iterator>
#include <string>

namespace {

//! The date choices, in the order the page lists them.
enum DateChoice {
    ALL_TIME,
    TODAY,
    THIS_WEEK,
    THIS_MONTH,
    LAST_MONTH,
    THIS_YEAR,
    CUSTOM,
    DATE_CHOICES
};

//! The filter's open ends.
constexpr int64_t MIN_DATE_SECS = 0;
constexpr int64_t MAX_DATE_SECS = 0xFFFFFFFF;

//! How often one sort or focus asks for its transaction's row while the list
//! keeps moving under the answer.
constexpr int MAX_LOOKUPS = 3;

int64_t StartOfDaySecs(const QDate& date)
{
    return GUIUtil::StartOfDay(date).toSecsSinceEpoch();
}

QString CleanPath(const QString& path)
{
    return QDir::cleanPath(QDir::fromNativeSeparators(path.trimmed()));
}

} // namespace

TransactionHistory::TransactionHistory(int marker)
    : QIdentityProxyModel(nullptr), m_marker(marker)
{
    connect(this, &QAbstractItemModel::rowsInserted, this, &TransactionHistory::updateCurrentRow);
    connect(this, &QAbstractItemModel::rowsRemoved, this, &TransactionHistory::updateCurrentRow);
    connect(this, &QAbstractItemModel::modelReset, this, &TransactionHistory::updateCurrentRow);
    connect(this, &QAbstractItemModel::dataChanged, this, &TransactionHistory::rememberCurrent);
}

TransactionHistory::~TransactionHistory()
{
    setSourceModel(nullptr);
    m_source.reset();
}

TransactionHistory* TransactionHistory::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("TransactionHistory::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->transactionHistory(), QJSEngine::CppOwnership);
    return &provider->transactionHistory();
}

void TransactionHistory::attach(WalletModel& wallet, OptionsModel* options, QmlCallRunner& runner, bool folder_only)
{
    m_wallet = &wallet;
    m_options = options;
    m_runner = &runner;
    resetState();
    m_folder_only = folder_only;
    m_date_index = ALL_TIME;
    m_range_to = QDate::currentDate();
    m_range_from = m_range_to.addDays(-7);
    m_type_index = 0;
    m_search_text.clear();
    m_min_amount_text.clear();
    m_sort_index = TransactionTableModel::Date;
    m_ascending = false;
    m_spec = GRC::FilterSpec{};

    if (options) {
        m_connections.push_back(
            connect(options, &OptionsModel::displayUnitChanged, this, &TransactionHistory::onDisplayUnitChanged));
        m_connections.push_back(
            connect(options, &OptionsModel::dataChanged, this, &TransactionHistory::onOptionsDataChanged));
        // As DetailedTxModel registers the view; the setting needs a restart.
        m_spec.show_orphans = options->getShowOrphans();
    }

    // Registers VIEW_DETAILED with the defaults above and reads its first rows,
    // on the GUI thread.
    m_source = std::make_unique<DetailedTxModel>(&wallet);
    connect(m_source.get(), &DetailedTxModel::viewReset, this, &TransactionHistory::onViewReset);
    setSourceModel(m_source.get());

    emit exportFolderOnlyChanged();
    emit rangeChanged();
    emit dateIndexChanged();
    emit typeIndexChanged();
    emit searchTextChanged();
    emit minAmountTextChanged();
    emit sortChanged();
    emit currentRowChanged();
}

void TransactionHistory::detach()
{
    for (const QMetaObject::Connection& connection : m_connections) disconnect(connection);
    m_connections.clear();
    ++m_epoch;
    resetState();
    setExporting(false);
    setCurrent(-1);
    // Stop serving before the model goes, so no view reads a dead source; the
    // DetailedTxModel's destructor unregisters VIEW_DETAILED.
    setSourceModel(nullptr);
    m_source.reset();
    m_wallet = nullptr;
    m_options = nullptr;
    m_runner = nullptr;
}

void TransactionHistory::resetState()
{
    m_anchor.reset();
    m_focus.reset();
    m_lookup_tries = 0;
    m_lookup_in_flight = false;
    m_changes_in_flight = 0;
    m_filter_dirty = false;
    m_sort_dirty = false;
    m_first_visible = -1;
}

QStringList TransactionHistory::dateChoices() const
{
    // The Widgets page's texts, in its translation context.
    return {
        QCoreApplication::translate("TransactionView", "All Time"),
        QCoreApplication::translate("TransactionView", "Today"),
        QCoreApplication::translate("TransactionView", "This week"),
        QCoreApplication::translate("TransactionView", "This month"),
        QCoreApplication::translate("TransactionView", "Last month"),
        QCoreApplication::translate("TransactionView", "This year"),
        QCoreApplication::translate("TransactionView", "Range..."),
    };
}

QStringList TransactionHistory::typeChoices() const
{
    QStringList names{QCoreApplication::translate("TransactionView", "All Types")};
    for (const auto& type : TransactionRecord::TYPES) names << TransactionTableModel::typeName(type);
    return names;
}

std::pair<int64_t, int64_t> TransactionHistory::dateBounds(int date_index, const QDate& today)
{
    const QDate month(today.year(), today.month(), 1);
    switch (date_index) {
    case TODAY:
        return {StartOfDaySecs(today), MAX_DATE_SECS};
    case THIS_WEEK:
        // The week starts on Monday.
        return {StartOfDaySecs(today.addDays(-(today.dayOfWeek() - 1))), MAX_DATE_SECS};
    case THIS_MONTH:
        return {StartOfDaySecs(month), MAX_DATE_SECS};
    case LAST_MONTH:
        return {StartOfDaySecs(month.addMonths(-1)), StartOfDaySecs(month)};
    case THIS_YEAR:
        return {StartOfDaySecs(QDate(today.year(), 1, 1)), MAX_DATE_SECS};
    default:
        return {MIN_DATE_SECS, MAX_DATE_SECS};
    }
}

uint32_t TransactionHistory::typeMask(int type_index)
{
    if (type_index < 1 || type_index > static_cast<int>(std::size(TransactionRecord::TYPES))) return GRC::ALL_TYPES;
    return GRC::TypeBit(*(std::begin(TransactionRecord::TYPES) + (type_index - 1)));
}

int TransactionHistory::customDateIndex() const
{
    return CUSTOM;
}

QString TransactionHistory::rangeFrom() const
{
    return m_range_from.toString(Qt::ISODate);
}

QString TransactionHistory::rangeTo() const
{
    return m_range_to.toString(Qt::ISODate);
}

QString TransactionHistory::rangeText() const
{
    const QLocale locale;
    return QStringLiteral("%1 - %2").arg(locale.toString(m_range_from, QLocale::ShortFormat),
                                         locale.toString(m_range_to, QLocale::ShortFormat));
}

bool TransactionHistory::setDateRange(const QString& from, const QString& to)
{
    const QDate first = QDate::fromString(from, QStringLiteral("yyyy-MM-dd"));
    const QDate last = QDate::fromString(to, QStringLiteral("yyyy-MM-dd"));
    if (!first.isValid() || !last.isValid() || last < first) return false;
    const bool other_choice = m_date_index != CUSTOM;
    m_date_index = CUSTOM;
    m_range_from = first;
    m_range_to = last;
    m_spec.date_from = StartOfDaySecs(first);
    // As the Widgets page: to the start of the next day.
    m_spec.date_to = StartOfDaySecs(last.addDays(1));
    filterChanged();
    emit rangeChanged();
    if (other_choice) emit dateIndexChanged();
    return true;
}

void TransactionHistory::setDateIndex(int index)
{
    if (index < 0 || index >= DATE_CHOICES) return;
    if (index == CUSTOM) {
        setDateRange(rangeFrom(), rangeTo());
        return;
    }
    // The present choice too: "Today" is another range on another day.
    const bool changed = index != m_date_index;
    m_date_index = index;
    const auto [from, to] = dateBounds(index, QDate::currentDate());
    m_spec.date_from = from;
    m_spec.date_to = to;
    filterChanged();
    if (changed) emit dateIndexChanged();
}

void TransactionHistory::setTypeIndex(int index)
{
    if (index < 0 || index > static_cast<int>(std::size(TransactionRecord::TYPES)) || index == m_type_index) return;
    m_type_index = index;
    m_spec.type_mask = typeMask(index);
    filterChanged();
    emit typeIndexChanged();
}

void TransactionHistory::setSearchText(const QString& text)
{
    if (text == m_search_text) return;
    m_search_text = text;
    m_spec.address_substr = text.toStdString();
    filterChanged();
    emit searchTextChanged();
}

void TransactionHistory::setMinAmountText(const QString& text)
{
    if (text == m_min_amount_text) return;
    m_min_amount_text = text;
    // In the unit of now: a later change of the unit does not read it again.
    const int unit = m_options ? m_options->getDisplayUnit() : static_cast<int>(BitcoinUnits::BTC);
    // Decimals finer than the unit's smallest step ask for the next step up: no
    // amount lies between the two.
    const QRegularExpressionMatch finer =
        QRegularExpression(QStringLiteral("^([0-9]*\\.[0-9]{%1})([0-9]+)$").arg(BitcoinUnits::decimals(unit))).match(text);
    qint64 amount = 0;
    if (!BitcoinUnits::parse(unit, finer.hasMatch() ? finer.captured(1) : text, &amount)) {
        amount = 0;
    } else if (finer.hasMatch() && finer.captured(2).count(QLatin1Char('0')) != finer.captured(2).size()) {
        ++amount;
    }
    m_spec.min_amount = amount;
    filterChanged();
    emit minAmountTextChanged();
}

void TransactionHistory::setCurrentRow(int row)
{
    if (row < -1 || row >= rowCount()) return;
    // The user chose, be it the row that is current already: no earlier sort or
    // focus moves the choice again, and none of their misses count for it.
    m_anchor.reset();
    m_focus.reset();
    m_lookup_tries = 0;
    if (row != m_current_row) setCurrent(row);
    // The Reset of a view change on its way clears the current row: its
    // lookup then brings the choice back, if its row was read by now and the
    // new filter shows it. Without a row the key is an earlier choice's.
    if (m_changes_in_flight > 0 && m_current_row >= 0) m_anchor = m_current_key;
}

void TransactionHistory::setCurrent(int row)
{
    m_current = row >= 0 ? QPersistentModelIndex(index(row, 0)) : QPersistentModelIndex();
    Wanted key;
    m_current_key.reset();
    if (m_source && m_source->keyAt(row, key.hash, key.idx)) m_current_key = key;
    // Without a key the texts stay empty until the row is read.
    if (!m_current_key) setCurrentTexts(Texts{});
    updateCurrentRow();
    rememberCurrent();
}

void TransactionHistory::rememberCurrent()
{
    Wanted key;
    if (!m_source || !m_source->keyAt(m_current_row, key.hash, key.idx)) return;
    if (!m_current_key) m_current_key = key;
    const QModelIndex row = m_source->index(m_current_row, 0);
    Texts texts;
    texts.address = row.data(TransactionTableModel::AddressRole).toString();
    texts.label = row.data(TransactionTableModel::RecordLabelRole).toString();
    texts.txid = row.data(TransactionTableModel::TxIDRole).toString();
    texts.amount = row.data(TransactionTableModel::AmountRole).toLongLong();
    setCurrentTexts(texts);
}

void TransactionHistory::setCurrentTexts(const Texts& texts)
{
    if (texts == m_current_texts) return;
    m_current_texts = texts;
    emit currentTextsChanged();
}

QString TransactionHistory::currentAmount() const
{
    if (m_current_texts.txid.isEmpty()) return QString();
    const int unit = m_options ? m_options->getDisplayUnit() : static_cast<int>(BitcoinUnits::BTC);
    return BitcoinUnits::format(unit, m_current_texts.amount);
}

void TransactionHistory::updateCurrentRow()
{
    const int row = m_current.isValid() ? m_current.row() : -1;
    // Its transaction has left the list, or a Reset came.
    if (row < 0) setCurrentTexts(Texts{});
    if (row == m_current_row) return;
    m_current_row = row;
    emit currentRowChanged();
}

std::optional<TransactionHistory::Wanted> TransactionHistory::currentOrFirstVisibleKey() const
{
    if (!m_source) return std::nullopt;
    Wanted key;
    if (m_source->keyAt(m_current_row, key.hash, key.idx)) return key;
    // The current row can have been scrolled out of the rows held. When it was
    // never read there is no key: another row is not the user's choice.
    if (m_current_row >= 0) return m_current_key;
    if (m_source->keyAt(m_first_visible, key.hash, key.idx)) return key;
    return std::nullopt;
}

void TransactionHistory::reportVisibleRows(int first, int last)
{
    if (!m_source || first < 0 || last < first) return;
    m_first_visible = first;
    m_source->onViewportChanged(first, last);
}

void TransactionHistory::setSort(int index, bool ascending)
{
    if (index < TransactionTableModel::Status || index > TransactionTableModel::Amount) return;
    if (index == m_sort_index && ascending == m_ascending) return;
    m_sort_index = index;
    m_ascending = ascending;
    // A key that is already remembered stays: the Reset of an earlier sort may
    // have cleared the current row by now.
    if (!m_anchor) m_anchor = currentOrFirstVisibleKey();
    m_lookup_tries = 0;
    m_sort_dirty = true;
    postViewChange();
    emit sortChanged();
}

void TransactionHistory::focusTransaction(const QString& txid)
{
    if (!m_wallet || txid.size() != 64) return;
    const std::string hex = txid.toStdString();
    if (!IsHex(hex)) return;
    m_focus = Wanted{uint256S(hex), -1};
    m_lookup_tries = 0;
    // With a view change on its way, its delivery looks instead.
    postLookup();
}

void TransactionHistory::filterChanged()
{
    // Other rows: the list starts at the top, as in the Widgets page.
    m_anchor.reset();
    m_focus.reset();
    m_filter_dirty = true;
    postViewChange();
}

void TransactionHistory::postViewChange(bool now)
{
    if (!m_wallet || !(m_filter_dirty || m_sort_dirty)) return;
    if (m_changes_in_flight > 0 && !now) return;
    interfaces::WalletTxSource& source = m_wallet->txSource();
    const bool filter = m_filter_dirty;
    const bool sort = m_sort_dirty;
    m_filter_dirty = false;
    m_sort_dirty = false;
    const int column = m_sort_index;
    const int order = m_ascending ? GRC::TXSORT_ASC : GRC::TXSORT_DESC;
    // The closure holds the source and plain values, never this adapter.
    const bool posted = m_runner->postSerial(
        [&source, filter, sort, spec = m_spec, column, order] {
            if (filter) source.setViewFilter(GRC::VIEW_DETAILED, spec);
            if (sort) source.setViewSort(GRC::VIEW_DETAILED, column, order);
        },
        [this, epoch = m_epoch] { deliverViewChange(epoch); });
    if (posted) {
        ++m_changes_in_flight;
    } else {
        // The runner is closed.
        m_anchor.reset();
        m_focus.reset();
    }
}

void TransactionHistory::deliverViewChange(uint64_t epoch)
{
    if (epoch != m_epoch) return;
    --m_changes_in_flight;
    if (m_changes_in_flight > 0 || m_filter_dirty || m_sort_dirty) {
        postViewChange();
        m_wallet->requestEventDrainSoon();
        return;
    }
    // Apply the change's Reset now, so that the lookup's answer and the rows
    // agree.
    m_wallet->drainEventQueue();
    postLookup();
}

void TransactionHistory::postLookup()
{
    if (!m_wallet || m_lookup_in_flight || m_changes_in_flight > 0 || m_filter_dirty || m_sort_dirty) return;
    const std::optional<Wanted> wanted = m_focus ? m_focus : m_anchor;
    if (!wanted) return;
    interfaces::WalletTxSource& source = m_wallet->txSource();
    auto row = std::make_shared<int>(-1);
    m_lookup_in_flight = m_runner->postSerial(
        [&source, row, key = *wanted] { *row = source.rowForKey(GRC::VIEW_DETAILED, key.hash, key.idx); },
        [this, row, key = *wanted, epoch = m_epoch] { deliverLookup(epoch, key, *row); });
    if (!m_lookup_in_flight) {
        m_anchor.reset();
        m_focus.reset();
    }
}

void TransactionHistory::deliverLookup(uint64_t epoch, const Wanted& wanted, int row)
{
    if (epoch != m_epoch) return;
    m_lookup_in_flight = false;
    // A view change overtook this lookup: keep the key, its delivery looks
    // again.
    if (m_changes_in_flight > 0 || m_filter_dirty || m_sort_dirty) return;
    const std::optional<Wanted> now = m_focus ? m_focus : m_anchor;
    if (!now) return;
    if (!(*now == wanted)) {
        postLookup();
        return;
    }
    if (row >= 0) {
        // The answer is the store's row; bring the rows up to it before
        // comparing.
        m_wallet->drainEventQueue();
        m_source->ensureRowCached(row);
        uint256 hash;
        int idx{-1};
        if (m_source->keyAt(row, hash, idx) && hash == wanted.hash && (wanted.idx < 0 || idx == wanted.idx)) {
            m_anchor.reset();
            m_focus.reset();
            m_lookup_tries = 0;
            setCurrent(row);
            // A Reset armed a read of the top rows; this makes it read around
            // the row.
            m_source->onViewportChanged(row, row);
            emit showRow(row);
            return;
        }
        if (++m_lookup_tries < MAX_LOOKUPS) {
            postLookup();
            return;
        }
    }
    // Absent, filtered out, or the list moved under every try.
    m_lookup_tries = 0;
    if (m_focus) {
        m_focus.reset();
        postLookup(); // a sort's key may still wait
        return;
    }
    m_anchor.reset();
    setCurrent(-1);
}

void TransactionHistory::setExporting(bool exporting)
{
    if (exporting == m_exporting) return;
    m_exporting = exporting;
    emit exportingChanged();
}

TransactionHistory::ExportAnswer TransactionHistory::exportCsv(const QString& path, bool replace)
{
    if (!m_wallet || m_exporting) return ExportUnavailable;
    const QString target = exportTarget(path);
    if (target.isEmpty()) return ExportBadPath;
    if (QFileInfo::exists(target) && !replace) return ExportExists;

    // Before the read on the same lane, so that the file has the rows of the
    // filters and the sort set by now.
    postViewChange(true);
    interfaces::WalletTxSource& source = m_wallet->txSource();
    auto records = std::make_shared<std::vector<TransactionRecord>>();
    const int unit = m_options ? m_options->getDisplayUnit() : static_cast<int>(BitcoinUnits::BTC);
    if (!m_runner->postSerial([&source, records] { *records = source.getAllRows(GRC::VIEW_DETAILED).records; },
                              [this, epoch = m_epoch, target, records, unit, replace] {
                                  if (epoch == m_epoch) postWrite(target, records, unit, replace);
                              })) {
        return ExportUnavailable;
    }
    setExporting(true);
    return ExportStarted;
}

void TransactionHistory::postWrite(const QString& path, std::shared_ptr<std::vector<TransactionRecord>> records, int unit, bool replace)
{
    auto written = std::make_shared<bool>(false);
    // The composition root waits for the global pool at quit, so a file whose
    // write has begun is finished.
    if (!m_runner->postPooled([path, records, unit, replace, written] { *written = WriteHistoryCsv(path, *records, unit, replace); },
                              [this, epoch = m_epoch, path, written] {
                                  if (epoch == m_epoch) deliverWrite(path, *written);
                              })) {
        setExporting(false);
    }
}

void TransactionHistory::deliverWrite(const QString& path, bool written)
{
    setExporting(false);
    if (!written) {
        emit exportFailed(QCoreApplication::translate("TransactionView", "Error exporting"),
                          QCoreApplication::translate("TransactionView", "Could not write to file %1.")
                              .arg(path));
    }
    emit exportFinished(written);
}

void TransactionHistory::requestDetails()
{
    if (!m_wallet) return;
    const uint64_t request = ++m_details_request;
    if (!m_current_key && m_current_row >= 0) {
        // A row the list has not read yet.
        m_source->ensureRowCached(m_current_row);
        rememberCurrent();
    }
    if (!m_current_key) {
        deliverDetails({});
        return;
    }
    interfaces::WalletTxSource& source = m_wallet->txSource();
    auto detail = std::make_shared<GRC::WalletTxDetail>();
    (void)m_runner->postSerial([&source, key = *m_current_key, detail] { *detail = source.getRowDetail(key.hash, key.idx); },
                               [this, epoch = m_epoch, request, detail] {
                                   if (epoch == m_epoch && request == m_details_request) deliverDetails(*detail);
                               });
}

void TransactionHistory::deliverDetails(const GRC::WalletTxDetail& detail)
{
    const QString html = TransactionDesc::toHTML(detail);
    emit detailsReady(html.isEmpty() ? QCoreApplication::translate("TransactionDescDialog", "Transaction details unavailable.") : html);
}

QString TransactionHistory::exportTarget(const QString& path) const
{
    // A folder's path, also of a folder that is not there; CleanPath() drops the slash.
    if (QDir::fromNativeSeparators(path.trimmed()).endsWith(QLatin1Char('/'))) return QString();
    QFileInfo file(CleanPath(path));
    if (!file.isAbsolute() || file.isDir() || file.fileName().isEmpty()) return QString();
    if (file.suffix().isEmpty()) {
        const bool dot = file.fileName().endsWith(QLatin1Char('.'));
        file.setFile(file.filePath() + (dot ? QStringLiteral("csv") : QStringLiteral(".csv")));
    }
    return file.isDir() ? QString() : QDir::toNativeSeparators(file.filePath());
}

QString TransactionHistory::suggestedExportPath() const
{
    if (m_folder_only) return QStringLiteral("transactions.csv");
    QString folder = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
    if (folder.isEmpty() || !QFileInfo(folder).isDir()) folder = QDir::homePath();
    return QDir::toNativeSeparators(QDir(folder).filePath(QStringLiteral("transactions.csv")));
}

QString TransactionHistory::exportPathIn(const QUrl& folder, const QString& path) const
{
    const QString local = folder.toLocalFile();
    if (local.isEmpty() || !QFileInfo(local).isDir()) return QString();
    const QFileInfo file(CleanPath(path));
    const QString name = file.isDir() || file.fileName().isEmpty() ? QStringLiteral("transactions.csv") : file.fileName();
    return QDir::toNativeSeparators(QDir(local).filePath(name));
}

QUrl TransactionHistory::exportFolder(const QString& path) const
{
    const QFileInfo file(CleanPath(path));
    const bool usable = file.isAbsolute() && QFileInfo(file.absolutePath()).isDir();
    return QUrl::fromLocalFile(usable ? file.absolutePath() : QDir::homePath());
}

void TransactionHistory::onViewReset()
{
    // A remembered transaction gets its row from the lookup that follows its
    // view change. Nothing is posted here: the signal does not say which change
    // caused it.
    if (!m_anchor && !m_focus) setCurrent(-1);
}

void TransactionHistory::onDisplayUnitChanged()
{
    // The source's own signal names the Amount column; QML reads column 0.
    const int rows = rowCount();
    if (rows > 0) emit dataChanged(index(0, 0), index(rows - 1, 0), {AmountTextRole, AccessibleTextRole});
    if (!m_current_texts.txid.isEmpty()) emit currentTextsChanged();
}

void TransactionHistory::onOptionsDataChanged(const QModelIndex& top_left, const QModelIndex& bottom_right)
{
    const int option = OptionsModel::DisplayAddresses;
    if (top_left.row() > option || bottom_right.row() < option) return;
    const int rows = rowCount();
    if (rows > 0) emit dataChanged(index(0, 0), index(rows - 1, 0), {AddressTextRole});
}

QVariant TransactionHistory::data(const QModelIndex& index, int role) const
{
    if (!m_source || !index.isValid()) return QVariant();
    const QModelIndex source = mapToSource(index);
    if (!source.isValid()) return QVariant();

    uint256 hash;
    int idx{-1};
    const bool loaded = m_source->keyAt(source.row(), hash, idx);

    // A row outside the window gives an empty value of the role's own type, so
    // that no QML binding sees `undefined`.
    switch (role) {
    case LoadedRole:
        return loaded;
    case StatusIconRole:
        if (!loaded) return QString();
        return TransactionStatusIcon(source.data(TransactionTableModel::LiveStatusRole).toInt(),
                                     source.data(TransactionTableModel::StatusStepRole).toInt());
    case StatusTextRole:
        return source.data(TransactionTableModel::StatusTextRole).toString();
    case DateRole:
        return source.data(TransactionTableModel::DateRole).toDateTime();
    case TypeTextRole:
        return source.siblingAtColumn(TransactionTableModel::Type).data(Qt::DisplayRole).toString();
    case TypeIconRole:
        if (!loaded) return QString();
        return TransactionTypeIcon(source.data(TransactionTableModel::TypeRole).toInt(),
                                   source.data(TransactionTableModel::GeneratedTypeRole).toInt());
    case AddressTextRole:
        // The label is the record's snapshot: no wallet call per row.
        return source.data(TransactionTableModel::RecordAddressTextRole).toString();
    case AmountTextRole:
        return source.siblingAtColumn(TransactionTableModel::Amount).data(Qt::DisplayRole).toString();
    case NegativeRole:
        return source.data(TransactionTableModel::AmountRole).toLongLong() < 0;
    case CountedRole:
        return source.data(TransactionTableModel::ConfirmedRole).toBool();
    case ToolTipTextRole:
        return source.data(TransactionTableModel::RecordToolTipRole).toString();
    case AccessibleTextRole:
        return source.data(TransactionTableModel::RecordSummaryRole).toString();
    }
    return QVariant();
}

QHash<int, QByteArray> TransactionHistory::roleNames() const
{
    // Exactly these: the inherited set is Qt's defaults, and display and edit
    // on the address column reach the wallet for an address-book label.
    return {
        {LoadedRole, QByteArrayLiteral("loaded")},
        {StatusIconRole, QByteArrayLiteral("statusIcon")},
        {StatusTextRole, QByteArrayLiteral("statusText")},
        {DateRole, QByteArrayLiteral("date")},
        {TypeTextRole, QByteArrayLiteral("typeText")},
        {TypeIconRole, QByteArrayLiteral("typeIcon")},
        {AddressTextRole, QByteArrayLiteral("addressText")},
        {AmountTextRole, QByteArrayLiteral("amountText")},
        {NegativeRole, QByteArrayLiteral("negative")},
        {CountedRole, QByteArrayLiteral("counted")},
        {ToolTipTextRole, QByteArrayLiteral("toolTipText")},
        {AccessibleTextRole, QByteArrayLiteral("accessibleText")},
    };
}
