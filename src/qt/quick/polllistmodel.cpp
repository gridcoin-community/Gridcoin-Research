// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/polllistmodel.h>

#include <amount.h>
#include <interfaces/voting.h>
#include <qt/guiutil.h>

#include <QCoreApplication>
#include <QDateTime>
#include <QObject>
#include <QVariantList>

#include <algorithm>
#include <cstddef>
#include <string>

namespace {

//! PollCard shows the time left in red below this.
constexpr qint64 URGENT_SECS = 3 * 24 * 60 * 60;

//! A text of the Widgets poll table, in its translation.
QString TableText(const char* text)
{
    return QCoreApplication::translate("PollTableDataModel", text);
}

QString DateText(qint64 secs)
{
    return GUIUtil::dateTimeStr(QDateTime::fromSecsSinceEpoch(secs));
}

QString Spaced(const std::string& text)
{
    return QString::fromStdString(text).replace(QLatin1Char('_'), QLatin1Char(' '));
}

//! The type is shown from version 3 on: before it every poll is a survey.
bool HasType(const PollRow& row)
{
    return row.version >= 3;
}

bool Weighs(const PollRow& row, interfaces::PollWeightType type)
{
    return row.weight_type == static_cast<int>(type) ||
           row.weight_type == static_cast<int>(interfaces::PollWeightType::BALANCE_AND_MAGNITUDE);
}

//! What the card shows of the wallet's own vote.
struct SelfVoteTexts
{
    QString answers;
    QString weights;
    QString percent;
};

SelfVoteTexts SelfVoteOf(const PollRow& row)
{
    if (!row.self_voted) {
        return {PollListModel::tr("No Vote"), QObject::tr("N/A"), QObject::tr("N/A")};
    }

    QStringList answers;
    QStringList weights;
    quint64 total = 0;
    for (const PollRow::SelfVote& vote : row.self_votes) {
        // The choice number comes from the network.
        if (vote.choice < 0 || static_cast<size_t>(vote.choice) >= row.choices.size()) continue;
        const quint64 weight = vote.weight / COIN;
        answers << row.choices[static_cast<size_t>(vote.choice)].label;
        weights << QString::number(weight);
        total += weight;
    }

    SelfVoteTexts texts{answers.join(QStringLiteral(", ")), weights.join(QStringLiteral(", ")), QString()};
    if (row.active_weight != 0) {
        texts.percent = QString::number(static_cast<double>(total) / static_cast<double>(row.active_weight) * 100.0,
                                        'f', 4) + QLatin1Char('%');
    }
    return texts;
}

QString AccessibleText(const PollRow& row)
{
    return TableText("Poll \"%1\", type %2, expires %3, top answer %4")
        .arg(row.title,
             HasType(row) ? row.type : TableText("(legacy)"),
             DateText(row.expiration),
             row.top_answer.isEmpty() ? TableText("none") : row.top_answer);
}

} // namespace

PollRow PollRow::From(const interfaces::PollTableItem& item)
{
    PollRow row;
    row.id = QString::fromStdString(item.txid);
    row.version = item.payload_version;
    row.type = QString::fromStdString(item.type_str);
    row.title = Spaced(item.title);
    row.question = Spaced(item.question);
    row.url = QString::fromStdString(item.url).trimmed();
    if (!row.url.startsWith(QLatin1String("http://")) && !row.url.startsWith(QLatin1String("https://"))) {
        row.url.prepend(QLatin1String("http://"));
    }
    row.start = item.start_time;
    row.expiration = item.expiration;
    row.duration = item.duration_days;
    row.weight_type = item.weight_type;
    row.weight_type_text = QString::fromStdString(item.weight_type_str);
    row.top_answer = Spaced(item.top_answer);
    row.votes = item.total_votes;
    row.total_weight = item.total_weight;
    row.active_weight = item.active_weight;
    row.percent_of_active = item.vote_percent_avw;
    row.validated = item.validated;
    row.finished = item.finished;
    row.multiple_choice = item.multiple_choice;
    for (const interfaces::PollAdditionalField& field : item.additional_fields) {
        row.fields.push_back({QString::fromStdString(field.name), QString::fromStdString(field.value), field.required});
    }
    for (const interfaces::PollChoiceResult& choice : item.choices) {
        row.choices.push_back({QString::fromStdString(choice.label), choice.weight});
    }
    row.self_voted = item.self_voted;
    for (const interfaces::PollSelfVoteResponse& response : item.self_vote_responses) {
        row.self_votes.push_back({response.choice_offset, response.weight});
    }
    return row;
}

PollListModel::PollListModel(QObject* parent)
    : QAbstractListModel(parent)
{
}

QStringList PollListModel::columnNames()
{
    return {TableText("Title"), TableText("Poll Type"), TableText("Duration"), TableText("Expiration"),
            TableText("Weight Type"), TableText("Votes"), TableText("Total Weight"),
            TableText("% of Active Vote Weight"), TableText("Validated"), TableText("Top Answer"),
            TableText("Stale Results")};
}

int PollListModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

QVariant PollListModel::data(const QModelIndex& index, int role) const
{
    if (!checkIndex(index, CheckIndexOption::IndexIsValid)) return QVariant();
    const PollRow& row = m_rows[static_cast<size_t>(index.row())];

    if (role >= SortRole && role < SortRole + ColumnCount) return sortValue(row, role - SortRole);

    switch (role) {
    case IdRole:
        return row.id;
    case Qt::DisplayRole:
    case TitleRole:
        return row.title;
    case TypeRole:
        return HasType(row) ? row.type : QString();
    case ExpirationRole:
        return DateText(row.expiration);
    case TopAnswerRole:
        return row.top_answer;
    case VotesRole:
        return QString::number(row.votes);
    case TotalWeightRole:
        return QString::number(row.total_weight);
    case ActiveWeightRole:
        return QString::number(row.active_weight);
    case PercentRole:
        // Without an active weight there is nothing to take a part of.
        return row.active_weight == 0 ? QString()
                                      : QString::number(row.percent_of_active, 'f', 4) + QLatin1Char('%');
    case MyVoteRole:
        return SelfVoteOf(row).answers;
    case MyWeightRole:
        return SelfVoteOf(row).weights;
    case MyPercentRole:
        return SelfVoteOf(row).percent;
    case BalanceRole:
        return Weighs(row, interfaces::PollWeightType::BALANCE);
    case MagnitudeRole:
        return Weighs(row, interfaces::PollWeightType::MAGNITUDE);
    case ValidRole:
        return row.validated.value_or(false);
    case InvalidRole:
        // A poll that still runs may yet get the weight it needs.
        return row.validated.has_value() && !*row.validated && row.finished;
    case StaleRole:
        return row.stale;
    case RemainingRole:
        return remainingText(row);
    case UrgentRole:
        return canVote(row) && row.expiration - m_now < URGENT_SECS;
    case CanVoteRole:
        return canVote(row);
    case Qt::AccessibleTextRole:
    case AccessibleTextRole:
        return AccessibleText(row);
    }
    return QVariant();
}

QHash<int, QByteArray> PollListModel::roleNames() const
{
    return {
        {IdRole, "pollId"},
        {TitleRole, "title"},
        {TypeRole, "typeText"},
        {ExpirationRole, "expirationText"},
        {TopAnswerRole, "topAnswer"},
        {VotesRole, "votesText"},
        {TotalWeightRole, "totalWeightText"},
        {ActiveWeightRole, "activeWeightText"},
        {PercentRole, "percentText"},
        {MyVoteRole, "myVoteText"},
        {MyWeightRole, "myWeightText"},
        {MyPercentRole, "myPercentText"},
        {BalanceRole, "weighsBalance"},
        {MagnitudeRole, "weighsMagnitude"},
        {ValidRole, "isValidated"},
        {InvalidRole, "isInvalid"},
        {StaleRole, "isStale"},
        {RemainingRole, "remainingText"},
        {UrgentRole, "isUrgent"},
        {CanVoteRole, "canVote"},
        {AccessibleTextRole, "accessibleText"},
    };
}

void PollListModel::merge(const std::vector<PollRow>& rows, const QSet<QString>& voted)
{
    QSet<QString> read;
    for (const PollRow& row : rows) read.insert(row.id);

    for (int i = rowCount() - 1; i >= 0; --i) {
        if (read.contains(m_rows[static_cast<size_t>(i)].id)) continue;
        beginRemoveRows(QModelIndex(), i, i);
        m_rows.erase(m_rows.begin() + i);
        endRemoveRows();
    }

    for (const PollRow& row : rows) {
        const bool stale = voted.contains(row.id);
        const int i = find(row.id);
        if (i < 0) {
            beginInsertRows(QModelIndex(), rowCount(), rowCount());
            m_rows.push_back(row);
            m_rows.back().stale = stale;
            endInsertRows();
            continue;
        }
        m_rows[static_cast<size_t>(i)] = row;
        m_rows[static_cast<size_t>(i)].stale = stale;
        emit dataChanged(index(i), index(i));
    }
}

void PollListModel::markStale(const QString& id)
{
    const int i = find(id);
    if (i < 0 || m_rows[static_cast<size_t>(i)].stale) return;
    m_rows[static_cast<size_t>(i)].stale = true;
    emit dataChanged(index(i), index(i));
}

void PollListModel::setNow(qint64 now)
{
    if (now == m_now) return;
    m_now = now;
    if (m_rows.empty()) return;
    emit dataChanged(index(0), index(rowCount() - 1), {RemainingRole, UrgentRole, CanVoteRole});
}

QStringList PollListModel::nameExpiring(qint64 now, double hours, QSet<QString>& named) const
{
    QStringList titles;
    for (const PollRow& row : m_rows) {
        if (row.finished || row.self_voted || named.contains(row.id)) continue;
        if (static_cast<double>(row.expiration - now) > hours * 3600.0) continue;
        named.insert(row.id);
        titles << row.title;
    }
    return titles;
}

QVariantMap PollListModel::snapshot(const QString& id) const
{
    const int i = find(id);
    if (i < 0) return QVariantMap();
    const PollRow& row = m_rows[static_cast<size_t>(i)];

    // The Widgets result dialog's order: the most weight first, and the
    // required fields first.
    std::vector<PollRow::Choice> choices = row.choices;
    std::stable_sort(choices.begin(), choices.end(),
                     [](const PollRow::Choice& a, const PollRow::Choice& b) { return a.weight > b.weight; });
    std::vector<PollRow::Field> fields = row.fields;
    std::stable_partition(fields.begin(), fields.end(), [](const PollRow::Field& field) { return field.required; });

    // A vote names an answer by its place in the poll's own order.
    QStringList ballot;
    for (const PollRow::Choice& choice : row.choices) ballot << choice.label;

    QVariantList choice_list;
    for (const PollRow::Choice& choice : choices) {
        QString percent_text;
        double bar = 0.0;
        // A poll without a vote has no parts and no top weight.
        if (row.total_weight != 0) {
            const double percent = 100.0 * static_cast<double>(choice.weight) / static_cast<double>(row.total_weight);
            percent_text = QString::number(percent, 'f', 2) + QLatin1Char('%');
            // The design's bar cannot draw a smaller part.
            if (percent >= 0.5 && choices.front().weight != 0) {
                bar = static_cast<double>(choice.weight) / static_cast<double>(choices.front().weight);
            }
        }
        choice_list << QVariantMap{
            {QStringLiteral("label"), choice.label},
            {QStringLiteral("weightText"), QString::number(choice.weight)},
            {QStringLiteral("percentText"), percent_text},
            {QStringLiteral("bar"), bar},
        };
    }
    QVariantList field_list;
    for (const PollRow::Field& field : fields) {
        field_list << QVariantMap{{QStringLiteral("name"), field.name}, {QStringLiteral("value"), field.value}};
    }

    return {
        {QStringLiteral("id"), row.id},
        {QStringLiteral("title"), row.title},
        {QStringLiteral("question"), row.question},
        {QStringLiteral("url"), row.url},
        {QStringLiteral("urlTarget"), GUIUtil::WebLinkTarget(row.url)},
        {QStringLiteral("startText"), DateText(row.start)},
        {QStringLiteral("expirationText"), DateText(row.expiration)},
        {QStringLiteral("topAnswer"), row.top_answer},
        {QStringLiteral("fields"), field_list},
        {QStringLiteral("choices"), choice_list},
        {QStringLiteral("multipleChoice"), row.multiple_choice},
        {QStringLiteral("ballot"), ballot},
    };
}

int PollListModel::find(const QString& id) const
{
    const auto it = std::find_if(m_rows.begin(), m_rows.end(), [&id](const PollRow& row) { return row.id == id; });
    return it == m_rows.end() ? -1 : static_cast<int>(it - m_rows.begin());
}

bool PollListModel::canVote(const PollRow& row) const
{
    // The core counts by the network's adjusted clock, this one by the
    // system's: a poll is over when either says so.
    return !row.finished && row.expiration >= m_now;
}

QString PollListModel::remainingText(const PollRow& row) const
{
    if (!canVote(row)) return QCoreApplication::translate("PollCard", "Voting finished.");
    return QObject::tr("%1 remaining.").arg(GUIUtil::formatNiceTimeOffset(row.expiration - m_now));
}

QVariant PollListModel::sortValue(const PollRow& row, int column) const
{
    switch (column) {
    case Title:
        return row.title;
    case PollType:
        return row.type;
    case Duration:
        return row.duration;
    case Expiration:
        return row.expiration;
    case WeightType:
        return row.weight_type_text;
    case TotalVotes:
        return row.votes;
    case TotalWeight:
        return row.total_weight;
    case PercentOfActive:
        return row.percent_of_active;
    case Validated:
        // A poll without the rule sorts before one that fails it.
        return row.validated ? static_cast<int>(*row.validated) : -1;
    case TopAnswer:
        return row.top_answer;
    case StaleResults:
        return static_cast<int>(row.stale);
    }
    return QVariant();
}
