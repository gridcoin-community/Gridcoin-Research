// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_POLLLISTMODEL_H
#define BITCOIN_QT_QUICK_POLLLISTMODEL_H

#include <QAbstractListModel>
#include <QByteArray>
#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantMap>
#include <QtGlobal>

#include <cstdint>
#include <optional>
#include <vector>

namespace interfaces {
struct PollTableItem;
} // namespace interfaces

//! One poll with its texts mapped for display, by the rules VotingModel maps a
//! PollItem with: '_' is shown as ' ' in the title, the question and the top
//! answer, and an address that does not start with "http://" or "https://" gets
//! "http://". A plain value, built on a worker thread.
struct PollRow
{
    struct Choice
    {
        QString label;
        quint64 weight{0};
    };
    struct Field
    {
        QString name;
        QString value;
        bool required{false};
    };
    //! One choice of the wallet's own vote; the weight is in units of 1/COIN.
    struct SelfVote
    {
        int choice{0};
        quint64 weight{0};
    };

    static PollRow From(const interfaces::PollTableItem& item);

    QString id;
    quint32 version{0};
    QString type;
    QString title;
    QString question;
    QString url;
    qint64 start{0};      //!< Unix seconds.
    qint64 expiration{0}; //!< Unix seconds.
    quint32 duration{0};  //!< Days.
    int weight_type{0};   //!< An interfaces::PollWeightType value.
    QString weight_type_text;
    QString top_answer;
    quint32 votes{0};
    quint64 total_weight{0};
    quint64 active_weight{0};
    double percent_of_active{0.0};
    std::optional<bool> validated;
    bool finished{false};
    bool multiple_choice{false};
    std::vector<Field> fields;
    std::vector<Choice> choices;
    bool self_voted{false};
    std::vector<SelfVote> self_votes;
    //! A vote for the poll has arrived since it was read.
    bool stale{false};
};

//! The polls of one tab of the polls page as ready-to-show values, by the
//! rules of the Widgets PollCard and PollTableDataModel, except that the part
//! of the active vote weight is empty when that weight is 0. A new read is
//! merged by poll id with insert, remove and data signals and never resets the
//! model, so a view keeps its place.
class PollListModel : public QAbstractListModel
{
    Q_OBJECT

public:
    //! The columns the polls can be sorted by, in the order of
    //! PollTableModel::ColumnIndex.
    enum Column {
        Title,
        PollType,
        Duration,
        Expiration,
        WeightType,
        TotalVotes,
        TotalWeight,
        PercentOfActive,
        Validated,
        TopAnswer,
        StaleResults,
        ColumnCount,
    };

    enum Role {
        IdRole = Qt::UserRole + 1,
        TitleRole,
        TypeRole,
        ExpirationRole,
        TopAnswerRole,
        VotesRole,
        TotalWeightRole,
        ActiveWeightRole,
        PercentRole,
        MyVoteRole,
        MyWeightRole,
        MyPercentRole,
        BalanceRole,
        MagnitudeRole,
        ValidRole,
        InvalidRole,
        StaleRole,
        RemainingRole,
        UrgentRole,
        CanVoteRole,
        AccessibleTextRole,
        //! SortRole + column: the value the column sorts by.
        SortRole,
    };

    explicit PollListModel(QObject* parent = nullptr);

    //! The columns' names, translated.
    static QStringList columnNames();

    int rowCount(const QModelIndex& parent = QModelIndex()) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    //! Takes the polls of a read. A poll in `voted` had a new vote after the
    //! read was posted, so it is stale; every other one is not.
    void merge(const std::vector<PollRow>& rows, const QSet<QString>& voted);
    //! A new vote for the poll `id` has arrived.
    void markStale(const QString& id);
    //! Sets the clock the remaining times are told by, in Unix seconds.
    void setNow(qint64 now);

    //! The titles of the polls to remind the user of, by the rule of
    //! VotingModel::getExpiringPollsNotNotified: not finished, not voted on,
    //! ending within `hours` of `now`, in Unix seconds, and not in `named`
    //! yet, which takes their ids.
    QStringList nameExpiring(qint64 now, double hours, QSet<QString>& named) const;

    //! The poll `id` as plain values for a window, or an empty map. It does not
    //! follow later reads.
    QVariantMap snapshot(const QString& id) const;

private:
    int find(const QString& id) const;
    bool canVote(const PollRow& row) const;
    QString remainingText(const PollRow& row) const;
    QVariant sortValue(const PollRow& row, int column) const;

    std::vector<PollRow> m_rows;
    qint64 m_now{0};
};

#endif // BITCOIN_QT_QUICK_POLLLISTMODEL_H
