// Copyright (c) 2014-2024 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "editsidestakedialog.h"
#include "ui_editsidestakedialog.h"
#include "sidestaketablemodel.h"
#include "guiutil.h"
#include "qt/decoration.h"

#include <QCheckBox>
#include <QDateTime>
#include <QDateTimeEdit>
#include <QMessageBox>

EditSideStakeDialog::EditSideStakeDialog(Mode mode, QWidget* parent)
    : QDialog(parent)
      , ui(new Ui::EditSideStakeDialog)
      , mode(mode)
      , model(nullptr)
{
    ui->setupUi(this);

    resize(GRC::ScaleSize(this, width(), height()));

    GUIUtil::setupAddressWidget(ui->addressLineEdit, this);

    // Date windows. An unchecked enable box means that side is unconstrained
    // (the stored epoch 0); the pickers cover the range the storage round-trips.
    const QDateTime picker_min(QDate(2000, 1, 1), QTime(0, 0));
    const QDateTime picker_max(QDate(2106, 12, 31), QTime(23, 59, 59));
    ui->startDateEdit->setDateTimeRange(picker_min, picker_max);
    ui->endDateEdit->setDateTimeRange(picker_min, picker_max);
    ui->startDateEdit->setDateTime(QDateTime::currentDateTime());
    ui->endDateEdit->setDateTime(QDateTime::currentDateTime());

    connect(ui->startEnabledCheckBox, &QCheckBox::toggled, this, [this](bool enabled) {
        ui->startDateEdit->setEnabled(enabled);
        updateStartUtcEcho();
    });

    connect(ui->endEnabledCheckBox, &QCheckBox::toggled, this, [this](bool enabled) {
        ui->endDateEdit->setEnabled(enabled);

        if (enabled) {
            // Inclusive-end convenience: newly enabling a window ends it at the
            // last second of the picked local day.
            ui->endDateEdit->setDateTime(QDateTime(ui->endDateEdit->date(), QTime(23, 59, 59)));
        }

        updateEndUtcEcho();
    });

    // A checked remainder rule ignores the allocation field: the node stores no
    // percentage for one and refuses setAllocation on it.
    // The hint (allocation ignored, and the skipped-share direction change)
    // speaks only for a remainder rule: shown while it is checked, and a
    // loaded remainder rule reaches the same state through setChecked below.
    ui->remainderHintLabel->setVisible(false);
    connect(ui->remainderCheckBox, &QCheckBox::toggled, this, [this](bool checked) {
        ui->allocationLineEdit->setEnabled(!checked);
        ui->remainderHintLabel->setVisible(checked);
    });

    connect(ui->startDateEdit, &QDateTimeEdit::dateTimeChanged, this, &EditSideStakeDialog::updateStartUtcEcho);
    connect(ui->endDateEdit, &QDateTimeEdit::dateTimeChanged, this, &EditSideStakeDialog::updateEndUtcEcho);

    switch (mode)
    {
    case NewSideStake:
        setWindowTitle(tr("New SideStake"));
        ui->statusLineEdit->setEnabled(false);
        ui->statusLabel->setHidden(true);
        ui->statusLineEdit->setHidden(true);
        break;
    case EditSideStake:
        setWindowTitle(tr("Edit SideStake"));
        ui->addressLineEdit->setEnabled(false);
        ui->statusLabel->setHidden(false);
        ui->statusLineEdit->setHidden(false);
        ui->statusLineEdit->setEnabled(false);
        break;
    }

}

EditSideStakeDialog::~EditSideStakeDialog()
{
    delete ui;
}

void EditSideStakeDialog::setModel(SideStakeTableModel* model)
{
    this->model = model;
    if (!model) {
        return;
    }

}

void EditSideStakeDialog::loadRow(int row)
{
    m_row = row;

    ui->addressLineEdit->setText(model->index(row, SideStakeTableModel::Address, QModelIndex()).data(Qt::EditRole).toString());
    ui->allocationLineEdit->setText(model->index(row, SideStakeTableModel::Allocation, QModelIndex()).data(Qt::EditRole).toString());
    ui->descriptionLineEdit->setText(model->index(row, SideStakeTableModel::Description, QModelIndex()).data(Qt::EditRole).toString());
    ui->statusLineEdit->setText(model->index(row, SideStakeTableModel::Status, QModelIndex()).data(Qt::EditRole).toString());

    // The remainder flag and the window arrive through the new columns'
    // EditRole: the raw bool and the UTC epoch seconds (0 = unconstrained).
    m_loaded_remainder = model->index(row, SideStakeTableModel::Remainder, QModelIndex()).data(Qt::EditRole).toBool();
    m_loaded_start = model->index(row, SideStakeTableModel::StartDate, QModelIndex()).data(Qt::EditRole).toLongLong();
    m_loaded_end = model->index(row, SideStakeTableModel::EndDate, QModelIndex()).data(Qt::EditRole).toLongLong();

    // Set the checkbox before the picker: enabling the end checkbox snaps the
    // picker to the end of its day, and the loaded value must win over that.
    ui->remainderCheckBox->setChecked(m_loaded_remainder);
    ui->allocationLineEdit->setEnabled(!m_loaded_remainder);

    ui->startEnabledCheckBox->setChecked(m_loaded_start != 0);
    ui->startDateEdit->setEnabled(m_loaded_start != 0);

    if (m_loaded_start != 0) {
        ui->startDateEdit->setDateTime(QDateTime::fromSecsSinceEpoch(m_loaded_start));
    }

    ui->endEnabledCheckBox->setChecked(m_loaded_end != 0);
    ui->endDateEdit->setEnabled(m_loaded_end != 0);

    if (m_loaded_end != 0) {
        ui->endDateEdit->setDateTime(QDateTime::fromSecsSinceEpoch(m_loaded_end));
    }

    updateStartUtcEcho();
    updateEndUtcEcho();
}

bool EditSideStakeDialog::saveCurrentRow()
{
    if (!model) {
        return false;
    }

    // The pickers map to UTC epoch seconds; an unchecked enable box is the
    // unconstrained side (0).
    const bool remainder = ui->remainderCheckBox->isChecked();
    const qint64 start_time = ui->startEnabledCheckBox->isChecked()
        ? ui->startDateEdit->dateTime().toSecsSinceEpoch() : 0;
    const qint64 end_time = ui->endEnabledCheckBox->isChecked()
        ? ui->endDateEdit->dateTime().toSecsSinceEpoch() : 0;

    bool success = true;

    switch (mode)
    {
    case NewSideStake:
        // The model chains the remainder and window commands onto the add:
        // the interface's addLocal carries neither.
        address = model->addRow(ui->addressLineEdit->text(),
                                ui->allocationLineEdit->text(),
                                ui->descriptionLineEdit->text(),
                                remainder, start_time, end_time);

        if (address.isEmpty()) {
            success = false;
        }

        break;
    case EditSideStake:
    {
        // Issue only the commands whose value changed, in dependency order:
        // the remainder flag first (a remainder refuses setAllocation), then
        // the window, then the plain writes. NO_CHANGES counts as done.
        const auto change_committed = [this]() {
            return model->getEditStatus() == SideStakeTableModel::OK
                || model->getEditStatus() == SideStakeTableModel::NO_CHANGES;
        };

        if (remainder != m_loaded_remainder) {
            model->setData(model->index(m_row, SideStakeTableModel::Remainder, QModelIndex()),
                           remainder, Qt::EditRole);

            if (!change_committed()) {
                success = false;
                break;
            }
        }

        if (start_time != m_loaded_start) {
            model->setData(model->index(m_row, SideStakeTableModel::StartDate, QModelIndex()),
                           start_time, Qt::EditRole);

            if (!change_committed()) {
                success = false;
                break;
            }
        }

        if (end_time != m_loaded_end) {
            model->setData(model->index(m_row, SideStakeTableModel::EndDate, QModelIndex()),
                           end_time, Qt::EditRole);

            if (!change_committed()) {
                success = false;
                break;
            }
        }

        // A remainder rule stores no percentage and the node refuses
        // setAllocation for one, so the (disabled) field is not written while
        // the rule is one.
        if (!remainder) {
            QModelIndex index = model->index(m_row, SideStakeTableModel::Allocation, QModelIndex());
            model->setData(index, ui->allocationLineEdit->text(), Qt::EditRole);

            if (!change_committed()) {
                success = false;
                break;
            }
        }

        {
            QModelIndex index = model->index(m_row, SideStakeTableModel::Description, QModelIndex());
            model->setData(index, ui->descriptionLineEdit->text(), Qt::EditRole);

            success = change_committed();
        }

        break;
    }
    }

    return success;
}

void EditSideStakeDialog::updateStartUtcEcho()
{
    ui->startDateUtcLabel->setText(ui->startEnabledCheckBox->isChecked()
        ? tr("UTC: %1").arg(ui->startDateEdit->dateTime().toUTC().toString("yyyy-MM-dd HH:mm"))
        : tr("Active from creation"));
}

void EditSideStakeDialog::updateEndUtcEcho()
{
    ui->endDateUtcLabel->setText(ui->endEnabledCheckBox->isChecked()
        ? tr("UTC: %1").arg(ui->endDateEdit->dateTime().toUTC().toString("yyyy-MM-dd HH:mm"))
        : tr("Active in perpetuity"));
}

void EditSideStakeDialog::accept()
{
    if (!model) {
        return;
    }

    if (!saveCurrentRow())
    {
        switch (model->getEditStatus())
        {
        case SideStakeTableModel::OK:
            // Failed with unknown reason. Just reject.
            break;
        case SideStakeTableModel::NO_CHANGES:
            // No changes were made during edit operation. Just reject.
            break;
        case SideStakeTableModel::INVALID_ADDRESS:
            QMessageBox::warning(this, windowTitle(),
                                 tr("The entered address \"%1\" is not "
                                    "a valid Gridcoin address.").arg(ui->addressLineEdit->text()),
                                 QMessageBox::Ok, QMessageBox::Ok);
            break;
        case SideStakeTableModel::DUPLICATE_ADDRESS:
            QMessageBox::warning(this, windowTitle(),
                                 tr("The entered address \"%1\" already "
                                    "has a local sidestake entry.").arg(ui->addressLineEdit->text()),
                                 QMessageBox::Ok, QMessageBox::Ok);
            break;
        case SideStakeTableModel::INVALID_ALLOCATION:
            QMessageBox::warning(this, windowTitle(),
                                 tr("The entered allocation is not valid. Check to make sure that the "
                                    "allocation is greater than zero and when added to the other allocations "
                                    "totals less than 100."),
                                 QMessageBox::Ok, QMessageBox::Ok);
            break;
        case SideStakeTableModel::INVALID_DESCRIPTION:
            QMessageBox::warning(this, windowTitle(),
                                 tr("The entered description is not valid. Check to make sure that the "
                                    "description only contains letters, numbers, spaces, periods, or "
                                    "underscores."),
                                 QMessageBox::Ok, QMessageBox::Ok);
            break;
        case SideStakeTableModel::ELEVATION_REQUIRED:
            QMessageBox::warning(this, windowTitle(),
                                 tr("Changing side stakes needs your wallet passphrase. The change was not saved."),
                                 QMessageBox::Ok, QMessageBox::Ok);
            break;
        case SideStakeTableModel::INVALID_WINDOW:
            QMessageBox::warning(this, windowTitle(),
                                 tr("The rule's date window is not valid. The end date must not be before the start date."),
                                 QMessageBox::Ok, QMessageBox::Ok);
            break;
        case SideStakeTableModel::DUPLICATE_REMAINDER:
            QMessageBox::warning(this, windowTitle(),
                                 tr("Another address already receives the remaining stake. Only one remainder rule is allowed."),
                                 QMessageBox::Ok, QMessageBox::Ok);
            break;
        }

        return;
    }

    QDialog::accept();
}
