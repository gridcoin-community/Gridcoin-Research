#include "sendcoinsdialog.h"
#include "chainparams.h"
#include "clientmodel.h"
#include "ui_sendcoinsdialog.h"

#include "addresstablemodel.h"
#include "addressbookpage.h"

#include "bitcoinunits.h"
#include "optionsmodel.h"
#include "sendcoinsentry.h"
#include "guiutil.h"
#include "askpassphrasedialog.h"

#include "key_io.h"
#include "coincontroldialog.h"
#include "consolidateunspentdialog.h"
#include "consolidateunspentwizard.h"
#include "qt/decoration.h"

#include <QCoreApplication>
#include <QMessageBox>
#include <QLocale>
#include <QTextDocument>
#include <QScrollBar>
#include <QClipboard>

SendCoinsDialog::SendCoinsDialog(QWidget* parent)
             : QDialog(parent)
             , ui(new Ui::SendCoinsDialog)
             , coinControl(new interfaces::WalletCoinControl)
             , payAmounts(new QList<qint64>)
             , model(nullptr)
{
    ui->setupUi(this);

    GRC::ScaleFontPointSize(ui->headerTitleLabel, 15);
    GRC::ScaleFontPointSize(ui->headerBalanceLabel, 14);
    GRC::ScaleFontPointSize(ui->headerBalanceCaptionLabel, 8);

    addEntry();

    connect(ui->addButton, &QPushButton::clicked, this, &SendCoinsDialog::addEntry);
    connect(ui->clearButton, &QPushButton::clicked, this, &SendCoinsDialog::clear);

    // Coin Control
    ui->coinControlChangeEdit->setFont(GUIUtil::bitcoinAddressFont());
    connect(ui->coinControlFeaturesButton, &QPushButton::clicked, this, &SendCoinsDialog::toggleCoinControl);
    connect(ui->coinControlPushButton, &QPushButton::clicked, this, &SendCoinsDialog::coinControlButtonClicked);
    connect(ui->coinControlConsolidateWizardPushButton, &QPushButton::clicked, this, &SendCoinsDialog::coinControlConsolidateWizardButtonClicked);
    connect(ui->coinControlResetPushButton, &QPushButton::clicked, this, &SendCoinsDialog::coinControlResetButtonClicked);
#if QT_VERSION >= QT_VERSION_CHECK(6, 7, 0) // strictly it's 6.7+ for checkStateChanged
    connect(ui->coinControlChangeCheckBox, &QCheckBox::checkStateChanged, this, &SendCoinsDialog::coinControlChangeChecked);
#else
    connect(ui->coinControlChangeCheckBox, &QCheckBox::stateChanged, this, &SendCoinsDialog::coinControlChangeChecked);
#endif
    connect(ui->coinControlChangeEdit, &QLineEdit::textEdited, this, &SendCoinsDialog::coinControlChangeEdited);

    // Coin Control: clipboard actions
    QAction *clipboardQuantityAction = new QAction(tr("Copy quantity"), this);
    QAction *clipboardAmountAction = new QAction(tr("Copy amount"), this);
    QAction *clipboardFeeAction = new QAction(tr("Copy fee"), this);
    QAction *clipboardAfterFeeAction = new QAction(tr("Copy after fee"), this);
    QAction *clipboardBytesAction = new QAction(tr("Copy bytes"), this);
    QAction *clipboardLowOutputAction = new QAction(tr("Copy low output"), this);
    QAction *clipboardChangeAction = new QAction(tr("Copy change"), this);
    connect(clipboardQuantityAction, &QAction::triggered, this, &SendCoinsDialog::coinControlClipboardQuantity);
    connect(clipboardAmountAction, &QAction::triggered, this, &SendCoinsDialog::coinControlClipboardAmount);
    connect(clipboardFeeAction, &QAction::triggered, this, &SendCoinsDialog::coinControlClipboardFee);
    connect(clipboardAfterFeeAction, &QAction::triggered, this, &SendCoinsDialog::coinControlClipboardAfterFee);
    connect(clipboardBytesAction, &QAction::triggered, this, &SendCoinsDialog::coinControlClipboardBytes);
    connect(clipboardLowOutputAction, &QAction::triggered, this, &SendCoinsDialog::coinControlClipboardLowOutput);
    connect(clipboardChangeAction, &QAction::triggered, this, &SendCoinsDialog::coinControlClipboardChange);
    ui->coinControlQuantityLabel->addAction(clipboardQuantityAction);
    ui->coinControlAmountLabel->addAction(clipboardAmountAction);
    ui->coinControlFeeLabel->addAction(clipboardFeeAction);
    ui->coinControlAfterFeeLabel->addAction(clipboardAfterFeeAction);
    ui->coinControlBytesLabel->addAction(clipboardBytesAction);
    ui->coinControlLowOutputLabel->addAction(clipboardLowOutputAction);
    ui->coinControlChangeLabel->addAction(clipboardChangeAction);

    fNewRecipientAllowed = true;
}

bool SendCoinsDialog::messageContractsAllowed() const
{
    // No client model: say yes and let the node decide. This covers both ends of
    // the model's life -- before BitcoinGUI hands it over, and after the shutdown
    // teardown clears it, which is when the pointer would otherwise be dangling.
    // Hiding the field on a guess would be the wrong failure anyway: it is a
    // convenience, and wallet/interfaces.cpp drops the message regardless if the
    // network has disabled MESSAGE contracts.
    if (!m_client_model) return true;

    // nBestHeight + 1: the first block a transaction started now could be mined
    // in, which is the height CheckContracts will judge its contracts by.
    return IsMessageContractEnabled(m_client_model->getNumBlocks() + 1);
}

void SendCoinsDialog::updateMessageFieldVisibility()
{
    // Two conditions, deliberately in one place. A transaction can carry only one
    // message, so only the first entry ever offers the field; and once the network
    // disables MESSAGE contracts no entry does.
    //
    // TODO: separate the message field from the context of each output. Leaving
    // this field in the first output group gives the impression that only the
    // first recipient can see the message.
    const bool allowed = messageContractsAllowed();

    for (int i = 0; i < ui->entries->count(); ++i) {
        auto* entry = qobject_cast<SendCoinsEntry*>(ui->entries->itemAt(i)->widget());
        if (entry) entry->setMessageEnabled(allowed && i == 0);
    }
}

void SendCoinsDialog::setClientModel(ClientModel *client_model)
{
    m_client_model = client_model;
    if (!client_model) return;

    // The disable height is a block height, so the field's visibility can change
    // underneath an open send page. Re-evaluate as blocks arrive rather than only
    // when entries are added or removed.
    connect(client_model, &ClientModel::numBlocksChanged, this,
            [this]() { updateMessageFieldVisibility(); });

    updateMessageFieldVisibility();
}

void SendCoinsDialog::setModel(WalletModel *model)
{
    this->model = model;

    for(int i = 0; i < ui->entries->count(); ++i)
    {
        SendCoinsEntry *entry = qobject_cast<SendCoinsEntry*>(ui->entries->itemAt(i)->widget());
        if(entry)
        {
            entry->setModel(model);
        }
    }
    if (model && model->getOptionsModel())
    {
        setBalance(model->getBalance(), model->getStake(), model->getUnconfirmedBalance(), model->getImmatureBalance());
        connect(model, &WalletModel::balanceChanged, this, &SendCoinsDialog::setBalance);
        connect(model->getOptionsModel(), &OptionsModel::displayUnitChanged, this, &SendCoinsDialog::updateDisplayUnit);

        // Update icons according to the stylesheet
        connect(model->getOptionsModel(), &OptionsModel::walletStylesheetChanged, this, &SendCoinsDialog::updateIcons);

        // Coin Control
        connect(model->getOptionsModel(), &OptionsModel::displayUnitChanged, this, &SendCoinsDialog::coinControlUpdateLabels);
        connect(model->getOptionsModel(), &OptionsModel::coinControlFeaturesChanged, this, &SendCoinsDialog::coinControlFeatureChanged);
        ui->coinControlContentWidget->setVisible(model->getOptionsModel()->getCoinControlFeatures());
        coinControlUpdateLabels();

        // set the icons according to the style options
        updateIcons();
    }
}

SendCoinsDialog::~SendCoinsDialog()
{
    delete ui;
    delete coinControl;
    delete payAmounts;
}

QString SendCoinsDialog::FormatSendConfirmation(const QList<SendCoinsRecipient>& recipients,
                                                CAmount fee_rate_per_kb, const QString& change_address)
{
    QStringList formatted;
    for (const SendCoinsRecipient& rcp : recipients) {
        QString amountStr = BitcoinUnits::formatWithUnit(BitcoinUnits::BTC, rcp.amount);
        if (rcp.fSubtractFeeFromAmount)
        {
            amountStr += " " + tr("(minus fee)");
        }
        formatted.append(tr("<b>%1</b> to %2 (%3)").arg(amountStr,
              rcp.label.toHtmlEscaped(), rcp.address.toHtmlEscaped()));
    }

    QString text = tr("Are you sure you want to send %1?").arg(formatted.join(tr(" and ")));

    text += "<br><br>" + tr("Transaction fee: %1 per kB").arg(
        BitcoinUnits::formatWithUnit(BitcoinUnits::BTC, fee_rate_per_kb));

    if (!change_address.isEmpty())
    {
        text += "<br>" + tr("Change to: %1").arg(change_address.toHtmlEscaped());
    }

    return text;
}

void SendCoinsDialog::on_sendButton_clicked()
{
    QList<SendCoinsRecipient> recipients;
    bool valid = true;

    if(!model)
        return;

    for(int i = 0; i < ui->entries->count(); ++i)
    {
        SendCoinsEntry *entry = qobject_cast<SendCoinsEntry*>(ui->entries->itemAt(i)->widget());
        if(entry)
        {
            if(entry->validate())
            {
                recipients.append(entry->getValue());
            }
            else
            {
                valid = false;
            }
        }
    }

    if(!valid || recipients.isEmpty())
    {
        return;
    }

    // The dialog's coin-control selection is already the boundary value type,
    // so pass it straight through when coin-control features are on. dest_change
    // is only ever set to a valid encoded address (see the change handlers), so
    // no re-validation is needed here.
    std::optional<interfaces::WalletCoinControl> coin_control;
    if (model->getOptionsModel() && model->getOptionsModel()->getCoinControlFeatures())
    {
        coin_control = *coinControl;
    }

    // Format confirmation message
    const QString change_address = (coin_control && !coin_control->dest_change.empty())
        ? QString::fromStdString(coin_control->dest_change) : QString();

    fNewRecipientAllowed = false;

    QMessageBox::StandardButton retval = QMessageBox::question(this, tr("Confirm send coins"),
                          FormatSendConfirmation(recipients, model->getTransactionFeeRate(), change_address),
          QMessageBox::Yes|QMessageBox::Cancel,
          QMessageBox::Cancel);

    if(retval != QMessageBox::Yes)
    {
        fNewRecipientAllowed = true;
        return;
    }

    WalletModel::UnlockContext ctx(model->requestUnlock(CapabilityKind::Send));
    if(!ctx.isValid())
    {
        // Unlock wallet was cancelled
        fNewRecipientAllowed = true;
        return;
    }

    WalletModel::SendCoinsReturn sendstatus;

    // Fee-confirmation loop. When the required fee exceeds both the
    // configured transaction fee and what the user has accepted so far,
    // sendCoins returns FeeConfirmationRequired WITHOUT committing; we ask
    // here — with no core locks held, unlike the eliminated ThreadSafeAskFee
    // modal, which used to block inside the wallet's LOCK2 scope — and
    // re-invoke with the accepted fee. The transaction is recreated from
    // current wallet state on each pass, so a fee that meanwhile grew past
    // the accepted amount is asked about again, never silently committed.
    // The accepted fee only ratchets up, so re-prompts need a strictly
    // rising fee (e.g. randomized coin selection crossing a size tier);
    // the attempt cap keeps a pathological oscillation finite.
    qint64 acceptedFee = 0;
    for (int nFeePromptAttempt = 0; ; ++nFeePromptAttempt)
    {
        sendstatus = model->sendCoins(recipients, coin_control, acceptedFee);

        if (sendstatus.status != WalletModel::FeeConfirmationRequired)
        {
            break;
        }

        if (nFeePromptAttempt >= 10)
        {
            // Surface a visible error rather than Aborted: the user has been
            // explicitly confirming fees, so a silent no-op would read as a
            // sent transaction. Nothing was committed.
            sendstatus = WalletModel::TransactionCreationFailed;
            break;
        }

        // Deliberate context pin: these strings shipped for years from
        // BitcoinGUI::askFee, so every locale's translation lives under the
        // BitcoinGUI context in src/qt/locale/*.ts. Look them up there
        // rather than orphaning the translations with this dialog's own
        // tr() context.
        QString strMessage =
            QCoreApplication::translate("BitcoinGUI",
               "This transaction is over the size limit.  You can still send it for a fee of %1, "
               "which goes to the nodes that process your transaction and helps to support the network.  "
               "Do you want to pay the fee?").arg(
                    BitcoinUnits::formatWithUnit(BitcoinUnits::BTC, sendstatus.fee));
        QMessageBox::StandardButton retval = QMessageBox::question(
              this, QCoreApplication::translate("BitcoinGUI", "Confirm transaction fee"), strMessage,
              QMessageBox::Yes|QMessageBox::Cancel, QMessageBox::Yes);

        if (retval != QMessageBox::Yes)
        {
            sendstatus = WalletModel::Aborted;
            break;
        }

        acceptedFee = sendstatus.fee;
    }

    switch(sendstatus.status)
    {
    case WalletModel::InvalidAddress:
        QMessageBox::warning(this, tr("Send Coins"),
            tr("The recipient address is not valid, please recheck."),
            QMessageBox::Ok, QMessageBox::Ok);
        break;
    case WalletModel::InvalidAmount:
        QMessageBox::warning(this, tr("Send Coins"),
            tr("The amount to pay must be larger than 0."),
            QMessageBox::Ok, QMessageBox::Ok);
        break;
    case WalletModel::AmountExceedsBalance:
        QMessageBox::warning(this, tr("Send Coins"),
            tr("The amount exceeds your balance."),
            QMessageBox::Ok, QMessageBox::Ok);
        break;
    case WalletModel::AmountWithFeeExceedsBalance:
        QMessageBox::warning(this, tr("Send Coins"),
            tr("The total exceeds your balance when the %1 transaction fee is included.").
            arg(BitcoinUnits::formatWithUnit(BitcoinUnits::BTC, sendstatus.fee)),
            QMessageBox::Ok, QMessageBox::Ok);
        break;
    case WalletModel::FeeExceedsSubtractedAmount:
        QMessageBox::warning(this, tr("Send Coins"),
            tr("The fee (%1), including any message burn, exceeds the amount being sent to a "
               "recipient with 'Subtract fee from amount' enabled. Please enter a larger amount.")
            .arg(BitcoinUnits::formatWithUnit(BitcoinUnits::BTC, sendstatus.fee)),
            QMessageBox::Ok, QMessageBox::Ok);
        break;
    case WalletModel::DuplicateAddress:
        QMessageBox::warning(this, tr("Send Coins"),
            tr("Duplicate address found, can only send to each address once per send operation."),
            QMessageBox::Ok, QMessageBox::Ok);
        break;
    case WalletModel::TransactionCreationFailed:
        QMessageBox::warning(this, tr("Send Coins"),
            tr("Error: Transaction creation failed."),
            QMessageBox::Ok, QMessageBox::Ok);
        break;
    case WalletModel::WalletUnlockedForStakingOnly:
        QMessageBox::warning(this, tr("Send Coins"),
            tr("Error: The wallet is unlocked for staking only, and the passphrase entered for "
               "this send no longer applies (it lasts five minutes). Send again, and enter the "
               "passphrase when asked."),
            QMessageBox::Ok, QMessageBox::Ok);
        break;
    case WalletModel::TransactionCommitFailed:
        QMessageBox::warning(this, tr("Send Coins"),
            tr("Error: The transaction was rejected. This might happen if some of the coins in your wallet were already spent, such as if you used a copy of wallet.dat and coins were spent in the copy but not marked as spent here."),
            QMessageBox::Ok, QMessageBox::Ok);
        break;
    case WalletModel::FeeConfirmationRequired: // cannot reach here: consumed by the loop above
        break;
    case WalletModel::Aborted: // User aborted, nothing to do
        break;
    case WalletModel::OK:
        accept();
        coinControl->UnSelectAll();
        coinControlUpdateLabels();
        break;
    }
    fNewRecipientAllowed = true;
}

void SendCoinsDialog::clear()
{
    // Remove every entry; addEntry() below puts one empty entry back.
    while(ui->entries->count())
    {
        // takeAt() hands over the item as well as the widget in it.
        QLayoutItem* const item = ui->entries->takeAt(0);
        delete item->widget();
        delete item;
    }
    addEntry();

    updateRemoveEnabled();

    ui->sendButton->setDefault(true);
}

void SendCoinsDialog::reject()
{
    clear();
}

void SendCoinsDialog::accept()
{
    clear();
}

SendCoinsEntry *SendCoinsDialog::addEntry()
{
    SendCoinsEntry *entry = new SendCoinsEntry(this);
    entry->setModel(model);
    ui->entries->addWidget(entry);
    connect(entry, &SendCoinsEntry::removeEntry, this, &SendCoinsDialog::removeEntry);
    connect(entry, &SendCoinsEntry::payAmountChanged, this, &SendCoinsDialog::coinControlUpdateLabels);

    updateRemoveEnabled();

    // Focus the field, so that entry can start immediately
    entry->clear();
    entry->setFocus();
    ui->scrollAreaWidgetContents->resize(ui->scrollAreaWidgetContents->sizeHint());
    QCoreApplication::instance()->processEvents();
    QScrollBar* bar = ui->scrollArea->verticalScrollBar();
    if(bar)
        bar->setSliderPosition(bar->maximum());
    return entry;
}

void SendCoinsDialog::updateRemoveEnabled()
{
    // Remove buttons are enabled as soon as there is more than one send-entry
    bool enabled = (ui->entries->count() > 1);
    for(int i = 0; i < ui->entries->count(); ++i)
    {
        SendCoinsEntry *entry = qobject_cast<SendCoinsEntry*>(ui->entries->itemAt(i)->widget());
        if(entry)
        {
            entry->setRemoveEnabled(enabled);
        }
    }

    updateMessageFieldVisibility();
    setupTabChain(nullptr);
    coinControlUpdateLabels();
}

void SendCoinsDialog::removeEntry(SendCoinsEntry* entry)
{
    // This can run inside the click handler of the entry's own remove button, so take
    // the entry off the page now and let the event loop delete it.
    ui->entries->removeWidget(entry);
    entry->hide();
    entry->deleteLater();
    updateRemoveEnabled();
}

QWidget *SendCoinsDialog::setupTabChain(QWidget *prev)
{
    for(int i = 0; i < ui->entries->count(); ++i)
    {
        SendCoinsEntry *entry = qobject_cast<SendCoinsEntry*>(ui->entries->itemAt(i)->widget());
        if(entry)
        {
            prev = entry->setupTabChain(prev);
        }
    }
    QWidget::setTabOrder(prev, ui->addButton);
    QWidget::setTabOrder(ui->addButton, ui->sendButton);
    return ui->sendButton;
}

void SendCoinsDialog::pasteEntry(const SendCoinsRecipient &rv)
{
    if(!fNewRecipientAllowed)
        return;

    SendCoinsEntry* entry = nullptr;
    // Replace the first entry if it is still unused
    if(ui->entries->count() == 1)
    {
        SendCoinsEntry *first = qobject_cast<SendCoinsEntry*>(ui->entries->itemAt(0)->widget());
        if(first->isClear())
        {
            entry = first;
        }
    }
    if(!entry)
    {
        entry = addEntry();
    }

    entry->setValue(rv);
}

bool SendCoinsDialog::handleURI(const QString &uri)
{
    SendCoinsRecipient rv;
    // URI has to be valid
    if (GUIUtil::parseBitcoinURI(uri, &rv))
    {
        CTxDestination address = DecodeDestination(rv.address.toStdString());
        if (!IsValidDestination(address))
            return false;
        pasteEntry(rv);
        return true;
    }

    return false;
}

void SendCoinsDialog::setBalance(qint64 balance, qint64 stake, qint64 unconfirmedBalance, qint64 immatureBalance)
{
    Q_UNUSED(stake);
    Q_UNUSED(unconfirmedBalance);
    Q_UNUSED(immatureBalance);
    if(!model || !model->getOptionsModel())
        return;

    int unit = model->getOptionsModel()->getDisplayUnit();

    ui->headerBalanceLabel->setText(BitcoinUnits::format(unit, balance));
    ui->headerBalanceCaptionLabel->setText(tr("Available (%1)").arg(BitcoinUnits::name(unit)));
}

void SendCoinsDialog::updateDisplayUnit()
{
    if(model && model->getOptionsModel())
    {
        // Update headerBalanceLabel with the current balance and the current unit
        int unit = model->getOptionsModel()->getDisplayUnit();

        ui->headerBalanceLabel->setText(BitcoinUnits::format(unit, model->getBalance()));
        ui->headerBalanceCaptionLabel->setText(tr("Available (%1)").arg(BitcoinUnits::name(unit)));
    }
}

void SendCoinsDialog::toggleCoinControl()
{
    if (model && model->getOptionsModel()) {
        model->getOptionsModel()->toggleCoinControlFeatures();
    }
}

// Coin Control: copy label "Quantity" to clipboard
void SendCoinsDialog::coinControlClipboardQuantity()
{
    QApplication::clipboard()->setText(ui->coinControlQuantityLabel->text());
}

// Coin Control: copy label "Amount" to clipboard
void SendCoinsDialog::coinControlClipboardAmount()
{
    QString text = ui->coinControlAmountLabel->text().left(ui->coinControlAmountLabel->text().indexOf(" "));
    text.remove(BitcoinUnits::THIN_SPACE);
    QApplication::clipboard()->setText(text);
}

// Coin Control: copy label "Fee" to clipboard
void SendCoinsDialog::coinControlClipboardFee()
{
    QString text = ui->coinControlFeeLabel->text().left(ui->coinControlFeeLabel->text().indexOf(" "));
    text.remove(BitcoinUnits::THIN_SPACE);
    QApplication::clipboard()->setText(text);
}

// Coin Control: copy label "After fee" to clipboard
void SendCoinsDialog::coinControlClipboardAfterFee()
{
    QString text = ui->coinControlAfterFeeLabel->text().left(ui->coinControlAfterFeeLabel->text().indexOf(" "));
    text.remove(BitcoinUnits::THIN_SPACE);
    QApplication::clipboard()->setText(text);
}

// Coin Control: copy label "Bytes" to clipboard
void SendCoinsDialog::coinControlClipboardBytes()
{
    QApplication::clipboard()->setText(ui->coinControlBytesLabel->text());
}

// Coin Control: copy label "Low output" to clipboard
void SendCoinsDialog::coinControlClipboardLowOutput()
{
    QApplication::clipboard()->setText(ui->coinControlLowOutputLabel->text());
}

// Coin Control: copy label "Change" to clipboard
void SendCoinsDialog::coinControlClipboardChange()
{
    QString text = ui->coinControlChangeLabel->text().left(ui->coinControlChangeLabel->text().indexOf(" "));
    text.remove(BitcoinUnits::THIN_SPACE);
    QApplication::clipboard()->setText(text);
}

// Coin Control: settings menu - coin control enabled/disabled by user
void SendCoinsDialog::coinControlFeatureChanged(bool checked)
{
    ui->coinControlContentWidget->setVisible(checked);
    updateCoinControlIcon();
    coinControlUpdateLabels();
}

// Coin Control: button inputs -> show actual coin control dialog
void SendCoinsDialog::coinControlButtonClicked()
{
    CoinControlDialog dlg(this, coinControl, payAmounts, hasSubtractFeeRecipient());
    dlg.setModel(model);

    connect(&dlg, &CoinControlDialog::selectedConsolidationRecipientSignal,
            this, &SendCoinsDialog::selectedConsolidationRecipient);

    dlg.exec();
    coinControlUpdateLabels();
}

void SendCoinsDialog::coinControlResetButtonClicked()
{
    coinControl->SetNull();
    coinControlUpdateLabels();
}

void SendCoinsDialog::coinControlConsolidateWizardButtonClicked()
{
    // The throwaway un-exec'd CoinControlDialog that used to be constructed
    // here existed only for its setModel -> updateView() side effect of
    // reconciling the selection against the wallet's current coins. The
    // windowed selection model performs that reconciliation itself at attach
    // (reconcileSelection), so the extra dialog — which would now register a
    // concurrent coin view for nothing — is gone.
    ConsolidateUnspentWizard wizard(this, coinControl, payAmounts);
    wizard.setModel(model);

    connect(&wizard, &ConsolidateUnspentWizard::selectedConsolidationRecipientSignal,
            this, &SendCoinsDialog::selectedConsolidationRecipient);

    wizard.exec();
    coinControlUpdateLabels();
}

void SendCoinsDialog::selectedConsolidationRecipient(SendCoinsRecipient consolidationRecipient)
{
    ui->coinControlChangeCheckBox->setChecked(true);
    ui->coinControlChangeEdit->setText(consolidationRecipient.address);

    for (int i = ui->entries->count() - 1; i >= 0; --i)
    {
        SendCoinsEntry *entry = qobject_cast<SendCoinsEntry*>(ui->entries->itemAt(i)->widget());

        if (entry)
        {
            removeEntry(entry);
        }
    }

    // The AddressTableModel substitutes the translated "(no label)" when the label is empty. If we use
    // that here, we will end up pasting a literal label of "(no label)". Because the translation (tr) should
    // be consistent between here and the AddressTableModel::data, it should match the conditional and be put
    // back to the desired empty QString.
    if (consolidationRecipient.label == tr("(no label)")) consolidationRecipient.label = QString();

    pasteEntry(consolidationRecipient);
}

// Coin Control: checkbox custom change address
void SendCoinsDialog::coinControlChangeChecked(int state)
{
    if (model)
    {
        // dest_change carries an encoded address (empty = let the wallet pick).
        // Store only a valid address so the node never has to re-validate.
        if (state == Qt::Checked)
        {
            const CTxDestination dest = DecodeDestination(ui->coinControlChangeEdit->text().toStdString());
            coinControl->dest_change = IsValidDestination(dest) ? EncodeDestination(dest) : std::string();
        }
        else
            coinControl->dest_change.clear();
    }

    ui->coinControlChangeEdit->setEnabled((state == Qt::Checked));
    ui->coinControlChangeAddressLabel->setEnabled((state == Qt::Checked));

    coinControlUpdateStatus();
}

// Coin Control: custom change address changed
void SendCoinsDialog::coinControlChangeEdited(const QString & text)
{
    if (model)
    {
        // dest_change carries an encoded address (empty = let the wallet pick).
        const CTxDestination dest = DecodeDestination(text.toStdString());
        coinControl->dest_change = IsValidDestination(dest) ? EncodeDestination(dest) : std::string();

        // label for the change address
        ui->coinControlChangeAddressLabel->setStyleSheet(QString());
        if (text.isEmpty())
            ui->coinControlChangeAddressLabel->setText(QString());
        else if (!IsValidDestination(DecodeDestination(text.toStdString())))
        {
            ui->coinControlChangeAddressLabel->setStyleSheet("QLabel{color:red;}");
            ui->coinControlChangeAddressLabel->setText(tr("WARNING: Invalid Gridcoin address"));
        }
        else
        {
            QString associatedLabel = model->getAddressTableModel()->labelForAddress(text);
            if (!associatedLabel.isEmpty())
                ui->coinControlChangeAddressLabel->setText(associatedLabel);
            else
            {
                CPubKey pubkey;
                CTxDestination dest = DecodeDestination(text.toStdString());
                CKeyID* keyid = std::get_if<CKeyID>(&dest);
                if (keyid && model->getPubKey(*keyid, pubkey))
                    ui->coinControlChangeAddressLabel->setText(tr("(no label)"));
                else
                {
                    ui->coinControlChangeAddressLabel->setStyleSheet("QLabel{color:red;}");
                    ui->coinControlChangeAddressLabel->setText(tr("WARNING: unknown change address"));
                }
            }
        }
    }
}

bool SendCoinsDialog::hasSubtractFeeRecipient() const
{
    for (int i = 0; i < ui->entries->count(); ++i)
    {
        SendCoinsEntry *entry = qobject_cast<SendCoinsEntry*>(ui->entries->itemAt(i)->widget());
        if (entry && entry->getValue().fSubtractFeeFromAmount) return true;
    }
    return false;
}

// Coin Control: update labels
void SendCoinsDialog::coinControlUpdateLabels()
{
    coinControlUpdateStatus();

    if (!model || !model->getOptionsModel() || !model->getOptionsModel()->getCoinControlFeatures())
        return;

    // set pay amounts
    payAmounts->clear();
    for (int i = 0; i < ui->entries->count(); ++i)
    {
        SendCoinsEntry *entry = qobject_cast<SendCoinsEntry*>(ui->entries->itemAt(i)->widget());
        if (entry) payAmounts->append(entry->getValue().amount);
    }

    if (coinControl->HasSelected())
    {
        // actual coin control calculation
        CoinControlDialog::updateLabels(model, coinControl, payAmounts, this, hasSubtractFeeRecipient());

        // show coin control stats
        ui->coinControlAutomaticallySelectedLabel->hide();
        ui->widgetCoinControl->show();
    }
    else
    {
        // hide coin control stats
        ui->coinControlAutomaticallySelectedLabel->show();
        ui->widgetCoinControl->hide();
        ui->coinControlInsuffFundsLabel->hide();
    }
}

void SendCoinsDialog::coinControlUpdateStatus()
{
    if (model
        && model->getOptionsModel()
        && model->getOptionsModel()->getCoinControlFeatures()
        && (coinControl->HasSelected() || ui->coinControlChangeCheckBox->isChecked()))
    {
        ui->coinControlStatusLabel->setText(tr("Active"));
        ui->coinControlStatusIconLabel->setPixmap(GRC::ScaleIcon(this, ":/icons/round_green_check", 16));
        return;
    }

    ui->coinControlStatusLabel->setText(tr("Inactive"));
    ui->coinControlStatusIconLabel->setPixmap(GRC::ScaleIcon(this, ":/icons/round_gray_x", 16));
}

void SendCoinsDialog::updateIcons()
{
#ifdef Q_OS_MACOS // Icons on push buttons are very uncommon on Mac
    ui->addButton->setIcon(QIcon());
    ui->clearButton->setIcon(QIcon());
    ui->sendButton->setIcon(QIcon());
#else
    if(model && model->getOptionsModel())
    {
        ui->sendButton->setIcon(QIcon(":/icons/send_"+model->getOptionsModel()->getCurrentStyle()));
    }
#endif

    updateCoinControlIcon();
}

void SendCoinsDialog::updateCoinControlIcon()
{
    if (!model || !model->getOptionsModel()) {
        return;
    }

    const QString theme = model->getOptionsModel()->getCurrentStyle();

    if (model->getOptionsModel()->getCoinControlFeatures()) {
        ui->coinControlFeaturesButton->setIcon(QIcon(":/icons/" + theme + "_chevron_down"));
    } else {
        ui->coinControlFeaturesButton->setIcon(QIcon(":/icons/" + theme + "_chevron_right"));
    }
}
