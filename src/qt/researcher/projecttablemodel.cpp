// Copyright (c) 2014-2025 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "qt/researcher/projecttablemodel.h"
#include "qt/researcher/researchermodel.h"

#include <QIcon>

#include <algorithm>
#include <utility>

namespace {
//! StateIconRole's values.
const QString ICON_CHECK = QStringLiteral("check");
const QString ICON_WARNING = QStringLiteral("warning");
const QString ICON_CROSS = QStringLiteral("cross");

//!
//! \brief Compares rows in a project table for sorting order.
//!
class CompareRowLessThan
{
public:
    CompareRowLessThan(int column, Qt::SortOrder order)
        : m_column(column)
        , m_order(order)
    {
    }

    bool operator()(const ProjectRow& left, const ProjectRow& right) const
    {
        const ProjectRow* pLeft = &left;
        const ProjectRow* pRight = &right;

        if (m_order == Qt::DescendingOrder) {
            std::swap(pLeft, pRight);
        }

        switch (m_column) {
            case ProjectTableModel::Name:
                return pLeft->m_name < pRight->m_name;
            case ProjectTableModel::Eligible:
                return pLeft->m_error < pRight->m_error;
            case ProjectTableModel::Whitelisted:
                return pLeft->m_whitelisted < pRight->m_whitelisted;
            case ProjectTableModel::GDPRControls:
                if (pLeft->m_gdpr_controls && pRight->m_gdpr_controls) {
                    return *pLeft->m_gdpr_controls < *pRight->m_gdpr_controls;
                } else if (!pLeft->m_gdpr_controls && pRight->m_gdpr_controls) {
                    return true;
                } else {
                    // Reached only when the right side has no value, so this arm
                    // is the remaining two of the four combinations. Spelling it
                    // as a bare else is what makes the chain visibly exhaustive:
                    // written as a third condition the compiler has to assume the
                    // case can fall into Magnitude below, which it never does.
                    return false;
                }
            case ProjectTableModel::Magnitude:
                return pLeft->m_magnitude < pRight->m_magnitude;
            case ProjectTableModel::RecentAverageCredit:
                return pLeft->m_rac < pRight->m_rac;
            case ProjectTableModel::Cpid:
                return pLeft->m_cpid < pRight->m_cpid;
        }

        return false;
    }

private:
    int m_column;
    Qt::SortOrder m_order;
}; // CompareRowLessThan
} // Anonymous namespace

// -----------------------------------------------------------------------------
// Class: ProjectTableData
// -----------------------------------------------------------------------------

class ProjectTableData
{
public:
    ProjectTableData() = default;

    size_t size() const
    {
        return m_rows.size();
    }

    ProjectRow* index(const int row)
    {
        if (row < 0 || row >= static_cast<int>(m_rows.size())) {
            return nullptr;
        }

        return &m_rows[row];
    }

    void sort(const int column, const Qt::SortOrder order)
    {
        m_sort_column = column;
        m_sort_order = order;

        DoSort();
    }

    void reload(std::vector<ProjectRow> rows)
    {
        m_rows = std::move(rows);

        DoSort();
    }

private:
    int m_sort_column = static_cast<int>(ProjectTableModel::ColumnIndex::Name);
    Qt::SortOrder m_sort_order = Qt::AscendingOrder;
    std::vector<ProjectRow> m_rows;

    void DoSort()
    {
        std::stable_sort(
            m_rows.begin(),
            m_rows.end(),
            CompareRowLessThan(m_sort_column, m_sort_order));
    }
}; // ProjectTableStats

// -----------------------------------------------------------------------------
// Class: ProjectTableModel
// -----------------------------------------------------------------------------

ProjectTableModel::ProjectTableModel(ResearcherModel *model, const bool extended)
    : m_model(model)
    , m_data(new ProjectTableData())
    , m_extended(extended)
{
    m_columns
        << tr("Name")
        << tr("Eligible")
        << tr("Whitelist")
        << tr("Has GDPR Controls")
        << tr("Magnitude")
        << tr("Recent Avg. Credit")
        << tr("CPID");
}

ProjectTableModel::~ProjectTableModel()
{
    // Nothing to do yet...
}

int ProjectTableModel::rowCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return m_data->size();
}

int ProjectTableModel::columnCount(const QModelIndex &parent) const
{
    if (parent.isValid()) {
        return 0;
    }
    return m_columns.size();
}

QVariant ProjectTableModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid()) {
        return QVariant();
    }

    const ProjectRow* row = static_cast<const ProjectRow*>(index.internalPointer());

    switch (role) {
        case Qt::DisplayRole:
            switch (index.column()) {
                case Name:
                    return row->m_name;
                case Eligible:
                    if (!row->m_error.isEmpty()) {
                        return row->m_error;
                    }
                    break;
                case GDPRControls:
                    if (row->m_gdpr_controls) {
                        return *row->m_gdpr_controls;
                    }
                    break;
                case Cpid:
                    return row->m_cpid;
                case Magnitude:
                    return row->m_magnitude;
                case RecentAverageCredit:
                    return QString::number(row->m_rac, 'f', 0);
            }
            break;

        case Qt::DecorationRole: {
            const QString name = stateIcon(*row, index.column());
            if (name == ICON_CHECK) return QIcon(":/icons/round_green_check");
            if (name == ICON_WARNING) return QIcon(":/icons/warning");
            if (name == ICON_CROSS) return QIcon(":/icons/white_and_red_x");
            break;
        }

        case StateIconRole:
            return stateIcon(*row, index.column());

        case Qt::TextAlignmentRole:
            switch (index.column()) {
                case Magnitude:
                    // Pass-through case
                case RecentAverageCredit:
                    return QVariant(Qt::AlignRight | Qt::AlignVCenter);
            }
            break;
    }

    return QVariant();
}

QString ProjectTableModel::stateIcon(const ProjectRow& row, int column)
{
    switch (column) {
        case Eligible:
            if (row.m_error.isEmpty()) return ICON_CHECK;
            break;
        case Whitelisted:
            switch (row.m_whitelisted) {
                case ProjectRow::WhiteListStatus::True:
                    return ICON_CHECK;
                case ProjectRow::WhiteListStatus::Excluded:
                case ProjectRow::WhiteListStatus::Manually_Greylisted:
                case ProjectRow::WhiteListStatus::Automatically_Greylisted:
                    return ICON_WARNING;
                case ProjectRow::WhiteListStatus::False:
                    return ICON_CROSS;
            }
            break;
        case GDPRControls:
            if (row.m_gdpr_controls && *row.m_gdpr_controls && row.m_error.isEmpty()) {
                return row.m_rac <= 0 ? ICON_WARNING : ICON_CHECK;
            }
            break;
    }

    return QString("");
}

QHash<int, QByteArray> ProjectTableModel::roleNames() const
{
    QHash<int, QByteArray> names = QAbstractTableModel::roleNames();
    names.insert(StateIconRole, "stateIcon");
    return names;
}

QVariant ProjectTableModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation == Qt::Horizontal) {
        if (role == Qt::DisplayRole && section < m_columns.size()) {
            return m_columns[section];
        }
    }

    return QVariant();
}

QModelIndex ProjectTableModel::index(int row, int column, const QModelIndex &parent) const
{
    if (!hasIndex(row, column, parent)) {
        return QModelIndex();
    }

    ProjectRow* data = m_data->index(row);

    if (data) {
        return createIndex(row, column, data);
    }

    return QModelIndex();
}

Qt::ItemFlags ProjectTableModel::flags(const QModelIndex &index) const
{
    if (!index.isValid()) {
        return Qt::NoItemFlags;
    }

    return (Qt::ItemIsSelectable | Qt::ItemIsEnabled);
}

void ProjectTableModel::sort(int column, Qt::SortOrder order)
{
    emit layoutAboutToBeChanged();
    m_data->sort(column, order);
    emit layoutChanged();
}

void ProjectTableModel::setRows(std::vector<ProjectRow> rows)
{
    beginResetModel();
    m_data->reload(std::move(rows));
    endResetModel();
}

void ProjectTableModel::refresh()
{
    emit layoutAboutToBeChanged();
    m_data->reload(m_model->buildProjectTable(m_extended));
    emit layoutChanged();
}
