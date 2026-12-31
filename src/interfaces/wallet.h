// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_INTERFACES_WALLET_H
#define GRIDCOIN_INTERFACES_WALLET_H

#include "interfaces/marshal.h"

#include "interfaces/file_transfer.h" // For FileSource.
#include "interfaces/handler.h"
#include "node/ui_interface.h" // For ChangeType.
#include "primitives/transaction.h" // For COutPoint.
#include "support/allocators/secure.h" // For SecureString.
#include "uint256.h"
#include "wallet/autounlock_setup.h" // For AutoUnlockSetupResult and AutoUnlockStoreStatus.
#include "wallet/capability.h" // For CapabilityKind and PassphraseAttemptCancel.

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

class CKeyID;
class CPubKey;
class CWallet;

namespace interfaces {

class ConnectionScope;

//! Snapshot of the four GUI-displayed balances, filled atomically under one
//! lock acquisition (see Wallet::tryGetBalances).
struct WalletBalances
{
    int64_t balance{0};
    int64_t stake{0};
    int64_t unconfirmed_balance{0};
    int64_t immature_balance{0};
};

//! Snapshot of the wallet's lock/encryption state, so a consumer that needs more
//! than one facet -- the encryption-status enum is crypted && locked -- reads
//! them together in one call instead of several round trips (see
//! Wallet::getLockState).
struct WalletLockState
{
    bool crypted{false};                   //!< IsCrypted(): the wallet has a passphrase.
    bool locked{false};                    //!< IsLocked(): the keys are not in memory.
    bool unlocked_for_staking_only{false}; //!< Unlocked but restricted to staking.
    //! DEPRECATED and UNUSED: a duplicate of unlocked_for_staking_only. Kept
    //! only because dropping it would hole the struct's ordinals (@3); retire
    //! it with getUnlockStakingOnlyFlag in a dedicated renumbering change.
    bool staking_only_flag{false};
};

//! Value snapshot of one unspent wallet output for the coin-control views.
//! Carries no pointers into the wallet: everything the GUI renders —
//! including the maturity flag, which needs cs_main — is computed node-side.
struct WalletOutput
{
    COutPoint outpoint;
    int64_t amount{0};
    //! Encoded destination of the output's scriptPubKey; empty when a
    //! destination cannot be extracted.
    std::string address;
    int depth{0};
    int64_t time{0};
    //! Coinstake still maturing: shown disabled in the views. Deliberately
    //! matches the old GUI-side check, which tested IsCoinStake() only.
    bool immature{false};
};

//! Value snapshot of one address-book entry for the GUI address table. The
//! destination is carried as an already-encoded string so the GUI needs no
//! core key_io/ismine headers.
struct WalletAddress
{
    //! Encoded destination.
    std::string address;
    //! Address-book label (name); empty when the entry has no label.
    std::string label;
    //! Owned by this wallet (IsMine != ISMINE_NO): receiving vs sending.
    bool is_mine{false};
};

//! The GUI's coin-selection value: the outpoints coin selection is pinned to,
//! plus the change-destination override. This IS the selection container the
//! coin-control dialogs build and mutate directly (replacing the core
//! CCoinControl, which stays node-side); it crosses the boundary by value, and
//! Wallet::sendCoins / computeCoinControlSummary reconstruct a node CCoinControl
//! from it. Selection is keyed by outpoint so IsSelected() stays O(log n)
//! regardless of how many rows the view realizes.
struct WalletCoinControl
{
    //! Encoded destination for change; empty lets the wallet pick.
    std::string dest_change;
    bool allow_watch_only{false};
    //! Outpoints coin selection is pinned to (a set: dedups and gives O(log n)
    //! membership tests during the per-row tree rebuild).
    std::set<COutPoint> selected;

    void SetNull()
    {
        dest_change.clear();
        allow_watch_only = false;
        selected.clear();
    }

    bool HasSelected() const { return !selected.empty(); }

    bool IsSelected(const COutPoint& output) const { return selected.count(output) > 0; }

    bool IsSelected(const uint256& hash, unsigned int n) const
    {
        return IsSelected(COutPoint(hash, n));
    }

    void Select(const COutPoint& output) { selected.insert(output); }

    void UnSelect(const COutPoint& output) { selected.erase(output); }

    void UnSelectAll() { selected.clear(); }
};

//! Everything the coin-control dialogs need to render their fee/quantity
//! labels, computed node-side in one call (Wallet::computeCoinControlSummary)
//! to keep the boundary coarse. All the fee arithmetic (byte sizing via pubkey
//! compression, nTransactionFee/GetMinFee, sub-CENT change absorption) runs
//! where the wallet data lives, so the GUI does no fee math and holds no
//! policy/consensus headers. Each dialog renders only the fields it shows.
struct CoinControlSummary
{
    //! Selected inputs that still exist (vanished/conflicted coins are skipped,
    //! matching the pre-migration getOutputs() filtering).
    int quantity{0};
    int64_t amount{0};      //!< sum of the selected inputs
    int64_t fee{0};         //!< the pay fee (nPayFee)
    int64_t after_fee{0};   //!< amount - fee, floored at 0
    unsigned int bytes{0};  //!< estimated transaction size
    int64_t change{0};      //!< change returned to the wallet (may be negative)
    bool low_output{false}; //!< a recipient amount is below CENT
    //! Mirrors the pre-migration fDust flag, which was declared but never set
    //! true; retained so the label expression is byte-for-byte preserved.
    bool dust{false};
};

//! One send-coins recipient (the Qt-free mirror of SendCoinsRecipient).
struct WalletSendRecipient
{
    std::string address;
    std::string label;
    int64_t amount{0};
    //! Optional user message, embedded as a GRC::TxMessage contract.
    std::string message;
    bool subtract_fee_from_amount{false};
};

//! Result of Wallet::signMessage. The GUI pre-validates the address and key
//! type; this covers the wallet/crypto half (the private key never crosses the
//! boundary -- the signing happens node-side).
enum class MessageSignStatus
{
    OK,
    KeyNotAvailable, //!< No private key for the address in this wallet.
    SigningFailed,   //!< SignCompact failed.
    Refused,         //!< The wallet cannot use its keys: locked, or unlocked for staking only
                     //!< with no SignMessage capability for this request.
};

//! Result of Wallet::verifyMessage (pure crypto, but kept behind the interface
//! so the GUI needs no core message-magic/recover headers).
enum class MessageVerifyStatus
{
    OK,
    RecoverFailed,   //!< The signature did not recover a public key.
    AddressMismatch, //!< Recovered key does not match the given address.
};

//! Result statuses for Wallet::sendCoins. GUI-detectable conditions
//! (duplicate recipient, user abort) are pre-checked by the GUI and never
//! reach the interface; addresses and amounts are nevertheless re-validated
//! node-side (InvalidAddress/InvalidAmount), because the node must not rely
//! on the client for checks whose failure would fund an empty —
//! anyone-can-spend — output script or sign-overflow the totals.
enum class SendCoinsStatus
{
    OK,
    InvalidAddress,
    InvalidAmount,
    AmountExceedsBalance,
    AmountWithFeeExceedsBalance,
    FeeExceedsSubtractedAmount,
    TransactionCreationFailed,
    TransactionCommitFailed,
    //! The required fee exceeds both the configured transaction fee and the
    //! caller's accepted_fee, and confirmation is needed before committing.
    //! Nothing was committed; `fee` carries the amount to confirm. Re-invoke
    //! with accepted_fee >= fee to proceed. This replaces the eliminated
    //! ThreadSafeAskFee modal, which used to block inside
    //! LOCK2(cs_main, cs_wallet) (doc/multiprocess_design.md section 4.5).
    FeeConfirmationRequired,
    //! The wallet will not build the spend with the authorisation it has: it is
    //! unlocked for staking only, or it is locked. Distinct from
    //! TransactionCreationFailed because the user can act on it: enter the
    //! passphrase and retry. Nothing was committed.
    //!
    //! APPENDED, not inserted. This enum crosses IPC as its integer value
    //! (src/ipc/capnp/wallet.capnp), so adding a member anywhere but the end
    //! renumbers the ones after it and a mixed-version pair would read the
    //! wrong status. New members go here.
    WalletUnlockedForStakingOnly,
};

//! Result of Wallet::sendCoins.
struct SendCoinsResult
{
    SendCoinsStatus status{SendCoinsStatus::TransactionCreationFailed};
    //! The fee at issue when status is AmountWithFeeExceedsBalance,
    //! FeeExceedsSubtractedAmount, or FeeConfirmationRequired. For
    //! FeeExceedsSubtractedAmount it includes any message burn, since that
    //! comes out of the same recipients.
    int64_t fee{0};
    //! Committed transaction hash (hex) when status is OK.
    std::string txid_hex{};
};

//! Wallet interface for the GUI: wallet queries plus notification
//! registration. The same boundary rules as interfaces::Node apply (see
//! src/interfaces/README.md); notification callbacks are bridged from
//! CWallet's own signals, which fire on core threads and, depending on the
//! signal, may or may not hold core locks at emission time (e.g.
//! NotifyTransactionChanged fires with cs_main held, and with cs_wallet as
//! well for CT_NEW and CT_UPDATED but not necessarily for CT_DELETED, while
//! NotifyAddressBookChanged deliberately does not hold cs_wallet). Callbacks must not
//! assume either way: enqueue and return, and never take core locks or
//! re-enter interface methods that do.
//!
//! The method set covers only what the migrated consumers need (Phase 1c-i
//! starts with WalletModel's balance/encryption surface); it grows with each
//! migration. The wallet stays in-node in every build configuration, so this
//! interface never carries key material.
class Wallet
{
public:
    virtual ~Wallet() = default;

    //! Spendable balance.
    virtual int64_t getBalance() = 0;

    //! Balance currently staking (in coinstakes awaiting maturity).
    virtual int64_t getStake() = 0;

    //! Unconfirmed balance.
    virtual int64_t getUnconfirmedBalance() = 0;

    //! Immature (newly generated) balance.
    virtual int64_t getImmatureBalance() = 0;

    //! The fee rate per kB a send pays: the configured rate (nTransactionFee),
    //! or the minimum fee per kB when that is higher.
    virtual CAmount getTransactionFeeRate() = 0;

    //! Fill all four balances in one shot, or return false without blocking
    //! when the core is busy (cs_main/cs_wallet unavailable). The balance
    //! scans are expensive on large wallets, so refresh-path callers must be
    //! able to bow out instead of stalling the GUI thread; use the
    //! unconditional single getters only where an initial value is required.
    virtual bool tryGetBalances(WalletBalances& balances) = 0;

    //! Number of transactions in the wallet.
    virtual int getNumTransactions() = 0;

    //! The wallet's lock/encryption state as one snapshot. Preferred over separate
    //! reads whenever more than one facet is needed together (the encryption-status
    //! enum is crypted && locked): the facets are read back-to-back in one call
    //! (a narrower window than separate reads) and the split build makes one round
    //! trip. It intentionally does not lock -- see the impl for why.
    virtual WalletLockState getLockState() = 0;

    //! Whether an unlocked wallet is restricted to staking only.
    //!
    //! No production callers. requestUnlock was the last one, and it justified
    //! this accessor by re-reading the flag across its own relock/unlock
    //! mutations -- it makes none now, because it elevates in place and reads
    //! the whole state from getEncryptionStatus(). getLockState() carries the
    //! same field for anyone who needs it.
    //!
    //! Left in place rather than deleted because removing it would leave an
    //! ordinal hole at @8, and this project renumbers rather than holes; see the
    //! note on getUnlockStakingOnlyFlag below, which is in the same position.
    //! Do not add callers.
    virtual bool isUnlockedForStakingOnly() = 0;

    //! DEPRECATED and UNUSED. An exact alias of isUnlockedForStakingOnly.
    //!
    //! It used to report a sticky preference that outlived the unlock, which is
    //! what let the unlock dialog pre-tick its box while the wallet was locked.
    //! There is no such preference any more: the restriction belongs to the
    //! unlock and a lock clears it, so this is false whenever the wallet is
    //! locked. It now has NO production callers: WalletModel::EncryptionStatus
    //! carries the scope, so the status icon paints from the value it was
    //! handed and the unlock dialog no longer seeds a preference.
    //!
    //! Left in place rather than deleted because removing it would leave an
    //! ordinal hole at @9, and this project renumbers rather than holes. That
    //! renumber touches every later ordinal and deserves its own change with
    //! its own review, not a ride-along in this one. Do not add callers.
    virtual bool getUnlockStakingOnlyFlag() = 0;

    //! Encrypt the wallet with the given passphrase.
    virtual bool encryptWallet(const SecureString& passphrase) = 0;

    //! After encryptWallet() has encrypted the wallet through this object: the paths of the
    //! core's automatic wallet backups made before the encryption, which still hold the
    //! unencrypted keys, in name order (GRC::ListAutomaticWalletBackupsBefore). Empty before
    //! then. Nothing is deleted.
    virtual std::vector<std::string> getPreEncryptionBackups() = 0;

    //! Lock the wallet. This also clears the staking-only restriction, which
    //! belongs to the unlock rather than outliving it.
    virtual bool lockWallet() = 0;

    //! Narrow the current unlock to staking only, without a passphrase.
    //!
    //! Narrowing only: it removes permission and never adds it, so it is safe
    //! to expose. False when there was nothing to narrow, which covers both a
    //! locked wallet and an unencrypted one -- do not read false as "it was
    //! locked".
    //!
    //! No production callers. It was the other half of elevateWallet(), which
    //! is retired. Left in place because removing it would leave an ordinal
    //! hole at @35.
    virtual bool restrictToStakingOnly() = 0;

    //! Always false, and logged. elevateWallet is retired: a client begins a
    //! capability for each operation with beginElevation() and ends it with
    //! endElevation(). Kept because wallet.capnp cannot drop a released
    //! ordinal (@36).
    virtual bool elevateWallet(const SecureString& passphrase) = 0;

    //! Begin a capability for one operation of \p kind, given the passphrase.
    //!
    //! The capability is held for this connection: the wallet methods that use
    //! keys for an operation of that kind (sendCoins for Send, signMessage for
    //! SignMessage, the PSGT and contract methods for theirs, the console for
    //! RpcRequest) run under it until endElevation() or its deadline. A locked
    //! wallet is unlocked for staking only until the capability ends. A second begin replaces the first.
    //!
    //! False on a wrong passphrase (after the failed-passphrase delay, so it can
    //! block for up to 30 s -- never call it on the GUI thread), on a kind
    //! outside CapabilityKind, or when the wallet cannot be unlocked for it. An
    //! unencrypted wallet accepts any passphrase.
    //!
    //! Served on an IPC connection (bindConnectionScope), it is also false when
    //! the connection had closed before the capability reached the slot: the
    //! capability is ended, and the slot, which may hold the next GUI's
    //! capability by then, is left as it is. A connection that closes after the
    //! capability reached the slot gets true, and the connection's teardown hook
    //! ends the capability.
    //!
    //! The passphrase first waits its turn behind other passphrase attempts,
    //! which are served in the order they ask. In the monolithic build a
    //! PassphraseAttemptCancel on the calling thread gives the attempt up while
    //! it waits, and this returns false; across IPC the attempt waits in the
    //! node, where the cancel cannot reach it, and only the node's shutdown or
    //! the closing of the client's connection (bindConnectionScope) ends the
    //! wait. An attempt given up so is not checked and not counted.
    virtual bool beginElevation(const SecureString& passphrase, CapabilityKind kind) = 0;

    //! End the capability beginElevation() began, if one is held. Idempotent.
    //! An operation already running under it finishes. Once the IPC connection
    //! the wallet is served on has closed it does nothing: the slot may hold the
    //! next GUI's capability, and the connection's teardown ended this one's.
    virtual void endElevation() = 0;

    //! Unlock the wallet; on success the staking-only preference is set to
    //! staking_only (a full unlock clears a stale staking-only restriction).
    //!
    //! The passphrase waits its turn behind other passphrase attempts, and a
    //! wrong one is followed by the failed-passphrase delay (up to 30 s), so
    //! this can block -- never call it on the GUI thread. The wait can be
    //! given up as beginElevation()'s can.
    virtual bool unlockWallet(const SecureString& passphrase, bool staking_only) = 0;

    //! Change the wallet passphrase. The wallet keeps the unlock the user made,
    //! whether or not the change succeeds: a wallet unlocked for staking only
    //! is still unlocked for staking only, with the same relock deadline, a
    //! full unlock stays full, and a locked wallet stays locked throughout. On
    //! success every capability begun with the old passphrase ends, and so does
    //! an unlock a capability made on a locked wallet: that wallet is locked
    //! again at once.
    //!
    //! The old passphrase waits its turn and a wrong one is delayed (up to
    //! 30 s) as an unlock's is, and the new key is derived several times to
    //! set its iteration count, so this can block -- never call it on the GUI
    //! thread. The wait for its turn can be given up as beginElevation()'s can.
    virtual bool changeWalletPassphrase(const SecureString& old_passphrase,
                                        const SecureString& new_passphrase) = 0;

    //! Store the wallet passphrase for staking-only autounlock, once it has been
    //! checked (SetAutoUnlockSecret()). The passphrase is taken here, not from the
    //! capability this connection holds: the store needs the passphrase itself.
    //! The wallet's unlock is left as it was. OkUnverified when the file was
    //! written but could not be read back to check it; the core checks it when it
    //! next starts.
    //!
    //! The passphrase waits its turn and a wrong one is delayed (up to 30 s), and
    //! the store does file I/O and encryption, so this can block -- never call it
    //! on the GUI thread. The wait for its turn can be given up as
    //! beginElevation()'s can.
    virtual AutoUnlockSetupResult setAutoUnlockSecret(const SecureString& passphrase) = 0;

    //! Remove the stored autounlock passphrase, once the wallet passphrase has
    //! been checked, and lock the wallet (ClearAutoUnlockSecret()). Blocks as
    //! setAutoUnlockSecret() does.
    virtual AutoUnlockSetupResult clearAutoUnlockSecret(const SecureString& passphrase) = 0;

    //! What the core's autounlock store reports: whether this platform has one,
    //! whether a passphrase is stored, the scope it is stored in, where, and why
    //! what is stored would not be used. Not supported on a platform without a
    //! store. Reads the store's file once, without decrypting it.
    virtual AutoUnlockStoreStatus getAutoUnlockStatus() = 0;

    //! Look up the public key for a key id. Public keys only — the wallet
    //! stays in-node in every build configuration, so this interface never
    //! carries private key material.
    virtual bool getPubKey(const CKeyID& address, CPubKey& pub_key_out) = 0;

    //! Fetch a fresh public key from the key pool, labeling its address in
    //! the address book when label is non-empty. Input (label) precedes the
    //! output (pub_key_out) so the IPC proxy maps request/response fields to
    //! these arguments in order.
    virtual bool getKeyFromPool(const std::string& label, CPubKey& pub_key_out) = 0;

    //! Value snapshots of the given outpoints; unknown or conflicted
    //! (negative-depth) outpoints are skipped.
    virtual std::vector<WalletOutput> getOutputs(const std::vector<COutPoint>& outpoints) = 0;


    //! Compute the coin-control fee/quantity summary for the given selection
    //! and recipient amounts in one call. All fee math runs node-side (see
    //! CoinControlSummary); recipient_amounts is the full list the GUI shows
    //! (including any zero entries, which the byte estimate counts) and
    //! subtract_fee_from_amount mirrors the send dialog's option. Selected
    //! outpoints that no longer exist are skipped, so the fee reflects live
    //! wallet state.
    virtual CoinControlSummary computeCoinControlSummary(
        const WalletCoinControl& selection,
        const std::vector<int64_t>& recipient_amounts,
        bool subtract_fee_from_amount) = 0;

    //! The consensus/policy cap on inputs per consolidation transaction. Behind
    //! the interface so the consolidate wizard needs no policy header.
    virtual unsigned int getMaxConsolidationInputs() = 0;

    //! Create, fee-converge, and commit a transaction to the given
    //! recipients. Stateless one-shot: when the required fee needs user
    //! confirmation (it exceeds both the configured transaction fee and
    //! accepted_fee), returns FeeConfirmationRequired without committing —
    //! the reserved change key is released and no locks stay held while the
    //! GUI prompts. The caller re-invokes with accepted_fee set to the
    //! returned fee; the transaction is recreated from current wallet state,
    //! and a fee that meanwhile grew past accepted_fee simply returns
    //! FeeConfirmationRequired again, so no fee the user has not accepted is
    //! ever committed.
    //!
    //! Runs under the client's Send capability (beginElevation()), which one
    //! flow holds across these calls. Without it, a wallet that is unlocked for
    //! staking only, or locked when the transaction is built, reports
    //! WalletUnlockedForStakingOnly; nothing was committed in either case.
    virtual SendCoinsResult sendCoins(const std::vector<WalletSendRecipient>& recipients,
                                      const std::optional<WalletCoinControl>& coin_control,
                                      int64_t accepted_fee) = 0;

    //! Always false, and logged: the core no longer writes to a path the client
    //! names. A client backs up through beginBackup() and the transfer channel.
    //! Kept because wallet.capnp cannot drop a released ordinal (@20).
    virtual bool backupWallet(const std::string& dest) = 0;

    //! Always false, and logged, as backupWallet(). Kept for its released
    //! ordinal (@21).
    virtual bool backupConfigFile(const std::string& dest) = 0;

    //! Snapshot the requested items (a mask of BackupItem) into the core's
    //! transfer directory and return a source that streams them, one entry per
    //! requested item in the order wallet, configuration file, settings file.
    //!
    //! Runs under the client's Backup capability (beginElevation()) when the
    //! wallet is encrypted and not fully unlocked; an unencrypted or fully
    //! unlocked wallet needs none. A capability authorises one operation, so
    //! the Backup capability this call ran under is ended when it returns,
    //! whether the snapshots were made or not, and the returned source holds
    //! none. Only that capability: one begun into the slot while the call ran
    //! stays there. A refusal before that point (a live transfer, no capability)
    //! leaves the slot as it was, and so does a call that ran under none: a
    //! capability of another kind is left for its own operation.
    //!
    //! Null, with \p error_out set, while another transfer of this wallet
    //! interface is live, without the capability, when the wallet is requested
    //! and is not file-backed, when the transfer directory lacks room, or when a
    //! snapshot fails. Nothing is left in the transfer directory then. A
    //! configuration or settings file that does not exist (or -nosettings) gives
    //! an entry with no file and the note "no configuration file" or "no
    //! settings file". So does a configuration file requested in a deployment
    //! where it belongs to another account (wallet::ConfigBackupPermitted), with
    //! the reason as its note: nothing of it is copied or sent, and the other
    //! items are backed up.
    //!
    //! The source deletes each snapshot once it has streamed it, and every one
    //! left when it is cancelled or destroyed, or when the IPC connection it was
    //! served on closes. Another transfer can begin once it is destroyed.
    virtual std::unique_ptr<FileSource> beginBackup(uint8_t items, std::string& error_out) = 0;

    //! Run a console command that writes a file (a Download row of
    //! ConsoleFileCommands(): dumpwallet, dumpcontracts) and return a source
    //! that streams what it writes, for the client to save under the path it
    //! chose. \p args are the command's console arguments without that path;
    //! the core puts a value of its own at the row's path_index, so no path
    //! the client names reaches the core.
    //!
    //! dumpwallet runs under the client's FileTransfer capability
    //! (beginElevation()) when the wallet is encrypted and not fully unlocked;
    //! an unencrypted or fully unlocked wallet needs none, and a capability of
    //! another kind the client holds is then left for its own operation.
    //! dumpcontracts exports public chain data and needs no capability on any
    //! wallet (the row's needs_passphrase is false): it neither uses nor ends
    //! one the client holds. dumpwallet's source
    //! holds the capability, when there is one, while it streams, generates
    //! the dump under it, and ends it at the dump's end, on cancel, when
    //! destroyed (taking it out of the slot), or when the connection closes
    //! (the slot is then left as it is). So the client keeps the capability
    //! (its UnlockContext) until
    //! the download has finished: ending it ends the stream. dumpcontracts
    //! runs here, into the core's transfer directory; the source streams that
    //! file, with the command's reply as the entry's note, and deletes it as a
    //! backup's source does.
    //!
    //! Null, with \p error_out set: "not a file command" for a method that is
    //! not a Download row; too few arguments before the file, or more in all
    //! than the command's RPC takes (the row's max_args); another
    //! transfer of this wallet interface is live; "Enter the wallet
    //! passphrase to transfer files." when dumpwallet's wallet may not use its
    //! keys without the capability; or the command failed. Another transfer can
    //! begin once the source is destroyed.
    virtual std::unique_ptr<FileSource> beginConsoleDownload(const std::string& method,
                                                             const std::vector<std::string>& args,
                                                             std::string& error_out) = 0;

    //! Begin a console command that reads a file (an Upload row of
    //! ConsoleFileCommands(): importwallet, parseaccrualsnapshotfile) and
    //! return a sink for the file's \p size bytes. \p args are as for
    //! beginConsoleDownload(), and so is the capability it runs under.
    //! importwallet's upload is held in memory, never on the core's disk, and
    //! imported at finish() under the capability, when there is one, which
    //! the sink holds until then and ends when it is done, cancelled or
    //! destroyed (taking it out of the slot), or when the connection closes
    //! (the slot is then left as it is).
    //! parseaccrualsnapshotfile's upload is written to a core temporary file,
    //! which the command reads at finish() and which is then deleted; this
    //! call ends the capability before it returns.
    //!
    //! Null, with \p error_out set, as beginConsoleDownload() (with "not a
    //! file command" for a method that is not an Upload row), and also when
    //! \p size is above the row's max_upload_bytes ("too large") or the
    //! transfer directory lacks room for a temporary file.
    virtual std::unique_ptr<FileSink> beginConsoleUpload(const std::string& method,
                                                         const std::vector<std::string>& args, uint64_t size,
                                                         std::string& error_out) = 0;

    //! Sign message with the private key for address (the "sign message" tool).
    //! Runs under the client's SignMessage capability (beginElevation()): the
    //! Widgets GUI holds an UnlockContext for it, the QML GUI asks through its
    //! wallet-operation gate. Without one, a wallet that is locked or unlocked
    //! for staking only reports Refused. On OK, signature_out is the base64
    //! signature. The private key never leaves the node.
    virtual MessageSignStatus signMessage(const std::string& address, const std::string& message,
                                          std::string& signature_out) = 0;

    //! Verify that signature (raw bytes) over message was produced by the key
    //! for address (the "verify message" tool). Stateless crypto; behind the
    //! interface only so the GUI needs no core message-magic/recover headers.
    virtual MessageVerifyStatus verifyMessage(const std::string& address, const std::string& message,
                                              const std::vector<unsigned char>& signature) = 0;

    //! Snapshot of the whole address book for the GUI address table. Each entry
    //! carries its encoded destination, label, and ownership flag.
    virtual std::vector<WalletAddress> getAddresses() = 0;

    //! Look up an address-book entry by encoded address. Returns false (and
    //! leaves label_out unchanged) when the address is not in the book or does
    //! not parse; otherwise fills label_out with its label.
    virtual bool getAddressLabel(const std::string& address, std::string& label_out) = 0;

    //! Whether the encoded address is owned by this wallet (IsMine != ISMINE_NO),
    //! regardless of whether it is in the address book.
    virtual bool isMine(const std::string& address) = 0;

    //! Set (create or overwrite) the address book label for the encoded address.
    virtual void setAddressBook(const std::string& address, const std::string& label) = 0;

    //! Remove the encoded address from the address book. Removing an entry that
    //! is not present is treated as success by the wallet DB layer. Returns
    //! false when the address does not parse, or when the underlying wallet
    //! erase fails (e.g. a non-file-backed wallet or a DB write error) -- note a
    //! false return does not necessarily mean the in-memory entry survived.
    virtual bool delAddressBook(const std::string& address) = 0;

    //! Reserve a fresh key from the pool and return its encoded destination; the
    //! key never crosses the boundary. Under the client's Send capability the
    //! pool may be refilled; without one, a wallet unlocked for staking only
    //! draws from the pool as it is. Returns false when no fresh key is
    //! available -- an empty pool that may not be refilled -- and never falls
    //! back on a key the wallet has already handed out. Does not touch the
    //! address book -- the caller labels the address separately.
    virtual bool getNewReceiveAddress(std::string& address_out) = 0;

    //! Reserve a fresh (non-reused) key from the pool, set its address-book
    //! label, and return its encoded destination -- the CPubKey stays node-side.
    //! For the researcher pool page, which previously reserved the key and
    //! encoded the address GUI-side; under its Contract capability the pool may
    //! be refilled. Returns false on key-generation failure.
    //! Distinct name (not an overload of getNewReceiveAddress) because the IPC
    //! proxy generator takes a member-function pointer and cannot disambiguate
    //! overloaded names.
    virtual bool getNewReceiveAddressWithLabel(const std::string& label, std::string& address_out) = 0;

    //! Owned addresses with a positive balance that are not yet in the address
    //! book (encoded), for the "add existing receive address" picker.
    virtual std::vector<std::string> getUnbookedReceiveAddresses() = 0;

    //! Register a handler for encryption/lock status changes.
    using StatusChangedFn = std::function<void()>;
    virtual std::unique_ptr<Handler> handleStatusChanged(StatusChangedFn fn) = 0;

    //! Register a handler for address-book changes.
    using AddressBookChangedFn = std::function<void(const std::string& address,
                                                    const std::string& label,
                                                    bool is_mine,
                                                    const std::string& purpose,
                                                    ChangeType status)>;
    virtual std::unique_ptr<Handler> handleAddressBookChanged(AddressBookChangedFn fn) = 0;

    //! Register a handler for wallet-transaction changes.
    using TransactionChangedFn = std::function<void(const uint256& tx_hash, ChangeType status)>;
    virtual std::unique_ptr<Handler> handleTransactionChanged(TransactionChangedFn fn) = 0;

    //! Bind this wallet to the IPC connection it is served on, so what it starts
    //! for that connection (transfers, capabilities) can register teardown hooks
    //! that end it when the connection goes away. The serving Init calls it once,
    //! before the wallet is handed out. The in-process wallet stores the scope and
    //! registers nothing itself; wherever it begins, reads or ends the IPC
    //! capability it asks the scope whether the connection has closed, and
    //! nothing is called on it when the wallet is destroyed.
    //!
    //! LOCAL ONLY: not served over capnp (no ordinal in wallet.capnp), so no peer
    //! can call it, and the GUI's proxy keeps this default, which does nothing.
    virtual void bindConnectionScope(std::shared_ptr<ConnectionScope> /*scope*/) {}
};

//! Return an in-process Wallet interface implementation wrapping the given
//! wallet, which must outlive the returned object.
std::unique_ptr<Wallet> MakeWallet(CWallet* wallet);

//! Replace what a served wallet's encryptWallet() calls to stop the core once
//! the encryption has succeeded (StartShutdown() by default), so a test never
//! sets the process's real shutdown flag. An empty function restores the default.
void SetEncryptionShutdownFnForTesting(std::function<void()> fn);

//! Ask the core to stop so the wallet database drops the plaintext residue the
//! encryption leaves behind, as the RPC encryptwallet does. Runs as a connection
//! close hook on the IPC event-loop thread and as a scheduler fallback, so it only
//! requests shutdown: it never blocks, takes a lock or makes an IPC call, and
//! requesting shutdown twice is harmless.
void RequestShutdownAfterEncryption();


// Marshalability pins (interfaces/marshal.h): each DTO above must stay a
// copyable value type the node side can fill and ship across the boundary.
INTERFACES_ASSERT_MARSHALABLE(WalletBalances);
INTERFACES_ASSERT_MARSHALABLE(WalletLockState);
INTERFACES_ASSERT_MARSHALABLE(WalletOutput);
INTERFACES_ASSERT_MARSHALABLE(WalletAddress);
INTERFACES_ASSERT_MARSHALABLE(WalletCoinControl);
INTERFACES_ASSERT_MARSHALABLE(CoinControlSummary);
INTERFACES_ASSERT_MARSHALABLE(WalletSendRecipient);
INTERFACES_ASSERT_MARSHALABLE(SendCoinsResult);
INTERFACES_ASSERT_MARSHALABLE(AutoUnlockStoreStatus);
} // namespace interfaces

#endif // GRIDCOIN_INTERFACES_WALLET_H
