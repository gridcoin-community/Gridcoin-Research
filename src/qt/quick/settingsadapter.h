// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_SETTINGSADAPTER_H
#define BITCOIN_QT_QUICK_SETTINGSADAPTER_H

#include <QtQml/qqmlregistration.h>

#include <QObject>
#include <QSet>
#include <QString>
#include <QVariant>
#include <QVariantList>
#include <QtGlobal>

#include <cstdint>
#include <functional>
#include <memory>
#include <type_traits>
#include <vector>

class ClientModel;
class NotificationLifetime;
class OptionsModel;
class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class ShellAdapter;
class SideStakeListModel;
class WalletOpGate;

namespace interfaces {
class Handler;
class Node;
} // namespace interfaces

//! The QML singleton `Settings`: the settings screen's options, staged here
//! and written through OptionsModel::setData. Each property holds a staged
//! value; apply() submits only the touched properties whose staged value
//! differs from the last value read or saved, in OptionsModel::OptionID order,
//! on the GUI thread. The core settings are read on the serial lane (the seed),
//! except UPnP, which is read with the GUI ones from the options model at
//! delivery. It is owned by QmlProvider,
//! which hands QML this instance through create().
//!
//! A change of UPnP, the proxy or side staking, and a sidestake edit the node
//! refuses for want of the wallet passphrase, go through the wallet-operation
//! gate: this adapter owns the one request they share, and `saving` is true
//! while it is open.
class SettingsAdapter : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(Settings)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)

    Q_PROPERTY(bool startAtStartup READ startAtStartup WRITE setStartAtStartup NOTIFY changed)
    Q_PROPERTY(bool startAtStartupMinimized READ startAtStartupMinimized WRITE setStartAtStartupMinimized NOTIFY changed)
    Q_PROPERTY(bool disableUpdateCheck READ disableUpdateCheck WRITE setDisableUpdateCheck NOTIFY changed)
    Q_PROPERTY(QString reserveBalance READ reserveBalance WRITE setReserveBalance NOTIFY changed)
    Q_PROPERTY(bool enableStaking READ enableStaking WRITE setEnableStaking NOTIFY changed)
    Q_PROPERTY(bool enableStakeSplit READ enableStakeSplit WRITE setEnableStakeSplit NOTIFY changed)
    Q_PROPERTY(bool enableSideStaking READ enableSideStaking WRITE setEnableSideStaking NOTIFY changed)
    Q_PROPERTY(bool sideStakingStored READ sideStakingStored NOTIFY changed)
    Q_PROPERTY(bool contractChangeToInput READ contractChangeToInput WRITE setContractChangeToInput NOTIFY changed)
    Q_PROPERTY(QString stakingEfficiency READ stakingEfficiency WRITE setStakingEfficiency NOTIFY changed)
    Q_PROPERTY(QString minStakeSplitValue READ minStakeSplitValue WRITE setMinStakeSplitValue NOTIFY changed)
    Q_PROPERTY(bool mapPortUpnp READ mapPortUpnp WRITE setMapPortUpnp NOTIFY changed)
    Q_PROPERTY(bool proxyUse READ proxyUse WRITE setProxyUse NOTIFY changed)
    Q_PROPERTY(QString proxyIp READ proxyIp WRITE setProxyIp NOTIFY changed)
    Q_PROPERTY(int proxyPort READ proxyPort WRITE setProxyPort NOTIFY changed)
    Q_PROPERTY(bool minimizeToTray READ minimizeToTray WRITE setMinimizeToTray NOTIFY changed)
    Q_PROPERTY(bool minimizeOnClose READ minimizeOnClose WRITE setMinimizeOnClose NOTIFY changed)
    Q_PROPERTY(bool confirmOnClose READ confirmOnClose WRITE setConfirmOnClose NOTIFY changed)
    Q_PROPERTY(bool disableTrxNotifications READ disableTrxNotifications WRITE setDisableTrxNotifications NOTIFY changed)
    Q_PROPERTY(bool disablePollNotifications READ disablePollNotifications WRITE setDisablePollNotifications NOTIFY changed)
    Q_PROPERTY(QString pollExpireNotification READ pollExpireNotification WRITE setPollExpireNotification NOTIFY changed)
    Q_PROPERTY(int displayUnit READ displayUnit WRITE setDisplayUnit NOTIFY changed)
    Q_PROPERTY(QString language READ language WRITE setLanguage NOTIFY changed)
    Q_PROPERTY(QString theme READ theme WRITE setTheme NOTIFY changed)
    Q_PROPERTY(bool displayAddresses READ displayAddresses WRITE setDisplayAddresses NOTIFY changed)
    Q_PROPERTY(bool limitTransactions READ limitTransactions WRITE setLimitTransactions NOTIFY changed)
    Q_PROPERTY(QString limitTransactionsDate READ limitTransactionsDate WRITE setLimitTransactionsDate NOTIFY changed)
    Q_PROPERTY(bool coinControlFeatures READ coinControlFeatures WRITE setCoinControlFeatures NOTIFY changed)

    Q_PROPERTY(bool loaded READ loaded NOTIFY loadedChanged)
    Q_PROPERTY(int seedGeneration READ seedGeneration NOTIFY seedGenerationChanged)
    Q_PROPERTY(bool dirty READ dirty NOTIFY changed)
    Q_PROPERTY(bool saving READ saving NOTIFY savingChanged)
    Q_PROPERTY(bool restartRequired READ restartRequired NOTIFY restartRequiredChanged)
    Q_PROPERTY(QString lastError READ lastError NOTIFY lastErrorChanged)
    Q_PROPERTY(QString appliedTheme READ appliedTheme NOTIFY appliedThemeChanged)
    Q_PROPERTY(bool trayAvailable READ trayAvailable NOTIFY loadedChanged)
    Q_PROPERTY(bool startupOptionsAvailable READ startupOptionsAvailable CONSTANT)
    Q_PROPERTY(bool updateCheckOptionAvailable READ updateCheckOptionAvailable NOTIFY loadedChanged)
    Q_PROPERTY(bool upnpAvailable READ upnpAvailable CONSTANT)
    Q_PROPERTY(bool confirmOnCloseAvailable READ confirmOnCloseAvailable CONSTANT)
    Q_PROPERTY(bool configFileAvailable READ configFileAvailable NOTIFY configFileAvailableChanged)
    Q_PROPERTY(QVariantList languages READ languages CONSTANT)
    Q_PROPERTY(QVariantList displayUnits READ displayUnits CONSTANT)
    Q_PROPERTY(QObject* sideStakes READ sideStakes CONSTANT)

public:
    //! `marker` identifies the provider that owns this instance; `shell`
    //! receives the window options at attach and after each apply(), and gives
    //! the core's configuration file path; `gate` asks for the wallet
    //! passphrase. Both must outlive this instance.
    SettingsAdapter(int marker, ShellAdapter& shell, WalletOpGate& gate);
    ~SettingsAdapter() override;

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static SettingsAdapter* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! Follows `options` and the node behind `client`, pushes the window
    //! options to the shell, reads the stored theme and posts a seed. With a
    //! null `options` the adapter stays unloaded, apply() and openConfigFile()
    //! answer false, and the other invokables do nothing. The models and the
    //! runner must outlive the matching detach().
    void attach(ClientModel& client, OptionsModel* options, QmlCallRunner& runner);
    //! Stops following the models; a seed still in flight delivers nothing, and
    //! an open wallet request is forgotten: the gate drops it in its own
    //! detach(), which comes after this one.
    //! appliedTheme keeps its value. A detach() before attach() does nothing.
    void detach();

    //! Validates the touched properties and submits the changed ones; see the
    //! class comment. False when a property is refused (nothing is submitted
    //! then) or when the options model refuses a row (the rest are still
    //! submitted). A save that may need the wallet passphrase goes through the
    //! gate: true then means only that it has started, `saving` tells when it
    //! has ended, and lastError how. False, with nothing submitted, when the
    //! gate is not free for it, while `saving`, and unattached.
    Q_INVOKABLE bool apply();
    //! Puts every property back to the last value read; submits nothing. A
    //! save or sidestake edit waiting for the wallet-operation gate is given up.
    Q_INVOKABLE void discard();
    //! The settings screen has gone. A save or sidestake edit waiting for the
    //! gate goes on, its passphrase prompt included, and what is still staged
    //! when it has ended is dropped; its refusal stays in lastError for the
    //! next time the screen opens. With nothing waiting, as discard().
    Q_INVOKABLE void leave();
    //! The settings screen has opened: posts a seed, and cancels a leave() that
    //! has not taken effect. A seed posted while another is in flight runs
    //! after it.
    Q_INVOKABLE void reload();
    //! Opens the core's configuration file with the platform's handler, as
    //! GUIUtil::openCoreFile does. False when it was not opened: the core runs
    //! under another account, the file does not exist, or nothing could open
    //! it, each told through Shell's coreMessage; also while the path is not
    //! known, or unattached, with no message.
    Q_INVOKABLE bool openConfigFile();

    int marker() const { return m_marker; }

    bool startAtStartup() const;
    bool startAtStartupMinimized() const;
    bool disableUpdateCheck() const;
    QString reserveBalance() const { return m_reserve_text; }
    bool enableStaking() const;
    bool enableStakeSplit() const;
    bool enableSideStaking() const;
    //! The stored enablesidestaking, from the last seed or a later Save: the
    //! node lists local sidestakes only while it is set, whatever
    //! enableSideStaking stages.
    bool sideStakingStored() const;
    bool contractChangeToInput() const;
    QString stakingEfficiency() const;
    QString minStakeSplitValue() const;
    bool mapPortUpnp() const;
    //! Read as on only when the options model has it on and the core has a
    //! proxy: a proxy an earlier version kept, which the core was never given,
    //! reads as off.
    bool proxyUse() const;
    QString proxyIp() const;
    int proxyPort() const;
    bool minimizeToTray() const;
    bool minimizeOnClose() const;
    bool confirmOnClose() const;
    bool disableTrxNotifications() const;
    bool disablePollNotifications() const;
    QString pollExpireNotification() const;
    int displayUnit() const;
    QString language() const;
    QString theme() const;
    bool displayAddresses() const;
    bool limitTransactions() const;
    //! The first day shown while limitTransactions is on, as "yyyy-MM-dd".
    //! 2000-01-01, as in OptionsDialog, while none was ever stored.
    QString limitTransactionsDate() const;
    bool coinControlFeatures() const;

    void setStartAtStartup(bool value);
    void setStartAtStartupMinimized(bool value);
    void setDisableUpdateCheck(bool value);
    void setReserveBalance(const QString& text);
    void setEnableStaking(bool value);
    void setEnableStakeSplit(bool value);
    void setEnableSideStaking(bool value);
    void setContractChangeToInput(bool value);
    void setStakingEfficiency(const QString& value);
    void setMinStakeSplitValue(const QString& value);
    void setMapPortUpnp(bool value);
    void setProxyUse(bool value);
    void setProxyIp(const QString& value);
    void setProxyPort(int value);
    void setMinimizeToTray(bool value);
    void setMinimizeOnClose(bool value);
    void setConfirmOnClose(bool value);
    void setDisableTrxNotifications(bool value);
    void setDisablePollNotifications(bool value);
    void setPollExpireNotification(const QString& value);
    void setDisplayUnit(int value);
    void setLanguage(const QString& value);
    void setTheme(const QString& value);
    void setDisplayAddresses(bool value);
    void setLimitTransactions(bool value);
    void setLimitTransactionsDate(const QString& value);
    void setCoinControlFeatures(bool value);

    bool loaded() const { return m_loaded; }
    int seedGeneration() const { return m_seed_generation; }
    bool dirty() const;
    //! A save or a sidestake edit waits for the wallet-operation gate, or a
    //! call threw (see guardCall()).
    bool saving() const { return m_request != 0 || m_call_failed; }
    bool restartRequired() const { return m_restart_required; }
    QString lastError() const { return m_last_error; }
    QString appliedTheme() const { return m_applied_theme; }
    bool trayAvailable() const;
    bool startupOptionsAvailable() const { return false; }
    bool updateCheckOptionAvailable() const;
    bool upnpAvailable() const;
    bool confirmOnCloseAvailable() const;
    //! The core has told its configuration file path.
    bool configFileAvailable() const;
    QVariantList languages() const;
    QVariantList displayUnits() const;
    QObject* sideStakes() const;
    //! The sidestake list, typed.
    SideStakeListModel& sideStakeList() { return *m_side_stakes; }

    //! Asks the gate to let a settings change through, for apply() and the
    //! sidestake list. True when the request has started: `saving` is then true
    //! until `granted` has run, `refused` runs instead, or the request is given
    //! up, when neither does. Neither runs inside this call. False, with nothing
    //! started, when one is already open or the gate is not free.
    //! `granted` runs under guardCall(), which ends the gate's request before
    //! it reports an exception.
    bool requestWallet(std::function<void()> granted, std::function<void()> refused);
    //! Runs `call`, which calls the node or the wallet on the GUI thread, then
    //! `ended`. False when `call` threw: the exception is then handed to the
    //! runner, which classifies it as a serial call's, and `saving` is true,
    //! so that no change is started, until discard(), leave() with no request
    //! open, or detach(). Only while attached.
    bool guardCall(const std::function<void()>& call, const std::function<void()>& ended = {});
    //! The text for a change that was refused with no reason given.
    static QString notSavedText();
    //! The text for a change the gate was not free for.
    static QString walletBusyText();

signals:
    //! Any staged property, or dirty, changed.
    void changed();
    void loadedChanged();
    void seedGenerationChanged();
    void savingChanged();
    void restartRequiredChanged();
    void lastErrorChanged();
    void appliedThemeChanged();
    void configFileAvailableChanged();

private:
    struct SeedResult;

    //! Stages `value` for the options model row `row`; equal to the staged
    //! value, it does nothing.
    void stage(int row, const QVariant& value);
    QVariant staged(int row) const;
    //! The value apply() submits for `row`, from its staged value.
    QVariant submitted(int row) const;
    //! `row` was staged and differs from its seed: apply() submits it.
    bool changes(int row) const;
    //! The proxy is staged on, the core has none, and the options model already
    //! has it on.
    bool turnsOnKeptProxy() const;
    //! Submits `row`'s staged value; false when it was refused.
    bool submit(int row);
    //! apply()'s first part: puts the fields that are not in use back to their
    //! seed and validates the touched ones. False, with lastError set, when one
    //! is refused. Submits nothing.
    bool checkStaged();
    //! Whether what commitStaged() would submit needs the wallet passphrase
    //! while the wallet is not fully unlocked. Attached only.
    bool needsElevation() const;
    //! apply()'s second part: submits each changed row, clears the staged marks
    //! and posts a seed. False, with lastError set, when a row was refused.
    bool commitStaged();
    //! `row`'s staged value was accepted: it is the stored one from now on, so
    //! that a value set back before the next seed counts as a change.
    void seedAccepted(int row);
    //! Sets the open request's id (0 for none) and whether a call threw,
    //! emitting savingChanged.
    void setRequest(quint64 id, bool call_failed = false);
    //! The open request has ended: clears it, then does what leave() put off.
    void endRequest();
    //! Gives up the open request, if there is one.
    void abandonRequest();
    //! Whether `row`'s staged value differs from its seed, as apply() submits.
    //! For a touched ProxyUse, always while a proxy is kept.
    bool differsFromSeed(int row) const;
    //! The refusal text for `row`'s staged value, or empty when it is valid.
    QString validate(int row) const;
    //! Copies the seed into every staged property, the reserve included.
    void copySeed();
    void postSeed();
    void deliverSeed(uint64_t epoch, const SeedResult& result);
    void onRwSettingsUpdated();
    void pushWindowOptions();
    void setAppliedTheme(const QString& theme);
    void setLastError(const QString& text);
    void setLoaded(bool loaded);
    //! Re-formats the reserve text from the staged satoshis in the staged unit.
    void formatReserve();

    int m_marker;
    ShellAdapter& m_shell;
    WalletOpGate& m_gate;
    //! The open request at the gate, or 0.
    quint64 m_request{0};
    //! A call under guardCall() threw; cleared as told there.
    bool m_call_failed{false};
    //! A request given up while the gate still read the lock state, when it
    //! cannot be cancelled, or 0. It is cancelled once its prompt opens, or
    //! ended with no change when the wallet needs none.
    quint64 m_abandoned{0};
    //! leave() was called while a request was open. Never set without one.
    bool m_discard_when_ended{false};
    std::unique_ptr<SideStakeListModel> m_side_stakes;

    interfaces::Node* m_node{nullptr};
    OptionsModel* m_options{nullptr};
    QmlCallRunner* m_runner{nullptr};
    std::unique_ptr<NotificationLifetime> m_lifetime;
    std::unique_ptr<interfaces::Handler> m_rw_settings_handler;
    //! Moved by every attach() and detach(); a delivery of an earlier epoch
    //! does nothing.
    uint64_t m_epoch{0};

    //! Indexed by OptionsModel::OptionID; the reserve is held apart.
    std::vector<QVariant> m_staged;
    std::vector<QVariant> m_seed;
    QSet<int> m_touched;
    qint64 m_reserve_sat{0};
    qint64 m_seed_reserve_sat{0};
    //! The seed found the options model's proxy on and none in the core: a
    //! proxy an earlier version kept.
    bool m_proxy_kept{false};
    //! False while the reserve text does not parse.
    bool m_reserve_valid{true};
    QString m_reserve_text;

    bool m_seed_in_flight{false};
    bool m_seed_pending{false};
    bool m_loaded{false};
    //! The node is on mainnet, from the last seed.
    bool m_main_net{false};
    int m_seed_generation{0};
    bool m_restart_required{false};
    QString m_last_error;
    QString m_applied_theme;
};

static_assert(!std::is_default_constructible_v<SettingsAdapter>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_SETTINGSADAPTER_H
