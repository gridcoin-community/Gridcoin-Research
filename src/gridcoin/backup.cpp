// Copyright (c) 2014-2021 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "gridcoin/backup.h"
#include "init.h"
#include "wallet/walletdb.h"
#include "wallet/wallet.h"
#include "util.h"
#include "util/dir_permissions.h"
#include "util/fsmodes.h"
#include "util/time.h"
#include <algorithm>
#include <atomic>
#include <functional>
#include <limits>
#include <optional>

#include <string>
#include <utility>

using namespace GRC;

fs::path GRC::GetBackupPath()
{
    fs::path defaultDir = GetDataDir() / "walletbackups";
    return gArgs.GetArg("-backupdir", defaultDir.string());
}

std::string GRC::GetBackupFilename(const std::string& basename, const std::string& suffix)
{
    std::string sBackupFilename;
    fs::path rpath;
    sBackupFilename = basename + "-" + std::string(FormatISO8601DateTimeDashSep(GetTime()));
    if (!suffix.empty())
        sBackupFilename = sBackupFilename + "-" + suffix;
    rpath = GetBackupPath() / sBackupFilename;
    return rpath.string();
}

bool GRC::BackupsEnabled()
{
    // If either of these configuration options is explicitly set to zero,
    // disable backups completely:
    return gArgs.GetArg("-walletbackupinterval", 1) > 0
        && gArgs.GetArg("-walletbackupintervalsecs", 1) > 0;
}

int64_t GRC::GetBackupInterval()
{
    int64_t backup_interval_secs = gArgs.GetArg("-walletbackupintervalsecs", 86400);

    // The deprecated -walletbackupinterval option specifies the backup interval
    // as the number of blocks that pass. If someone still uses this in a config
    // file, we'll honor it for now:
    //
    if (gArgs.IsArgSet("-walletbackupinterval")) {
        backup_interval_secs = gArgs.GetArg("-walletbackupinterval", 900) * 90;
    }

    return backup_interval_secs;
}

void GRC::RunBackupJob()
{
    TRY_LOCK(cs_main, locked_main);

    if (!locked_main) {
        return;
    }

    TRY_LOCK(pwalletMain->cs_wallet, locked_wallet);

    if (!locked_wallet) {
        return;
    }

    const int64_t now = GetTimeSeconds();

    static const int64_t interval = GetBackupInterval();
    static int64_t last_backup_time = pwalletMain->GetLastBackupTime();

    std::vector<std::string> backup_file_type;

    backup_file_type.push_back("wallet.dat");
    backup_file_type.push_back("gridcoinresearch.conf");
    backup_file_type.push_back("gridcoinsettings.json");

    std::vector<std::string> files_removed;

    // The scheduler runs this job at a faster rate than the configured backup
    // interval in case this function skips a cycle because of lock contention
    // in a busy wallet, so we double check the time:
    //
    if (now < last_backup_time + interval) {
        return;
    }

    // Store the last backup time to the wallet file so that we can resume the
    // configured backup schedule between node restarts:
    //
    pwalletMain->StoreLastBackupTime(now);

    const bool wallet_result = BackupWallet(*pwalletMain, GetBackupFilename(backup_file_type[0]));
    const bool config_result = BackupConfigFile(GetBackupFilename(backup_file_type[1]));
    const bool settings_result = BackupSettingsFile(GetBackupFilename(backup_file_type[2]));
    const bool maintain_backups_result = MaintainBackups(GetBackupPath(), backup_file_type, 0, 0, files_removed);

    LogPrintf("%s: Scheduled backup results: Wallet: %s; Config: %s; Settings: %s; History Maintenance: %s, %d files removed",
        __func__,
        (wallet_result ? "succeeded" : "failed"),
        (config_result ? "succeeded" : "failed"),
        (settings_result ? "succeeded" : "failed"),
        (maintain_backups_result ? "succeeded" : "failed"),
        files_removed.size());

    last_backup_time = now;
}

namespace {
std::atomic<bool> g_unrestricted_backup_logged{false};
} // anonymous namespace

bool GRC::LogUnrestrictedBackupOnce(const fs::path& dir, const std::string& reason)
{
    if (g_unrestricted_backup_logged.exchange(true)) return false;

    LogPrintf("WARNING: wallet backups in %s cannot be made owner-only (%s). They are written anyway, and other "
              "users of this computer may be able to read them.",
              dir.string(), reason);
    return true;
}

void GRC::ResetUnrestrictedBackupLogForTesting()
{
    g_unrestricted_backup_logged = false;
}

namespace {
//! Creates the directory a backup goes into, owner-only when this call creates it and the
//! filesystem allows it. A directory that cannot be restricted (a filesystem without POSIX
//! modes, such as FAT, or a volume that keeps no ACL) is kept and the backup goes ahead, with
//! one log line per process: a backup that other users might read is better than no backup,
//! and an encrypted wallet's backup cannot be spent without the passphrase. A directory that
//! exists keeps the mode the operator gave it.
//! A transfer snapshot's directory is created strictly owner-only, or refused.
void CreateBackupDirectory(const fs::path& dir, GRC::BackupTarget kind = GRC::BackupTarget::BackupDirectory)
{
    // A target with no directory part goes into the working directory.
    if (dir.empty()) return;

    std::string error;
    std::optional<std::string> unrestricted;
    const bool made = kind == GRC::BackupTarget::TransferSnapshot
                          ? util::CreateOwnerOnlyDirectory(dir, error)
                          : util::CreateDirectoryRestrictedIfPossible(dir, error, unrestricted);
    if (!made) {
        throw fs::filesystem_error(error, dir, boost::system::errc::make_error_code(boost::system::errc::io_error));
    }
    if (unrestricted) GRC::LogUnrestrictedBackupOnce(dir, *unrestricted);
}

//! Copies a backup file over its target. A new target is created owner-only (0600 on POSIX, the
//! owner-only access list on Windows), so it is owner-only before any data is written; a target
//! that exists keeps its mode or list. A new target that the filesystem does not keep owner-only
//! is logged as CreateBackupDirectory logs, or, for a transfer snapshot, removed and refused.
void CopyBackupFile(const fs::path& source, const fs::path& target,
                    GRC::BackupTarget kind = GRC::BackupTarget::BackupDirectory)
{
    if (const std::optional<std::string> unrestricted = fsmodes::CopyFileOwnerOnly(source, target)) {
        if (kind == GRC::BackupTarget::TransferSnapshot) {
            boost::system::error_code ec;
            fs::remove(target, ec);
            throw fs::filesystem_error("the copy is not owner-only: " + *unrestricted, target,
                                       boost::system::errc::make_error_code(
                                           boost::system::errc::operation_not_permitted));
        }
        GRC::LogUnrestrictedBackupOnce(target.parent_path(), *unrestricted);
    }
}
} // anonymous namespace

namespace {
//! Shared implementation of the file-copy logic used by BackupConfigFile and
//! BackupSettingsFile, so callers only have to provide the source path, the
//! destination string, and a label for logging.
bool BackupPlainFile(const fs::path& source, const std::string& strDest, const char* label)
{
    fs::path target = strDest;
    try
    {
        CreateBackupDirectory(target.parent_path());
        CopyBackupFile(source, target);
        LogPrintf("%s: Copied %s to %s", __func__, label, target.string());
        return true;
    }
    catch (const fs::filesystem_error& e)
    {
        LogPrintf("%s: Error copying %s to %s - %s", __func__, label, target.string(), e.what());
        return false;
    }
}
} // anonymous namespace

bool GRC::BackupConfigFile(const std::string& strDest)
{
    // Check to see if there is a parent_path in strDest to support custom locations by ui - bug fix
    return BackupPlainFile(GetConfigFile(), strDest, "gridcoinresearch.conf");
}

bool GRC::BackupSettingsFile(const std::string& strDest)
{
    // The settings file path is resolved via ArgsManager so that the -settings
    // override is honored. If settings are disabled (-nosettings), or the file
    // has not been created yet (no rw settings have ever been written), there
    // is nothing to back up; treat that as success so the surrounding backup
    // job does not report a spurious failure.
    fs::path source;
    if (!gArgs.GetSettingsPath(&source, /* temp= */ false)) {
        LogPrintf("%s: Settings file disabled via -nosettings, skipping.", __func__);
        return true;
    }
    if (!fs::exists(source)) {
        LogPrintf("%s: Settings file %s does not exist yet, skipping.", __func__, source.string());
        return true;
    }
    return BackupPlainFile(source, strDest, "gridcoinsettings.json");
}

bool GRC::BackupWallet(const CWallet& wallet, const std::string& strDest, BackupTarget target)
{
    if (!wallet.fFileBacked)
        return false;

    LOCK(bitdb.cs_db);
    if (!bitdb.mapFileUseCount.count(wallet.strWalletFile) || bitdb.mapFileUseCount[wallet.strWalletFile] == 0)
    {
        // Flush log data to the dat file
        bitdb.CloseDb(wallet.strWalletFile);
        bitdb.CheckpointLSN(wallet.strWalletFile);
        LogPrintf("Issuing lsn_reset for backup file portability.");
        bitdb.lsn_reset(wallet.strWalletFile);
        bitdb.mapFileUseCount.erase(wallet.strWalletFile);

        // Copy wallet.dat
        fs::path WalletSource = GetDataDir() / wallet.strWalletFile;
        fs::path WalletTarget = strDest;
        try
        {
            CreateBackupDirectory(WalletTarget.parent_path(), target);
            if (fs::is_directory(WalletTarget))
                WalletTarget /= wallet.strWalletFile;
            CopyBackupFile(WalletSource, WalletTarget, target);
            LogPrintf("BackupWallet: Copied wallet.dat to %s", WalletTarget.string());
        }
        catch(const fs::filesystem_error &e) {
            LogPrintf("BackupWallet: Error copying wallet.dat to %s - %s", WalletTarget.string(), e.what());
            return false;
        }

        return true;
    }

    return false;
}

namespace {
//! What the name of a backup says (see AutomaticBackupName).
struct BackupName
{
    int64_t m_time;    //!< In seconds since the epoch.
    bool m_has_suffix; //!< Whether a suffix follows the time.
};

//! Reads \p name as the name GetBackupFilename(\p file_type) gives, or gave in an older
//! release: the file type, YYYY-MM-DDTHH-MM-SS, then a Z, then a suffix that begins with '-',
//! the last two each optional. Returns nullopt when \p name is not such a name.
std::optional<BackupName> AutomaticBackupName(const std::string& name, const std::string& file_type)
{
    const std::string prefix = file_type + "-";
    // YYYY-MM-DDTHH-MM-SS, with 'd' for a digit.
    static const std::string shape{"dddd-dd-ddTdd-dd-dd"};

    // The name goes into the encryptwallet result and the GUI's list. Whoever can write the
    // backup directory could put a terminal escape or a line break into it, and the core never
    // writes a control character into a backup's name.
    for (const char c : name) {
        const unsigned char byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte == 0x7f) return std::nullopt;
    }

    if (name.compare(0, prefix.size(), prefix) != 0) return std::nullopt;
    if (name.size() < prefix.size() + shape.size()) return std::nullopt;

    std::string stamp = name.substr(prefix.size(), shape.size());
    for (size_t i = 0; i < shape.size(); ++i) {
        const bool digit = stamp[i] >= '0' && stamp[i] <= '9';
        if (shape[i] == 'd' ? !digit : stamp[i] != shape[i]) return std::nullopt;
    }

    size_t rest = prefix.size() + shape.size();
    if (rest < name.size() && name[rest] == 'Z') ++rest;
    if (rest < name.size() && name[rest] != '-') return std::nullopt;

    // ParseISO8601DateTime reads the time with colons, and returns 0 for one it cannot read,
    // such as a month 13.
    stamp[13] = ':';
    stamp[16] = ':';
    const int64_t time = ParseISO8601DateTime(stamp + "Z");
    if (time <= 0) return std::nullopt;

    return BackupName{time, rest < name.size()};
}
} // anonymous namespace

bool GRC::MaintainBackups(fs::path wallet_backup_path, std::vector<std::string> backup_file_type,
                   unsigned int retention_by_num, unsigned int retention_by_days, std::vector<std::string>& files_removed)
{
    // Backup file retention maintainer. Adapted from the scraper/main log archiver core.
    // This is count three for this type code:
    // TODO: Probably a good idea to encapsulate it into its own function that can be
    //used by backups and both loggers.

    bool maintain_backup_retention = gArgs.GetBoolArg("-maintainbackupretention", false);

    // Nothing to do if maintain_backup_retention is not set, which is the default to be
    // safe (i.e. retain backups indefinitely is the default behavior).
    if (!maintain_backup_retention) return true;

    // Zeroes for both incoming retention arguments mean that the config file settings should be used.
      if (!retention_by_num && !retention_by_days)
    {
        // If neither argument is set, default to 365 for each. (A very conservative setting.)
        // If only one is set, default to zero for the other, which means unset here. Nonsensical
        // negative values become zero, which is dealt with below, and a value above 32 bits
        // becomes the largest that fits.
        const bool any_set = gArgs.IsArgSet("-walletbackupretainnumfiles") ||
            gArgs.IsArgSet("-walletbackupretainnumdays");
        const auto configured_limit = [any_set](const std::string& arg) {
            const int64_t largest = std::numeric_limits<unsigned int>::max();
            return static_cast<unsigned int>(std::clamp<int64_t>(gArgs.GetArg(arg, any_set ? 0 : 365), 0, largest));
        };

        retention_by_num = configured_limit("-walletbackupretainnumfiles");
        retention_by_days = configured_limit("-walletbackupretainnumdays");
     }

     // This is a conditional clamp that checks for nonsensical values to protect people.
     // If -maintainbackupretention is set, but the other two are not, they both will default to
     // 365, which will pass this check. What this does is detect a scenario where both are
     // set to something less than 7, which is probably not a good idea. One of them can be set
     // to less than seven, or even not set (which is the same as zero), as long as the other
     // set to 7 or more. If both are set to less than seven, then they both will be clamped
     // to 7. Remember the retention will follow whichever results in more files being
     // retained, so the "and" condition is sufficient here.
     if (retention_by_num < 7 && retention_by_days < 7)
     {
         LogPrintf("ERROR: MaintainBackups: Nonsensical values specified for backup retention. "
                   "Clamping both number of files and number of days to 7. Retention will follow "
                   "whichever results in the most retention to be safe.");

         retention_by_num = 7;
         retention_by_days = 7;
     }

    LogPrintf ("INFO: MaintainBackups: number of files to retain %i, number of days to retain %i. "
               "The retention will follow whichever results in the greater number of files "
               "retained.", retention_by_num, retention_by_days);

    const int64_t retention_cutoff_time = GetTimeSeconds() - int64_t{retention_by_days} * 86400;

    // The wallet, the config file and the settings file in use are never pruned, also when they
    // are in the backup directory and have a backup's name.
    std::vector<fs::path> files_in_use{GetDataDir() / gArgs.GetArg("-wallet", "wallet.dat"), GetConfigFile()};
    fs::path settings_file;
    if (gArgs.GetSettingsPath(&settings_file)) files_in_use.push_back(settings_file);

    // Prune each file type on its own: keep the newest backups, by the time in the name, and
    // delete those beyond the retention rules.
    try {
        for (const auto& file_type : backup_file_type)
        {
            std::vector<std::pair<int64_t, fs::path>> backups;

            for (const fs::directory_entry& dir_entry : fs::directory_iterator(wallet_backup_path))
            {
                // symlink_status() does not follow a link, so a link is never a regular file here.
                boost::system::error_code ec;
                if (!fs::is_regular_file(dir_entry.symlink_status(ec))) continue;

                // Only a name that the core gives a backup makes a file one. Any other file,
                // such as a copy made by hand, is the user's.
                const std::optional<BackupName> backup =
                    AutomaticBackupName(dir_entry.path().filename().string(), file_type);
                if (!backup || backup->m_has_suffix) continue;

                const bool in_use = std::any_of(files_in_use.begin(), files_in_use.end(), [&](const fs::path& file) {
                    return fs::equivalent(dir_entry.path(), file, ec);
                });
                if (in_use) continue;

                backups.emplace_back(backup->m_time, dir_entry.path());
            }

            std::sort(backups.begin(), backups.end(), std::greater<>());

            for (size_t i = retention_by_num; i < backups.size(); ++i)
            {
                const auto& [time, path] = backups[i];

                // A backup beyond the number to keep is still kept while it is new enough. If
                // retention_by_days is zero, only the number of files decides.
                if (retention_by_days > 0 && time >= retention_cutoff_time) continue;

                fs::remove(path);

                files_removed.push_back(path.filename().string());

                LogPrintf("INFO: MaintainBackups: Removed old backup file %s.", path.filename().string());
            }
        }
    }
    catch (const fs::filesystem_error &e)
    {
        LogPrintf("ERROR: MaintainBackups: Error managing backup file retention: %s", e.what());

        return false;
    }

    return true;
}

std::vector<fs::path> GRC::ListAutomaticWalletBackupsBefore(const fs::path& backup_dir, int64_t encrypted_at)
{
    std::vector<fs::path> found;

    // A backup directory that was never made holds no backups. The directory itself may be a
    // symbolic link (moved to another disk), which is followed, as the startup checks follow it.
    boost::system::error_code ec;
    const fs::file_status dir_status = fs::status(backup_dir, ec);
    if (dir_status.type() == fs::file_not_found) return found;

    if (ec) {
        LogPrintf("WARNING: %s: could not list the wallet backups in %s: %s", __func__, backup_dir.string(),
                  ec.message());
        return found;
    }

    try {
        for (const fs::directory_entry& entry : fs::directory_iterator(backup_dir)) {
            // symlink_status() does not follow a link, so a link is never a regular file here,
            // and neither is an entry whose status cannot be read.
            boost::system::error_code entry_ec;
            if (!fs::is_regular_file(entry.symlink_status(entry_ec))) continue;

            const std::optional<BackupName> backup =
                AutomaticBackupName(entry.path().filename().string(), "wallet.dat");
            if (backup && backup->m_time < encrypted_at) found.push_back(entry.path());
        }
    } catch (const fs::filesystem_error& e) {
        // What was listed before the error is kept.
        LogPrintf("WARNING: %s: could not list the wallet backups in %s: %s", __func__, backup_dir.string(), e.what());
    }

    std::sort(found.begin(), found.end());

    return found;
}

std::string GRC::PreEncryptionBackupWarning(const fs::path& backup_dir, const std::vector<fs::path>& found)
{
    std::string warning;

    if (found.empty()) {
        warning = strprintf("No automatic backup from before the encryption was found in %s. Any backup made by "
                            "hand before encryption holds the wallet's unencrypted keys: anyone who has one can "
                            "spend the coins without the passphrase.",
                            backup_dir.string());
    } else {
        std::string names;
        for (const fs::path& backup : found) {
            if (!names.empty()) names += ", ";
            names += backup.filename().string();
        }

        warning = strprintf("These automatic backups in %s were made before the encryption: %s. They, and any "
                            "backup made by hand before encryption, hold the wallet's unencrypted keys: anyone who "
                            "has one can spend the coins without the passphrase.",
                            backup_dir.string(), names);
    }

    warning += " Nothing deletes them for you. First check that the new passphrase works, then make a fresh "
               "backup of the encrypted wallet, then delete the old backups by hand. See "
               "doc/running-unattended.md#purging-pre-encryption-backups.";

    return warning;
}
