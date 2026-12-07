#include "optionsdialog.h"
#include "qt/guilog.h"
#include "qevent.h"
#include "ui_optionsdialog.h"

#include "netbase.h"
#include "bitcoinunits.h"
#include "monitoreddatamapper.h"
#include "optionsmodel.h"
#include "qt/decoration.h"
#include "amount.h" // For MIN_STAKE_SPLIT_VALUE_GRC.
#include "sidestaketablemodel.h"
#include "editsidestakedialog.h"

#include <QSortFilterProxyModel>
#include <QAbstractItemDelegate>
#include <QDir>
#include <QIntValidator>
#include <QLocale>
#include <QMap>
#include <QMessageBox>
#include <QSignalBlocker>
#include <QSystemTrayIcon>
#include <QVariant>

OptionsDialog::OptionsDialog(QWidget* parent)
    : QDialog(parent)
      , ui(new Ui::OptionsDialog)
      , model(nullptr)
      , mapper(nullptr)
      , fRestartWarningDisplayed_Proxy(false)
      , fRestartWarningDisplayed_Lang(false)
      , fProxyIpValid(true)
      , fStakingEfficiencyValid(true)
      , fMinStakeSplitValueValid(true)
      , fPollExpireNotifyValid(true)
      , m_init_column_sizes_set(false)
      , m_resize_columns_in_progress(false)
{
    ui->setupUi(this);

    resize(GRC::ScaleSize(this, width(), height()));

    /* Network elements init */
#ifndef USE_UPNP
    ui->mapPortUpnp->setEnabled(false);
#endif

    ui->proxyIp->setEnabled(false);
    ui->proxyPort->setEnabled(false);
    ui->proxyPort->setValidator(new QIntValidator(1, 65535, this));

    connect(ui->connectSocks, &QPushButton::toggled, ui->proxyIp, &QWidget::setEnabled);
    connect(ui->connectSocks, &QPushButton::toggled, ui->proxyPort, &QWidget::setEnabled);
    connect(ui->connectSocks, &QPushButton::clicked, this, &OptionsDialog::showRestartWarning_Proxy);

    ui->proxyIp->installEventFilter(this);
    ui->stakingEfficiency->installEventFilter(this);
    ui->minPostSplitOutputValue->installEventFilter(this);
    ui->pollExpireNotifyLineEdit->installEventFilter(this);

    /* Window elements init */
#ifdef Q_OS_MACOS
    /* hide launch at startup option on macOS */
    ui->gridcoinAtStartup->setVisible(false);
    ui->gridcoinAtStartupMinimised->setVisible(false);
    ui->verticalLayout_Main->removeWidget(ui->gridcoinAtStartup);
    ui->verticalLayout_Main->removeWidget(ui->gridcoinAtStartupMinimised);
    ui->verticalLayout_Main->removeItem(ui->horizontalLayoutGridcoinStartup);

    /* disable close confirmation on macOS */
    ui->confirmOnClose->setChecked(false);
    ui->confirmOnClose->setEnabled(false);
#endif

    if (!QSystemTrayIcon::isSystemTrayAvailable())
    {
        ui->minimizeToTray->setChecked(false);
        ui->minimizeToTray->setEnabled(false);
        ui->minimizeOnClose->setChecked(false);
        ui->minimizeOnClose->setEnabled(false);
    }

    /* Display elements init */
    QDir translations(":translations");
    ui->lang->addItem(QString("(") + tr("default") + QString(")"), QVariant(""));
    for (const QString& langStr : translations.entryList()) {
        QLocale locale(langStr);

        /** check if the locale name consists of 2 parts (language_country) */
        if(langStr.contains("_"))
        {
            QString countryName;

#if QT_VERSION >= QT_VERSION_CHECK(6, 6, 0)
            countryName = locale.nativeTerritoryName();
#else
            countryName = locale.nativeCountryName();
#endif

            /** display language strings as "native language - native country (locale name)", e.g. "Deutsch - Deutschland (de)" */
            ui->lang->addItem(locale.nativeLanguageName() + QString(" - ") + countryName + QString(" (") + langStr + QString(")"), QVariant(langStr));
        }
        else
        {
            /** display language strings as "native language (locale name)", e.g. "Deutsch (de)" */
            ui->lang->addItem(locale.nativeLanguageName() + QString(" (") + langStr + QString(")"), QVariant(langStr));
        }
    }

    ui->unit->setModel(new BitcoinUnits(this));
    ui->styleComboBox->addItem(tr("Dark"), QVariant("dark"));
    ui->styleComboBox->addItem(tr("Light"), QVariant("light"));

    /* Widget-to-option mapper */
    mapper = new MonitoredDataMapper(this);
    mapper->setSubmitPolicy(QDataWidgetMapper::ManualSubmit);
    mapper->setOrientation(Qt::Vertical);

    /* enable apply button when data modified */
    connect(mapper, &MonitoredDataMapper::viewModified, this, &OptionsDialog::enableApplyButton);
    /* disable apply button when new data loaded */
    connect(mapper, &MonitoredDataMapper::currentIndexChanged, this, &OptionsDialog::disableApplyButton);
    /* setup/change UI elements when proxy IP, stakingEfficiency, or minStakeSplitValue is invalid/valid */
    connect(this, &OptionsDialog::proxyIpValid, this, &OptionsDialog::handleProxyIpValid);
    connect(this, &OptionsDialog::stakingEfficiencyValid, this, &OptionsDialog::handleStakingEfficiencyValid);
    connect(this, &OptionsDialog::minStakeSplitValueValid, this, &OptionsDialog::handleMinStakeSplitValueValid);
    /** setup/change UI elements when poll expiry notification time window is valid/invalid */
    connect(this, &OptionsDialog::pollExpireNotifyValid, this, &OptionsDialog::handlePollExpireNotifyValid);

    ui->gridcoinAtStartupMinimised->setHidden(!ui->gridcoinAtStartup->isChecked());
    ui->limitTxnDisplayDateEdit->setHidden(!ui->limitTxnDisplayCheckBox->isChecked());

    ui->pollExpireNotifyLabel->setHidden(ui->disablePollNotifications->isChecked());
    ui->pollExpireNotifyLineEdit->setHidden(ui->disablePollNotifications->isChecked());

    connect(ui->gridcoinAtStartup, &QCheckBox::toggled, this, &OptionsDialog::hideStartMinimized);
    connect(ui->gridcoinAtStartupMinimised, &QCheckBox::toggled, this, &OptionsDialog::hideStartMinimized);

    connect(ui->limitTxnDisplayCheckBox, &QCheckBox::toggled, this, &OptionsDialog::hideLimitTxnDisplayDate);

    connect(ui->disablePollNotifications, &QCheckBox::toggled, this , &OptionsDialog::hidePollExpireNotify);

    bool stake_split_enabled = ui->enableStakeSplit->isChecked();

    ui->stakingEfficiencyLabel->setHidden(!stake_split_enabled);
    ui->stakingEfficiency->setHidden(!stake_split_enabled);
    ui->minPostSplitOutputValueLabel->setHidden(!stake_split_enabled);
    ui->minPostSplitOutputValue->setHidden(!stake_split_enabled);

    connect(ui->enableStakeSplit, &QCheckBox::toggled, this, &OptionsDialog::hideStakeSplitting);
}

OptionsDialog::~OptionsDialog()
{
    delete ui;
}

void OptionsDialog::setModel(OptionsModel *model)
{
    this->model = model;

    if(model)
    {
        connect(model, &OptionsModel::displayUnitChanged, this, &OptionsDialog::updateDisplayUnit);

        // Hide the update-check option wherever the check does not run, which
        // is everywhere but mainnet. Read network identity through the model's
        // node interface (never the raw fTestNet global), and do it here rather
        // than in the constructor because the model -- and thus the node -- is
        // only available once it is set.
        //
        // isMainNet() rather than isTestNet(): the latter is false on regtest,
        // which would leave the option on offer for a check that never runs.
        if (!model->isMainNet()) {
            ui->disableUpdateCheck->setHidden(true);
        }

        // Hide the login-item options off mainnet and testnet, where
        // GUIUtil::SetStartOnSystemStartup does nothing. On regtest the value
        // shown would be mainnet's anyway: the two share one flat setting.
        // Done before the mapper loads that value, and hideStartMinimized()
        // keeps the minimised box hidden once it does.
        if (!model->isMainNet() && !model->isTestNet()) {
            ui->gridcoinAtStartup->setHidden(true);
            ui->gridcoinAtStartupMinimised->setHidden(true);
        }

        mapper->setModel(model);
        setMapper();
        mapper->toFirst();

        SideStakeTableModel* sidestake_model = model->getSideStakeTableModel();

        sidestake_model->refresh();

        ui->sidestakingTableView->setModel(sidestake_model);
        ui->sidestakingTableView->verticalHeader()->hide();
        ui->sidestakingTableView->setSelectionBehavior(QAbstractItemView::SelectRows);
        ui->sidestakingTableView->setSelectionMode(QAbstractItemView::ExtendedSelection);
        ui->sidestakingTableView->setContextMenuPolicy(Qt::CustomContextMenu);

        // Scale column widths by the logical DPI over 96.0 to deal with hires displays.
        ui->sidestakingTableView->setColumnWidth(SideStakeTableModel::Address, GRC::ScalePx(this, ADDRESS_COLUMN_WIDTH));
        ui->sidestakingTableView->setColumnWidth(SideStakeTableModel::Allocation, GRC::ScalePx(this, ALLOCATION_COLUMN_WIDTH));
        ui->sidestakingTableView->setColumnWidth(SideStakeTableModel::Description, GRC::ScalePx(this, DESCRIPTION_COLUMN_WIDTH));
        ui->sidestakingTableView->setColumnWidth(SideStakeTableModel::Status, GRC::ScalePx(this, STATUS_COLUMN_WIDTH));
        ui->sidestakingTableView->setColumnWidth(SideStakeTableModel::Remainder,
                                                 GRC::ScalePx(this, REMAINDER_COLUMN_WIDTH));
        ui->sidestakingTableView->setColumnWidth(SideStakeTableModel::StartDate,
                                                 GRC::ScalePx(this, START_DATE_COLUMN_WIDTH));
        ui->sidestakingTableView->setColumnWidth(SideStakeTableModel::EndDate,
                                                 GRC::ScalePx(this, END_DATE_COLUMN_WIDTH));
        ui->sidestakingTableView->setColumnWidth(SideStakeTableModel::Label, GRC::ScalePx(this, LABEL_COLUMN_WIDTH));
        ui->sidestakingTableView->setShowGrid(true);

        // Set table column sizes vector for sidestake table proportional resize algorithm.
        m_table_column_sizes = {GRC::ScalePx(this, ADDRESS_COLUMN_WIDTH),
                                GRC::ScalePx(this, ALLOCATION_COLUMN_WIDTH),
                                GRC::ScalePx(this, DESCRIPTION_COLUMN_WIDTH),
                                GRC::ScalePx(this, STATUS_COLUMN_WIDTH),
                                GRC::ScalePx(this, REMAINDER_COLUMN_WIDTH),
                                GRC::ScalePx(this, START_DATE_COLUMN_WIDTH),
                                GRC::ScalePx(this, END_DATE_COLUMN_WIDTH),
                                GRC::ScalePx(this, LABEL_COLUMN_WIDTH)};

        ui->sidestakingTableView->sortByColumn(0, Qt::AscendingOrder);

        // Insures initial size of sidestake table and (header) columns are correct as of the context directly
        // after tab selection.
        connect(ui->tabWidget, &QTabWidget::currentChanged, this, &OptionsDialog::tabWidgetSelectionChanged);

        // Insures that header width remains constant and columns are resized correctly when a column delimiter is
        // dragged to resize one column.
        connect(ui->sidestakingTableView->horizontalHeader(), &QHeaderView::sectionResized,
                this, &OptionsDialog::sidestakeTableSectionResized);

        connect(ui->enableSideStaking, &QCheckBox::toggled, this, &OptionsDialog::hideSideStakeEdit);
        connect(ui->enableSideStaking, &QCheckBox::toggled, this, &OptionsDialog::refreshSideStakeTableModel);

        connect(ui->pushButtonNewSideStake, &QPushButton::clicked, this, &OptionsDialog::newSideStakeButton_clicked);
        connect(ui->pushButtonEditSideStake, &QPushButton::clicked, this, &OptionsDialog::editSideStakeButton_clicked);
        connect(ui->pushButtonDeleteSideStake, &QPushButton::clicked, this, &OptionsDialog::deleteSideStakeButton_clicked);

        connect(ui->sidestakingTableView->selectionModel(), &QItemSelectionModel::selectionChanged,
                this, &OptionsDialog::sidestakeSelectionChanged);

        ui->sidestakingTableView->installEventFilter(this);

        connect(this, &OptionsDialog::sidestakeAllocationInvalid, this, &OptionsDialog::handleSideStakeAllocationInvalid);
        connect(this, &OptionsDialog::sidestakeDescriptionInvalid, this, &OptionsDialog::handleSideStakeDescriptionInvalid);

        // An edit in the table reaches the model when the delegate commits it.
        // Connected after the view's own connection, so this runs once the
        // model has the edit's status.
        connect(ui->sidestakingTableView->itemDelegate(), &QAbstractItemDelegate::commitData,
                this, &OptionsDialog::sidestakeTableEditCommitted);
    }

    /* update the display unit, to not use the default ("BTC") */
    updateDisplayUnit();

    updateStyle();

    /* warn only when language selection changes by user action (placed here so init via mapper doesn't trigger this) */
    connect(ui->lang, static_cast<void (QValueComboBox::*)()>(&QValueComboBox::valueChanged),
            this, &OptionsDialog::showRestartWarning_Lang);

    /* disable apply button after settings are loaded as there is nothing to save */
    disableApplyButton();
}

void OptionsDialog::setMapper()
{
    /* Main */
    mapper->addMapping(ui->reserveBalance, OptionsModel::ReserveBalance);
    mapper->addMapping(ui->gridcoinAtStartup, OptionsModel::StartAtStartup);
    mapper->addMapping(ui->gridcoinAtStartupMinimised, OptionsModel::StartMin);
    mapper->addMapping(ui->disableUpdateCheck, OptionsModel::DisableUpdateCheck);
    mapper->addMapping(ui->returnChangeToInputAddressForContracts, OptionsModel::ContractChangeToInput);

    /* Network */
    mapper->addMapping(ui->mapPortUpnp, OptionsModel::MapPortUPnP);

    mapper->addMapping(ui->connectSocks, OptionsModel::ProxyUse);
    mapper->addMapping(ui->proxyIp, OptionsModel::ProxyIP);
    mapper->addMapping(ui->proxyPort, OptionsModel::ProxyPort);

    /* Staking */
    mapper->addMapping(ui->enableStaking, OptionsModel::EnableStaking);
    mapper->addMapping(ui->enableStakeSplit, OptionsModel::EnableStakeSplit);
    mapper->addMapping(ui->stakingEfficiency, OptionsModel::StakingEfficiency);
    mapper->addMapping(ui->minPostSplitOutputValue, OptionsModel::MinStakeSplitValue);
    mapper->addMapping(ui->enableSideStaking, OptionsModel::EnableSideStaking);

    /* Window */
    mapper->addMapping(ui->disableTransactionNotifications, OptionsModel::DisableTrxNotifications);
    mapper->addMapping(ui->disablePollNotifications, OptionsModel::DisablePollNotifications);
    mapper->addMapping(ui->pollExpireNotifyLineEdit, OptionsModel::PollExpireNotification);
#ifndef Q_OS_MACOS
    if (QSystemTrayIcon::isSystemTrayAvailable()) {
        mapper->addMapping(ui->minimizeToTray, OptionsModel::MinimizeToTray);
        mapper->addMapping(ui->minimizeOnClose, OptionsModel::MinimizeOnClose);
    }
    mapper->addMapping(ui->confirmOnClose, OptionsModel::ConfirmOnClose);
#endif

    /* Display */
    mapper->addMapping(ui->lang, OptionsModel::Language);
    mapper->addMapping(ui->unit, OptionsModel::DisplayUnit);
    mapper->addMapping(ui->styleComboBox, OptionsModel::WalletStylesheet,"currentData");
    mapper->addMapping(ui->limitTxnDisplayCheckBox, OptionsModel::LimitTxnDisplay);
    mapper->addMapping(ui->limitTxnDisplayDateEdit, OptionsModel::LimitTxnDate);
    mapper->addMapping(ui->displayAddresses, OptionsModel::DisplayAddresses);
}

void OptionsDialog::enableApplyButton()
{
    ui->applyButton->setEnabled(true);
}

void OptionsDialog::disableApplyButton()
{
    ui->applyButton->setEnabled(false);
}

void OptionsDialog::enableSaveButtons()
{
    /* prevent enabling of the save buttons when data modified, if there is an invalid proxy address present */
    if(fProxyIpValid)
        setSaveButtonState(true);
}

void OptionsDialog::disableSaveButtons()
{
    setSaveButtonState(false);
}

void OptionsDialog::setSaveButtonState(bool fState)
{
    ui->applyButton->setEnabled(fState);
    ui->okButton->setEnabled(fState);
}

void OptionsDialog::on_okButton_clicked()
{
    // Stays open when the changes were not saved for want of the passphrase.
    if (!submitSettings()) {
        return;
    }

    accept();
}

void OptionsDialog::on_cancelButton_clicked()
{
    reject();
}

void OptionsDialog::on_applyButton_clicked()
{
    if (!submitSettings()) {
        return;
    }

    disableApplyButton();
}

bool OptionsDialog::submitSettings()
{
    if (!model) {
        return true;
    }

    // The fields whose change needs the wallet passphrase, as the mapper hands
    // them to the model.
    QMap<OptionsModel::OptionID, QVariant> submitted;
    const auto add = [&](QWidget* widget, OptionsModel::OptionID id) {
        submitted.insert(id, widget->property(mapper->mappedPropertyName(widget).constData()));
    };
    add(ui->mapPortUpnp, OptionsModel::MapPortUPnP);
    add(ui->connectSocks, OptionsModel::ProxyUse);
    add(ui->proxyIp, OptionsModel::ProxyIP);
    add(ui->proxyPort, OptionsModel::ProxyPort);
    add(ui->enableSideStaking, OptionsModel::EnableSideStaking);

    // Ask before anything is written, so that a cancel saves none of the
    // submit. What the user gives is held across the submit, and a field the
    // node refuses during it is not asked for again.
    if (model->needsSettingsElevation(submitted) && !model->elevateSettingsBeforeChange()) {
        QMessageBox::warning(this, windowTitle(),
                             tr("Changing UPnP, the proxy or side staking needs your wallet passphrase. "
                                "These changes were not saved."),
                             QMessageBox::Ok, QMessageBox::Ok);
        return false;
    }

    if (!mapper->submit()
        && model->getSideStakeTableModel()->getEditStatus() == SideStakeTableModel::INVALID_ALLOCATION) {
        emit sidestakeAllocationInvalid();
    } else {
        model->getSideStakeTableModel()->refresh();
    }

    return true;
}

void OptionsDialog::newSideStakeButton_clicked()
{
    if (!model) {
        return;
    }

    EditSideStakeDialog dialog(EditSideStakeDialog::NewSideStake, this);

    dialog.setModel(model->getSideStakeTableModel());

    dialog.exec();
}

void OptionsDialog::editSideStakeButton_clicked()
{
    if (!model || !ui->sidestakingTableView->selectionModel()) {
        return;
    }

    QModelIndexList indexes = ui->sidestakingTableView->selectionModel()->selectedRows();

    if (indexes.isEmpty()) {
        return;
    }

    if (indexes.size() > 1) {
        QMessageBox::warning(this, tr("Error"), tr("You can only edit one sidestake at a time."),  QMessageBox::Ok);
    }

    EditSideStakeDialog dialog(EditSideStakeDialog::EditSideStake, this);

    dialog.setModel(model->getSideStakeTableModel());
    dialog.loadRow(indexes.at(0).row());
    dialog.exec();
}

void OptionsDialog::deleteSideStakeButton_clicked()
{
    if (!model || !ui->sidestakingTableView->selectionModel()) {
        return;
    }

    QModelIndexList indexes = ui->sidestakingTableView->selectionModel()->selectedRows();

    if (indexes.isEmpty()) {
        return;
    }

    if (indexes.size() > 1) {
        QMessageBox::warning(this, tr("Error"), tr("You can only delete one sidestake at a time."),  QMessageBox::Ok);
    }

    SideStakeTableModel* sidestake_model = model->getSideStakeTableModel();

    if (!sidestake_model->removeRows(indexes.at(0).row(), 1)
            && sidestake_model->getEditStatus() == SideStakeTableModel::ELEVATION_REQUIRED) {
        handleSideStakeElevationRequired();
    }
}

void OptionsDialog::sidestakeTableEditCommitted()
{
    if (!model || model->getSideStakeTableModel()->getEditStatus() != SideStakeTableModel::ELEVATION_REQUIRED) {
        return;
    }

    // Shown once the editor has closed. A message box over the open editor
    // would take its focus, and the delegate would commit the edit again. A
    // second refused commit before it shows is the same edit, so it is not
    // queued again.
    if (m_sidestake_elevation_report_queued) {
        return;
    }

    m_sidestake_elevation_report_queued = true;
    QMetaObject::invokeMethod(this, &OptionsDialog::handleSideStakeElevationRequired, Qt::QueuedConnection);
}

void OptionsDialog::handleSideStakeElevationRequired()
{
    m_sidestake_elevation_report_queued = false;

    // Refetch first, which also clears the status, so the edit shows as it is
    // stored and is reported once.
    model->getSideStakeTableModel()->refresh();

    QMessageBox::warning(this, windowTitle(),
                         tr("Changing side stakes needs your wallet passphrase. The change was not saved."),
                         QMessageBox::Ok, QMessageBox::Ok);
}

void OptionsDialog::showRestartWarning_Proxy()
{
    if(!fRestartWarningDisplayed_Proxy)
    {
        QMessageBox::warning(this, tr("Warning"), tr("This setting will take effect"
                                                     " after restarting Gridcoin."), QMessageBox::Ok);
        fRestartWarningDisplayed_Proxy = true;
    }
}

void OptionsDialog::showRestartWarning_Lang()
{
    if(!fRestartWarningDisplayed_Lang)
    {
        QMessageBox::warning(this, tr("Warning"), tr("This setting will take effect after restarting Gridcoin."), QMessageBox::Ok);
        fRestartWarningDisplayed_Lang = true;
    }
}

void OptionsDialog::updateDisplayUnit()
{
    if(model)
    {
        /* Update reserveBalance with the current unit */
        ui->reserveBalance->setDisplayUnit(model->getDisplayUnit());
    }
}

void OptionsDialog::updateStyle()
{
    if(model)
    {
        /* Update style with the current stylesheet */
        QString value=model->getCurrentStyle();
        int index = ui->styleComboBox->findData(value);
        if ( index != -1 ) { // -1 for not found
           ui->styleComboBox->setCurrentIndex(index);
        }
    }
}

void OptionsDialog::hideStartMinimized()
{
    if (model)
    {
        // Follows the autostart box, and stays hidden wherever that box is
        // hidden (macOS, regtest): loading a checked value must not show the
        // minimised box on its own.
        ui->gridcoinAtStartupMinimised->setHidden(ui->gridcoinAtStartup->isHidden()
                                                  || !ui->gridcoinAtStartup->isChecked());
    }
}

void OptionsDialog::hideLimitTxnDisplayDate()
{
    if (model)
    {
        ui->limitTxnDisplayDateEdit->setHidden(!ui->limitTxnDisplayCheckBox->isChecked());
    }
}

void OptionsDialog::hidePollExpireNotify()
{
    if (model) {
        ui->pollExpireNotifyLabel->setHidden(ui->disablePollNotifications->isChecked());
        ui->pollExpireNotifyLineEdit->setHidden(ui->disablePollNotifications->isChecked());
    }
}

void OptionsDialog::hideStakeSplitting()
{
    if (model)
    {
        bool stake_split_enabled = ui->enableStakeSplit->isChecked();

        ui->stakingEfficiencyLabel->setHidden(!stake_split_enabled);
        ui->stakingEfficiency->setHidden(!stake_split_enabled);
        ui->minPostSplitOutputValueLabel->setHidden(!stake_split_enabled);
        ui->minPostSplitOutputValue->setHidden(!stake_split_enabled);
    }
}

void OptionsDialog::hideSideStakeEdit()
{
    if (model) {
        bool local_side_staking_enabled = ui->enableSideStaking->isChecked();

        ui->pushButtonNewSideStake->setHidden(!local_side_staking_enabled);
        ui->pushButtonEditSideStake->setHidden(!local_side_staking_enabled);
    }
}

void OptionsDialog::handleProxyIpValid(QValidatedLineEdit *object, bool fState)
{
    // this is used in a check before re-enabling the save buttons
    fProxyIpValid = fState;

    if (fProxyIpValid)
    {
        enableSaveButtons();
        ui->statusLabel->clear();
    }
    else
    {
        disableSaveButtons();
        object->setValid(fProxyIpValid);
        ui->statusLabel->setStyleSheet("QLabel { color: red; }");
        ui->statusLabel->setText(tr("The supplied proxy address is invalid."));
    }
}

void OptionsDialog::handleStakingEfficiencyValid(QValidatedLineEdit *object, bool fState)
{
    // this is used in a check before re-enabling the save buttons
    fStakingEfficiencyValid = fState;

    if (fStakingEfficiencyValid)
    {
        enableSaveButtons();
        ui->statusLabel->clear();
    }
    else
    {
        disableSaveButtons();
        object->setValid(fStakingEfficiencyValid);
        ui->statusLabel->setStyleSheet("QLabel { color: red; }");
        ui->statusLabel->setText(tr("The supplied target staking efficiency is invalid."));
    }
}

void OptionsDialog::handleMinStakeSplitValueValid(QValidatedLineEdit *object, bool fState)
{
    // this is used in a check before re-enabling the save buttons
    fMinStakeSplitValueValid = fState;

    if (fMinStakeSplitValueValid)
    {
        enableSaveButtons();
        ui->statusLabel->clear();
    }
    else
    {
        disableSaveButtons();
        object->setValid(fMinStakeSplitValueValid);
        ui->statusLabel->setStyleSheet("QLabel { color: red; }");
        ui->statusLabel->setText(tr("The supplied minimum post stake-split UTXO size is invalid."));
    }
}

void OptionsDialog::handlePollExpireNotifyValid(QValidatedLineEdit *object, bool fState)
{
    // this is used in a check before re-enabling the save buttons
    fPollExpireNotifyValid = fState;

    if (fPollExpireNotifyValid) {
        enableSaveButtons();
        ui->statusLabel->clear();
    } else {
        disableSaveButtons();
        object->setValid(fPollExpireNotifyValid);
        ui->statusLabel->setStyleSheet("QLabel { color: red; }");
        ui->statusLabel->setText(tr("The supplied time for notification before poll expires must "
                                    "be between 0.25 and 24 hours."));
    }
}

void OptionsDialog::refreshSideStakeTableModel()
{
    if (submitSettings()) {
        return;
    }

    // The toggle was not saved. Show side staking as stored again, without
    // the box submitting once more, and the side-stake buttons to match.
    {
        const QSignalBlocker blocker(ui->enableSideStaking);
        ui->enableSideStaking->setChecked(
            model->data(model->index(OptionsModel::EnableSideStaking), Qt::EditRole).toBool());
    }

    hideSideStakeEdit();
}

bool OptionsDialog::eventFilter(QObject *object, QEvent *event)
{
    bool filter_event = false;

    if (event->type() == QEvent::FocusOut) {
        filter_event = true;
    }

    if (event->type() == QEvent::KeyPress) {
        QKeyEvent *keyEvent = static_cast<QKeyEvent*>(event);

        if (keyEvent->key() == Qt::Key_Enter || keyEvent->key() == Qt::Key_Return) {
           filter_event = true;
        }
    }

    if (filter_event)
    {
        if (object == ui->proxyIp)
        {
            CService serv(LookupNumeric(ui->proxyIp->text().toStdString().c_str(), 9050));
            proxyType addrProxy = proxyType(serv, true);
            /* Check proxyIp for a valid IPv4/IPv6 address and emit the proxyIpValid signal */
            emit proxyIpValid(ui->proxyIp, addrProxy.IsValid());
        }

        if (object == ui->stakingEfficiency)
        {
            bool ok = false;
            double efficiency = ui->stakingEfficiency->text().toDouble(&ok);

            if (!ok)
            {
                emit stakingEfficiencyValid(ui->stakingEfficiency, false);
            }
            else
            {
                if (efficiency < 75.0 || efficiency > 98.0)
                {
                    emit stakingEfficiencyValid(ui->stakingEfficiency, false);
                }
                else
                {
                    emit stakingEfficiencyValid(ui->stakingEfficiency, true);
                }
            }
        }

        if (object == ui->minPostSplitOutputValue)
        {
            bool ok = false;
            CAmount post_split_min_value = (CAmount) ui->minPostSplitOutputValue->text().toULong(&ok) * COIN;

            if (!ok)
            {
                emit minStakeSplitValueValid(ui->minPostSplitOutputValue, false);
            }
            else
            {
                if (post_split_min_value < MIN_STAKE_SPLIT_VALUE_GRC * COIN || post_split_min_value > MAX_MONEY)
                {
                    emit minStakeSplitValueValid(ui->minPostSplitOutputValue, false);
                }
                else
                {
                    emit minStakeSplitValueValid(ui->minPostSplitOutputValue, true);
                }
            }
        }

        if (object == ui->pollExpireNotifyLineEdit) {
            bool ok = false;
            double hours = ui->pollExpireNotifyLineEdit->text().toDouble(&ok);

            if (!ok) {
                emit pollExpireNotifyValid(ui->pollExpireNotifyLineEdit, false);
            } else {
                if (hours >= 0.25 && hours <= 24.0 * 7.0) {
                    emit pollExpireNotifyValid(ui->pollExpireNotifyLineEdit, true);
                } else {
                    emit pollExpireNotifyValid(ui->pollExpireNotifyLineEdit, false);
                }
            }
        }
    }

    // This is required to provide immediate feedback on invalid allocation entries on in place editing.
    if (object == ui->sidestakingTableView) {
        if (model->getSideStakeTableModel()->getEditStatus() == SideStakeTableModel::INVALID_ALLOCATION) {
            emit sidestakeAllocationInvalid();
        }

        if (model->getSideStakeTableModel()->getEditStatus() == SideStakeTableModel::INVALID_DESCRIPTION) {
            emit sidestakeDescriptionInvalid();
        }
    }

   return QDialog::eventFilter(object, event);
}

void OptionsDialog::sidestakeSelectionChanged()
{
    QTableView *table = ui->sidestakingTableView;

    if (table->selectionModel()->hasSelection()) {
        QModelIndexList indexes = ui->sidestakingTableView->selectionModel()->selectedRows();

        if (indexes.size() > 1) {
            ui->pushButtonEditSideStake->setEnabled(false);
            ui->pushButtonDeleteSideStake->setEnabled(false);
        } else if (model->getSideStakeTableModel()->isMandatory(indexes.at(0).row())) {
            ui->pushButtonEditSideStake->setEnabled(false);
            ui->pushButtonDeleteSideStake->setEnabled(false);
        } else {
            ui->pushButtonEditSideStake->setEnabled(true);
            ui->pushButtonDeleteSideStake->setEnabled(true);
        }
    }
}

void OptionsDialog::handleSideStakeAllocationInvalid()
{
    model->getSideStakeTableModel()->refresh();

    QMessageBox::warning(this, windowTitle(),
                         tr("The entered allocation is not valid and is reverted. Check to make sure "
                            "that the allocation is greater than or equal to zero and when added to the other "
                            "allocations totals less than 100."),
                         QMessageBox::Ok, QMessageBox::Ok);
}

void OptionsDialog::handleSideStakeDescriptionInvalid()
{
    model->getSideStakeTableModel()->refresh();

    QMessageBox::warning(this, windowTitle(),
                         tr("The entered description is not valid. Check to make sure that the "
                            "description only contains letters, numbers, spaces, periods, or "
                            "underscores."),
                         QMessageBox::Ok, QMessageBox::Ok);
}

void OptionsDialog::updateSideStakeTableView()
{
    ui->sidestakingTableView->update();
}

void OptionsDialog::resizeSideStakeTableColumns(const bool& neighbor_pair_adjust, const int& index,
                                         const int& old_size, const int& new_size)
{
    // This prevents unwanted recursion to here from addressBookSectionResized.
    m_resize_columns_in_progress = true;

    if (!model) {
        m_resize_columns_in_progress = false;

        return;
    }

    if (!m_init_column_sizes_set) {
        for (int i = 0; i < (int) m_table_column_sizes.size(); ++i) {
            ui->sidestakingTableView->horizontalHeader()->resizeSection(i, m_table_column_sizes[i]);


            GUILogPrint(GUILogCategory::VERBOSE, "INFO: %s: section size = %i",
                     __func__,
                     ui->sidestakingTableView->horizontalHeader()->sectionSize(i));
        }

        GUILogPrint(GUILogCategory::VERBOSE, "INFO: %s: header width = %i",
                 __func__,
                 ui->sidestakingTableView->horizontalHeader()->width()
                 );

        m_init_column_sizes_set = true;
        m_resize_columns_in_progress = false;

        return;
    }

    if (neighbor_pair_adjust) {
        if (index != SideStakeTableModel::all_ColumnIndex.size() - 1) {
            int new_neighbor_section_size = ui->sidestakingTableView->horizontalHeader()->sectionSize(index + 1)
                                            + old_size - new_size;

            ui->sidestakingTableView->horizontalHeader()->resizeSection(
                index + 1, new_neighbor_section_size);

                   // This detects and deals with the case where the resize of a column tries to force the neighbor
                   // to a size below its minimum, in which case we have to reverse out the attempt.
            if (ui->sidestakingTableView->horizontalHeader()->sectionSize(index + 1)
                != new_neighbor_section_size) {
                ui->sidestakingTableView->horizontalHeader()->resizeSection(
                    index,
                    ui->sidestakingTableView->horizontalHeader()->sectionSize(index)
                        + new_neighbor_section_size
                        - ui->sidestakingTableView->horizontalHeader()->sectionSize(index + 1));
            }
        } else {
            // Do not allow the last column to be resized because there is no adjoining neighbor to the right
            // and we are maintaining the total width fixed to the size of the containing frame.
            ui->sidestakingTableView->horizontalHeader()->resizeSection(index, old_size);
        }

        m_resize_columns_in_progress = false;

        return;
    }

           // This is the proportional resize case when the window is resized.
    const int width = ui->sidestakingTableView->horizontalHeader()->width() - 5;

    int orig_header_width = 0;

    for (const auto& iter : SideStakeTableModel::all_ColumnIndex) {
        orig_header_width += ui->sidestakingTableView->horizontalHeader()->sectionSize(iter);
    }

    if (!width || !orig_header_width) return;

    for (const auto& iter : SideStakeTableModel::all_ColumnIndex) {
        int section_size = ui->sidestakingTableView->horizontalHeader()->sectionSize(iter);

        ui->sidestakingTableView->horizontalHeader()->resizeSection(
            iter, section_size * width / orig_header_width);
    }

    m_resize_columns_in_progress = false;
}

void OptionsDialog::resizeEvent(QResizeEvent *event)
{
    resizeSideStakeTableColumns();

    QWidget::resizeEvent(event);
}

void OptionsDialog::sidestakeTableSectionResized(int index, int old_size, int new_size)
{
    // Avoid implicit recursion between resizeTableColumns and addressBookSectionResized
    if (m_resize_columns_in_progress) return;

    resizeSideStakeTableColumns(true, index, old_size, new_size);
}

void OptionsDialog::tabWidgetSelectionChanged(int index)
{
    // Index = 2 is the sidestaking tab for the current tab order.
    if (index == 2) {
        resizeSideStakeTableColumns();
    }
}
