// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_SETTINGSMIGRATION_H
#define BITCOIN_QT_SETTINGSMIGRATION_H

#include <qt/optionsmodel.h>
#include <qt/walletmodel.h>

#include <functional>

//! Runs \p apply under a Settings elevation for
//! OptionsModel::migrateElevatedCoreSettings(). \p show_message tells the user
//! what the passphrase is for; it runs only when the wallet needs the passphrase
//! and something can ask for it.
//!
//! A function rather than a lambda written into StartGridcoinQt, so that
//! test_gridcoin-qt runs this exact code (WalletModelTests).
inline OptionsModel::ElevationOutcome ElevateForSettingsMigration(WalletModel& wallet_model,
                                                                  const std::function<void()>& show_message,
                                                                  const std::function<void()>& apply)
{
    const WalletModel::EncryptionStatus status = wallet_model.getEncryptionStatus();
    if (status == WalletModel::Locked || status == WalletModel::UnlockedForStakingOnly) {
        if (!wallet_model.canAskForPassphrase()) return OptionsModel::ElevationOutcome::CannotAsk;
        show_message();
    }

    const WalletModel::UnlockContext ctx(wallet_model.requestUnlock(CapabilityKind::Settings));
    if (!ctx.isValid()) {
        // requestUnlock() reads the lock state again, and the wallet can be
        // locked between the two reads: nobody was asked then either.
        return wallet_model.canAskForPassphrase() ? OptionsModel::ElevationOutcome::Declined
                                                  : OptionsModel::ElevationOutcome::CannotAsk;
    }

    apply();
    return OptionsModel::ElevationOutcome::Given;
}

#endif // BITCOIN_QT_SETTINGSMIGRATION_H
