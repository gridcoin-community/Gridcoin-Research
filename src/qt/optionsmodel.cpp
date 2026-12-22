#include "optionsmodel.h"

#include <QDebug>
#include <QMetaObject>
#include <QSettings>

#include "bitcoinunits.h"
#include "guiutil.h"
#include "interfaces/node.h"
#include "qt/guilog.h"
#include "util/strencodings.h" // For SplitHostPort (IPv6-aware host:port parsing).

#include "amount.h" // For MIN_STAKE_SPLIT_VALUE_GRC.

#include <algorithm>
#include <optional>
#include <utility>

namespace {
//! Format a satoshi amount as a plain money string (no localization/thousands
//! separators) for the -reservebalance setting, matching what the core's
//! ParseMoney reads. BitcoinUnits::format inserts thin-space separators, so it
//! cannot be used here.
std::string FormatReserveBalanceSetting(qint64 sat)
{
    const bool negative = sat < 0;
    const qint64 abs_sat = negative ? -sat : sat;
    const qint64 coin = BitcoinUnits::factor(BitcoinUnits::BTC);
    const int decimals = BitcoinUnits::decimals(BitcoinUnits::BTC);
    QString s = (negative ? "-" : "") + QString::number(abs_sat / coin) + "."
                + QString::number(abs_sat % coin).rightJustified(decimals, '0');
    return s.toStdString();
}

//! The effective proxy for the core -proxy setting: the GUI keeps its three
//! proxy fields (enable + address) as local editing state in QSettings, and the
//! effective value (the address when enabled, empty when disabled) is mirrored to
//! gridcoinsettings.json through the node. Empty erases -proxy, so a -proxy on the
//! command line or in the config file still applies; netbase cannot clear a live
//! proxy, so disabling is effective on restart (unchanged from the previous
//! behavior).
std::string EffectiveProxy(QSettings& settings)
{
    const bool use_proxy = settings.value(GUIUtil::nodeSettingsKey("fUseProxy"), false).toBool();
    return use_proxy ? settings.value(GUIUtil::nodeSettingsKey("addrProxy"), "127.0.0.1:9050").toString().toStdString()
                     : std::string();
}

//! Put a proxy field back as it was before a push that failed: its previous
//! value, or no value when it had none.
void RestoreProxyField(QSettings& settings, const QString& key, const std::optional<QVariant>& previous)
{
    if (previous) {
        settings.setValue(key, *previous);
    } else {
        settings.remove(key);
    }
}

//! Split a stored "host:port" proxy string into host and port, IPv6-aware
//! (SplitHostPort strips the [] brackets around an IPv6 host and only treats a
//! colon as the port separator when it is unambiguous). Port defaults to 9050.
std::pair<QString, int> SplitProxy(const QString& addr)
{
    int port = 9050;
    std::string host;
    SplitHostPort(addr.toStdString(), port, host);
    return {QString::fromStdString(host), port};
}

//! Format host + port back into the stored proxy string, bracketing an IPv6
//! host (one containing a colon) so it round-trips through SplitProxy and is
//! accepted by the node's proxy validation -- matching the old
//! CService::ToStringIPPort() form.
QString FormatProxy(const QString& host, int port)
{
    const QString h = host.contains(':') ? "[" + host + "]" : host;
    return h + ":" + QString::number(port);
}

//! Whether a value submitted for a core setting is the one the model reports for
//! it. The Options dialog's mapper submits every mapped field, edited or not, and
//! loaded each widget from data(): a checkbox hands back its checked state and a
//! line edit its text, so an untouched field comes back with the same string form
//! as data()'s value. data() reads the two numeric settings through
//! getSettingInt, so their string form is always an integer and compares exactly.
bool SubmittedValueUnchanged(const QVariant& submitted, const QVariant& shown)
{
    return submitted.toString() == shown.toString();
}
} // namespace

OptionsModel::OptionsModel(interfaces::Node& node, interfaces::SideStakeManager& sidestake_manager, QObject *parent) :
    QAbstractListModel(parent),
    m_node(node),
    m_sidestake_manager(sidestake_manager)
{
    Init();
}

void OptionsModel::Init()
{
    QSettings settings;

    // Give the per-node preference members determinate values up front. They are
    // re-read from the per-node QSettings group in readNodeSettings() once the
    // datadir is finalized, but Init() runs from the constructor (before that), so
    // without this any access in the interim would read an uninitialized member.
    // Keep these defaults in sync with readNodeSettings().
    nDisplayUnit = BitcoinUnits::BTC;
    fStartAtStartup = false;
    fStartMin = true;
    fMinimizeToTray = false;
    fDisableTrxNotifications = false;
    fDisablePollNotifications = false;
    bDisplayAddresses = false;
    fMinimizeOnClose = false;
    fConfirmOnClose = false;
    fCoinControlFeatures = false;
    fLimitTxnDisplay = false;
    fMaskValues = false;
    limitTxnDate = QDate();
    pollExpireNotification = 8.0;
    walletStylesheet = "dark";

    // language is a GUI-local (not per-node) preference used by the options dialog;
    // captured here for the model. Every other Qt-only preference is per-node and
    // read later, in readNodeSettings(), once GetDataDir() is known.
    //
    // NOTE: -lang / -datadir are NOT SoftSet here. They must be in gArgs *before*
    // the Qt translator is installed and the Intro datadir dialog runs -- and, in
    // the multiprocess build, before the node connection this model's m_node is
    // sourced from even exists (this model is now constructed *after* that connect).
    // So that pre-Intro SoftSet moved to EarlyReadGuiLangAndDatadir() in
    // GuiMain() in bitcoin.cpp, which runs well ahead of this constructor. This
    // model keeps only the `language` member read for its own use.
    language = settings.value("language", "").toString();

    m_sidestake_model = new SideStakeTableModel(m_sidestake_manager, this);
}

void OptionsModel::readNodeSettings()
{
    // The per-node GUI preferences, read under the datadir-keyed QSettings group
    // (GUIUtil::nodeSettingsKey) so multiple wallet instances on one machine do
    // not overwrite each other. Deferred out of Init() because the datadir is not
    // finalized there; the composition root calls this once it is.
    QSettings settings;
    nDisplayUnit = settings.value(GUIUtil::nodeSettingsKey("nDisplayUnit"), BitcoinUnits::BTC).toInt();
    // fStartAtStartup / fStartMin are deliberately NOT per-node: the OS autostart
    // entry they mirror (GUIUtil::SetStartOnSystemStartup) is keyed only by network
    // ("gridcoin-mainnet.desktop" / "gridcoin-testnet.desktop"), not by datadir, so
    // all same-network nodes share one entry. Per-node QSettings state would let the
    // UI show an autostart status that disagrees with the single OS entry. Use flat
    // keys. They are only as network-scoped as the QSettings store itself: the
    // ApplicationName is "Gridcoin-Qt-testnet" when -testnet is on the command line
    // and "Gridcoin-Qt" otherwise, so regtest reads and writes mainnet's values.
    // That is safe only because SetStartOnSystemStartup does nothing on regtest
    // and the options dialog hides the checkboxes there. Keep this in sync with
    // the setData() cases.
    fStartAtStartup = settings.value("fStartAtStartup", false).toBool();
    fStartMin = settings.value("fStartMin", true).toBool();
    fMinimizeToTray = settings.value(GUIUtil::nodeSettingsKey("fMinimizeToTray"), false).toBool();
    fDisableTrxNotifications = settings.value(GUIUtil::nodeSettingsKey("fDisableTrxNotifications"), false).toBool();
    fDisablePollNotifications = settings.value(GUIUtil::nodeSettingsKey("fDisablePollNotifications"), false).toBool();
    bDisplayAddresses = settings.value(GUIUtil::nodeSettingsKey("bDisplayAddresses"), false).toBool();
    fMinimizeOnClose = settings.value(GUIUtil::nodeSettingsKey("fMinimizeOnClose"), false).toBool();
    fConfirmOnClose = settings.value(GUIUtil::nodeSettingsKey("fConfirmOnClose"), false).toBool();
    fCoinControlFeatures = settings.value(GUIUtil::nodeSettingsKey("fCoinControlFeatures"), false).toBool();
    fLimitTxnDisplay = settings.value(GUIUtil::nodeSettingsKey("fLimitTxnDisplay"), false).toBool();
    fMaskValues = settings.value(GUIUtil::nodeSettingsKey("fMaskValues"), false).toBool();
    limitTxnDate = settings.value(GUIUtil::nodeSettingsKey("limitTxnDate"), QDate()).toDate();
    pollExpireNotification = settings.value(GUIUtil::nodeSettingsKey("pollExpireNotification"), 8.0).toDouble();
    walletStylesheet = settings.value(GUIUtil::nodeSettingsKey("walletStylesheet"), "dark").toString();
}

void OptionsModel::migrateCoreSettings()
{
    // reservebalance / update-check are now core read-write settings
    // (gridcoinsettings.json), reached through interfaces::Node. On the first
    // run after upgrade, move any values the user had in Gridcoin-Qt.conf into
    // the core so they are not silently dropped, then stop touching them from
    // QSettings. This runs from the composition root AFTER the config file and
    // the read-write settings file are loaded and the network is selected --
    // OptionsModel itself is constructed earlier (before those), so it must not
    // write settings from its constructor. Proxy and UPnP move separately, in
    // migrateElevatedCoreSettings(), because changing them needs the wallet
    // passphrase.
    QSettings settings;
    if (settings.value("coreSettingsMigrated", false).toBool()) {
        // An earlier build moved every setting in one batch, proxy and UPnP
        // included, and set only this flag.
        if (!settings.contains("coreElevatedSettingsMigrated")) {
            settings.setValue("coreElevatedSettingsMigrated", true);
        }
        return;
    }

    // Record that proxy and UPnP are still to move. A start that ends before
    // they do leaves this flag false rather than absent, so the next start does
    // not take it for an earlier build's complete move above.
    if (!settings.contains("coreElevatedSettingsMigrated")) {
        settings.setValue("coreElevatedSettingsMigrated", false);
    }

    // Only migrate a setting the user has NOT already set in gridcoinresearch.conf
    // (or on the command line). The old Init() used SoftSet, so a config value
    // always won over the remembered GUI value; skipping already-set settings
    // preserves that precedence instead of force-overriding the config file.
    std::vector<std::pair<std::string, std::string>> migrate;
    if (!m_node.isSettingSet("reservebalance")
            && settings.contains("nReserveBalance") && settings.value("nReserveBalance").toLongLong() > 0) {
        migrate.emplace_back("reservebalance",
                             FormatReserveBalanceSetting(settings.value("nReserveBalance").toLongLong()));
    }
    if (!m_node.isSettingSet("disableupdatecheck") && settings.contains("fDisableUpdateCheck")) {
        migrate.emplace_back("disableupdatecheck", settings.value("fDisableUpdateCheck").toBool() ? "1" : "0");
    }
    // Only mark the migration done once it has actually been persisted. If the
    // node write fails, leave the flag unset so the next launch retries rather
    // than permanently dropping the user's old Gridcoin-Qt.conf values.
    if (migrate.empty() || m_node.changeSettings(migrate).ok) {
        settings.setValue("coreSettingsMigrated", true);
    }
}

void OptionsModel::migrateElevatedCoreSettings(const WithElevation& with_elevation)
{
    QSettings settings;
    if (settings.value("coreElevatedSettingsMigrated", false).toBool()) {
        return;
    }

    // The values the monolith applied for this run (legacyNetworkSettingsForThisRun)
    // were chosen by the rules below before the core started; the node reports
    // them as set now, so they are taken as they are.
    std::vector<std::pair<std::string, std::string>> migrate = m_legacy_network_settings;
    const auto taken = [&](const std::string& name) {
        return std::any_of(migrate.begin(), migrate.end(), [&](const auto& setting) { return setting.first == name; });
    };

    // As in migrateCoreSettings(), a setting already set in the config file or
    // on the command line keeps that value. An old value the node already uses
    // would change nothing, so it is not moved and does not ask for the
    // passphrase; its old keys are removed.
    if (!taken("proxy") && !m_node.isSettingSet("proxy")
            && settings.value("fUseProxy", false).toBool() && settings.contains("addrProxy")) {
        const std::string proxy = settings.value("addrProxy").toString().toStdString();
        if (proxy == m_node.getSettingStr("proxy", "")) {
            settings.remove("fUseProxy");
            settings.remove("addrProxy");
        } else {
            migrate.emplace_back("proxy", proxy);
        }
    }
    if (!taken("upnp") && !m_node.isSettingSet("upnp") && settings.contains("fUseUPnP")) {
        const bool upnp = settings.value("fUseUPnP").toBool();
        // What the Options dialog shows, which is the node's own default here.
        if (upnp == data(index(MapPortUPnP), Qt::EditRole).toBool()) {
            settings.remove("fUseUPnP");
        } else {
            migrate.emplace_back("upnp", upnp ? "1" : "0");
        }
    }

    if (migrate.empty()) {
        settings.setValue("coreElevatedSettingsMigrated", true);
        return;
    }

    bool stored = false;
    const ElevationOutcome outcome = with_elevation([&] { stored = m_node.changeSettings(migrate).ok; });
    const bool elevated = outcome == ElevationOutcome::Given;

    if (outcome == ElevationOutcome::CannotAsk) {
        // Nobody was asked, so nobody chose to drop them: they stay for a start
        // that can ask, or whose wallet needs no passphrase. The monolith applied
        // them for this run; the split build's core runs without them.
        std::string left;
        for (const auto& [name, value] : migrate) {
            if (!left.empty()) left += ", ";
            left += name + "=" + value;
        }
        GUILogPrintf("Left the proxy and UPnP settings kept by an earlier version (%s) for a later start: "
                     "this front end cannot ask for the wallet passphrase%s", left,
                     m_legacy_network_settings.empty() ? "; the core does not use them until then" : "");
        return;
    }

    if (!elevated && !m_legacy_network_settings.empty()) {
        // The monolith applied them for this run. Discarding them would make
        // every later start connect without the proxy, so they are kept, and
        // the next start applies them again and asks again.
        std::string kept;
        for (const auto& [name, value] : migrate) {
            if (!kept.empty()) kept += ", ";
            kept += name + "=" + value;
        }
        GUILogPrintf("Kept the proxy and UPnP settings an earlier version set (%s) for this session only: "
                     "the wallet passphrase was not given; it is asked for again at the next start", kept);
        return;
    }

    if (!elevated) {
        // Asked and refused: without the passphrase the core cannot take them,
        // and keeping them here would show the proxy as set in the Options
        // dialog while the node uses none. Discarded once, and logged so the
        // values can be set again.
        std::string discarded;
        for (const auto& [name, value] : migrate) {
            if (!discarded.empty()) discarded += ", ";
            discarded += name + "=" + value;
        }
        GUILogPrintf("Discarded the proxy and UPnP settings kept by an earlier version (%s): "
                     "the wallet passphrase was not given", discarded);

        settings.remove("fUseProxy");
        settings.remove("addrProxy");
        settings.remove("fUseUPnP");
        settings.setValue("coreElevatedSettingsMigrated", true);
        return;
    }

    // Only mark the migration done once the node has stored the values. A write
    // that failed leaves the flag false, and the next start tries again.
    if (stored) {
        settings.setValue("coreElevatedSettingsMigrated", true);
    }
}

std::vector<std::pair<std::string, std::string>> OptionsModel::legacyNetworkSettingsForThisRun()
{
    m_legacy_network_settings.clear();
    QSettings settings;
    if (settings.value("coreElevatedSettingsMigrated", false).toBool()) return {};

    // The values migrateElevatedCoreSettings() would move: an old value the node
    // already uses changes nothing, there as here.
    if (!m_node.isSettingSet("proxy")
            && settings.value("fUseProxy", false).toBool() && settings.contains("addrProxy")) {
        const std::string proxy = settings.value("addrProxy").toString().toStdString();
        if (proxy != m_node.getSettingStr("proxy", "")) m_legacy_network_settings.emplace_back("proxy", proxy);
    }
    if (!m_node.isSettingSet("upnp") && settings.contains("fUseUPnP")) {
        const bool upnp = settings.value("fUseUPnP").toBool();
        if (upnp != data(index(MapPortUPnP), Qt::EditRole).toBool()) {
            m_legacy_network_settings.emplace_back("upnp", upnp ? "1" : "0");
        }
    }
    return m_legacy_network_settings;
}

bool OptionsModel::needsSettingsElevation(const QMap<OptionID, QVariant>& submitted) const
{
    // A field changes when setData() would write it: see the guard in each case
    // below.
    const auto changed = [&](OptionID id) {
        const auto it = submitted.constFind(id);
        return it != submitted.constEnd()
            && !SubmittedValueUnchanged(it.value(), data(index(id), Qt::EditRole));
    };

    if (changed(MapPortUPnP) || changed(EnableSideStaking)) {
        return true;
    }

    // The proxy fields are GUI state in QSettings, compared and rebuilt as
    // setData() does. Turning the proxy on or off changes the node's proxy. The
    // address counts only while the proxy is on: with it off, setData() sends
    // the same empty proxy whatever the address. That erase needs the
    // passphrase only when the node has a proxy of its own, which the dialog
    // does not show, and changeCoreSettings() then asks after the refusal.
    QSettings settings;
    const bool use_proxy = settings.value(GUIUtil::nodeSettingsKey("fUseProxy"), false).toBool();
    const auto submitted_use = submitted.constFind(ProxyUse);
    const bool new_use_proxy = submitted_use != submitted.constEnd() ? submitted_use.value().toBool() : use_proxy;

    if (new_use_proxy != use_proxy) {
        return true;
    }

    if (!new_use_proxy) {
        return false;
    }

    const QString stored = settings.value(GUIUtil::nodeSettingsKey("addrProxy"), "127.0.0.1:9050").toString();
    auto [host, port] = SplitProxy(stored);

    if (const auto it = submitted.constFind(ProxyIP); it != submitted.constEnd()) {
        host = it.value().toString();
    }
    if (const auto it = submitted.constFind(ProxyPort); it != submitted.constEnd()) {
        port = it.value().toInt();
    }

    return FormatProxy(host, port) != stored;
}

void OptionsModel::setSettingsElevationRequest(SettingsElevationRequest request)
{
    m_settings_elevation_request = std::move(request);

    // A capability still held was begun through the request being replaced.
    m_settings_elevation.reset();
}

bool OptionsModel::elevateSettingsAfterRefusal()
{
    return askForSettingsElevation();
}

bool OptionsModel::elevateSettingsBeforeChange()
{
    // The answer given earlier in this pass stands: a second submit within it
    // neither asks again nor goes ahead after a cancel.
    if (m_settings_elevation_asked) {
        return m_settings_elevation != nullptr;
    }

    return askForSettingsElevation();
}

bool OptionsModel::askForSettingsElevation()
{
    if (!m_settings_elevation_request || m_settings_elevation_asked) {
        return false;
    }

    // The Options dialog submits every field in one pass, and the proxy fields
    // each write the proxy setting. Asking once for the pass, and holding what
    // the user gave until control returns to the event loop, lets the rest of
    // the submit through on that one answer, or refuses it on that one refusal.
    // An ask made before the submit is that one ask as well, so a refusal
    // during the submit does not ask again.
    m_settings_elevation_asked = true;
    m_settings_elevation = m_settings_elevation_request();

    QMetaObject::invokeMethod(this, [this] {
        m_settings_elevation.reset();
        m_settings_elevation_asked = false;
    }, Qt::QueuedConnection);

    return m_settings_elevation != nullptr;
}

bool OptionsModel::changeCoreSettings(const std::vector<std::pair<std::string, std::string>>& settings)
{
    const interfaces::SettingChangeResult result = m_node.changeSettings(settings);

    if (result.ok || !result.elevation_required || !elevateSettingsAfterRefusal()) {
        return result.ok;
    }

    // Refused for want of the wallet passphrase, which the user has now given:
    // send the same change once more, under the capability it began.
    return m_node.changeSettings(settings).ok;
}

int OptionsModel::rowCount(const QModelIndex & parent) const
{
    return OptionIDRowCount;
}

QVariant OptionsModel::data(const QModelIndex & index, int role) const
{
    if(role == Qt::EditRole)
    {
        QSettings settings;
        switch(index.row())
        {
        case StartAtStartup:
            return QVariant(fStartAtStartup);
        case StartMin:
            return QVariant(fStartMin);
        case MinimizeToTray:
            return QVariant(fMinimizeToTray);
        case ConfirmOnClose:
            return QVariant(fConfirmOnClose);
        case DisableTrxNotifications:
            return QVariant(fDisableTrxNotifications);
        case DisablePollNotifications:
            return QVariant(fDisablePollNotifications);
        case MapPortUPnP:
#ifdef USE_UPNP
            // Ask for the same default the node applies -- init.cpp uses
            // GetBoolArg("-upnp", USE_UPNP) -- so the checkbox reports what the
            // daemon will actually do. A hardcoded true showed the box ticked in
            // any build configured without -DDEFAULT_UPNP=ON, i.e. the CMake
            // default, while the node had UPnP off.
            return QVariant(m_node.getSettingBool("upnp", USE_UPNP));
#else
            // UPnP was not compiled in, so there is no port mapping to report.
            return QVariant(false);
#endif
        case MinimizeOnClose:
            return QVariant(fMinimizeOnClose);
        case ProxyUse:
            // GUI editing state: whether the user enabled the proxy. The effective
            // proxy address is mirrored to the core -proxy setting on change.
            return settings.value(GUIUtil::nodeSettingsKey("fUseProxy"), false);
        case ProxyIP:
            return QVariant(SplitProxy(settings.value(GUIUtil::nodeSettingsKey("addrProxy"), "127.0.0.1:9050").toString()).first);
        case ProxyPort:
            return QVariant(SplitProxy(settings.value(GUIUtil::nodeSettingsKey("addrProxy"), "127.0.0.1:9050").toString()).second);
        case ReserveBalance: {
            qint64 sat = 0;
            BitcoinUnits::parse(BitcoinUnits::BTC,
                                QString::fromStdString(m_node.getSettingStr("reservebalance", "")), &sat);
            return QVariant(sat);
        }
        case DisplayUnit:
            return QVariant(nDisplayUnit);
		case DisplayAddresses:
            return QVariant(bDisplayAddresses);
        case Language:
            return settings.value("language", "");
        case WalletStylesheet:
            return settings.value(GUIUtil::nodeSettingsKey("walletStylesheet"), "dark");
        case CoinControlFeatures:
            return QVariant(fCoinControlFeatures);
        case LimitTxnDisplay:
            return QVariant(fLimitTxnDisplay);
        case MaskValues:
            return QVariant(fMaskValues);
        case LimitTxnDate:
            return QVariant(limitTxnDate);
        case PollExpireNotification:
            return QVariant(pollExpireNotification);
        case DisableUpdateCheck:
            return QVariant(m_node.getSettingBool("disableupdatecheck", false));
        case DataDir:
            return settings.value("dataDir", GUIUtil::boostPathToQString(GetDataDir()));
        case EnableStaking:
            // These come from the core and are read-write settings, read through
            // the node so the GUI never touches gArgs directly.
            return QVariant(m_node.getSettingBool("staking", true));
        case EnableStakeSplit:
            return QVariant(m_node.getSettingBool("enablestakesplit", false));
        case EnableSideStaking:
            return QVariant(m_node.getSettingBool("enablesidestaking", false));
        case StakingEfficiency:
            return QVariant((double) m_node.getSettingInt("stakingefficiency", 90));
        case MinStakeSplitValue:
            return QVariant((qint64) m_node.getSettingInt("minstakesplitvalue", MIN_STAKE_SPLIT_VALUE_GRC));
        case ContractChangeToInput:
            return QVariant(m_node.getSettingBool("contractchangetoinputaddress", false));
        default:
            return QVariant();
        }
    }
    return QVariant();
}

bool OptionsModel::setData(const QModelIndex & index, const QVariant & value, int role)
{
    bool successful = true; /* set to false on parse error */
    if(role == Qt::EditRole)
    {
        QSettings settings;
        switch(index.row())
        {
        case StartAtStartup:
            if (fStartAtStartup != value.toBool())
            {
                fStartAtStartup = value.toBool();
                // Flat key, not per-node: the OS autostart entry is per-network,
                // not per-datadir. See readNodeSettings().
                settings.setValue("fStartAtStartup", fStartAtStartup);
                successful = GUIUtil::SetStartOnSystemStartup(fStartAtStartup, fStartMin);
            }
            break;
        case StartMin:
            if (fStartMin != value.toBool())
            {
                fStartMin = value.toBool();
                // Flat key, not per-node: see readNodeSettings().
                settings.setValue("fStartMin", fStartMin);
                successful = GUIUtil::SetStartOnSystemStartup(fStartAtStartup, fStartMin);
            }
            break;
        case MinimizeToTray:
            fMinimizeToTray = value.toBool();
            settings.setValue(GUIUtil::nodeSettingsKey("fMinimizeToTray"), fMinimizeToTray);
            break;
        case ConfirmOnClose:
            fConfirmOnClose = value.toBool();
            settings.setValue(GUIUtil::nodeSettingsKey("fConfirmOnClose"), fConfirmOnClose);
            break;
        case DisableTrxNotifications:
            fDisableTrxNotifications = value.toBool();
            settings.setValue(GUIUtil::nodeSettingsKey("fDisableTrxNotifications"), fDisableTrxNotifications);
            break;
        case DisablePollNotifications:
            fDisablePollNotifications = value.toBool();
            settings.setValue(GUIUtil::nodeSettingsKey("fDisablePollNotifications"), fDisablePollNotifications);
            break;
        case MapPortUPnP:
            // Core settings are written only when the submitted value differs from
            // what data() reports. The dialog's mapper submits every field on OK,
            // Apply and the side-staking toggle, edited or not, and a stored value
            // outranks the config file, so writing an untouched field would pin the
            // effective value (config file, command line or an init soft-set) into
            // gridcoinsettings.json. ReserveBalance guards the same way. The same
            // guard precedes each core setting's write below.
            if (SubmittedValueUnchanged(value, data(index, Qt::EditRole))) break;
            // Core setting: the node applies it (SetUseUPnP + MapPort start/stop
            // the port-map thread) via the immediate-effect hook.
            successful = changeCoreSettings({{"upnp", value.toBool() ? "1" : "0"}});
            break;
        case MinimizeOnClose:
            fMinimizeOnClose = value.toBool();
            settings.setValue(GUIUtil::nodeSettingsKey("fMinimizeOnClose"), fMinimizeOnClose);
            break;
        // The proxy fields are GUI state in QSettings, mirrored to the core -proxy
        // setting only when one of them changes. An untouched submit neither
        // rewrites them nor pushes, so it no longer erases or overwrites a
        // node-side proxy the dialog does not show. The exception is a stored
        // addrProxy not in host:port form, which never equals the rebuilt
        // address: the first untouched submit rewrites it once and pushes.
        // Compare as bool and string: a value read back from the settings file
        // is text.
        //
        // A push that fails restores the field it changed, or removes it if it had
        // no value, so QSettings never holds a proxy field the node did not accept,
        // and an identical resubmit pushes again. A failed enable is undone even
        // when a later field in the same submit makes the address valid. The host
        // is then stored with the proxy disabled, and re-ticking the box applies it.
        case ProxyUse: {
            const QString key = GUIUtil::nodeSettingsKey("fUseProxy");
            if (value.toBool() == settings.value(key, false).toBool()) break;
            const std::optional<QVariant> previous =
                settings.contains(key) ? std::optional<QVariant>(settings.value(key)) : std::nullopt;
            settings.setValue(key, value.toBool());
            successful = changeCoreSettings({{"proxy", EffectiveProxy(settings)}});
            if (!successful) RestoreProxyField(settings, key, previous);
        }
        break;
        case ProxyIP: {
            // Replace the host part of the stored address; port is kept. IPv6-aware
            // via SplitProxy/FormatProxy (brackets round-trip correctly).
            const QString key = GUIUtil::nodeSettingsKey("addrProxy");
            const QString stored = settings.value(key, "127.0.0.1:9050").toString();
            const QString updated = FormatProxy(value.toString(), SplitProxy(stored).second);
            if (updated == stored) break;
            const std::optional<QVariant> previous =
                settings.contains(key) ? std::optional<QVariant>(settings.value(key)) : std::nullopt;
            settings.setValue(key, updated);
            successful = changeCoreSettings({{"proxy", EffectiveProxy(settings)}});
            if (!successful) RestoreProxyField(settings, key, previous);
        }
        break;
        case ProxyPort: {
            // Replace the port part of the stored address; host is kept.
            const QString key = GUIUtil::nodeSettingsKey("addrProxy");
            const QString stored = settings.value(key, "127.0.0.1:9050").toString();
            const QString updated = FormatProxy(SplitProxy(stored).first, value.toInt());
            if (updated == stored) break;
            const std::optional<QVariant> previous =
                settings.contains(key) ? std::optional<QVariant>(settings.value(key)) : std::nullopt;
            settings.setValue(key, updated);
            successful = changeCoreSettings({{"proxy", EffectiveProxy(settings)}});
            if (!successful) RestoreProxyField(settings, key, previous);
        }
        break;
        case ReserveBalance: {
            // Clamp negatives: a reserve is never negative, and core ParseMoney
            // would reject a "-..." string, leaving the value stale.
            const qint64 sat = value.toLongLong() > 0 ? value.toLongLong() : 0;
            // The Options dialog's mapper submits every mapped field on OK, edited
            // or not. Writing an unchanged reserve would pin it into
            // gridcoinsettings.json, which outranks the config file, so a
            // -reservebalance added there later would be ignored. Only a change
            // is stored.
            if (sat == getReserveBalance()) {
                successful = true;
                break;
            }
            // Store as a plain money string, zero included. An empty value would
            // erase the setting instead, and a -reservebalance in the config file
            // would then apply again rather than the zero chosen here.
            successful = changeCoreSettings({{"reservebalance", FormatReserveBalanceSetting(sat)}});
            if (successful) {
                emit reserveBalanceChanged(sat);
            }
        }
        break;
        case DisplayUnit:
            nDisplayUnit = value.toInt();
            settings.setValue(GUIUtil::nodeSettingsKey("nDisplayUnit"), nDisplayUnit);
            emit displayUnitChanged(nDisplayUnit);
            break;
		case DisplayAddresses:
             bDisplayAddresses = value.toBool();
             settings.setValue(GUIUtil::nodeSettingsKey("bDisplayAddresses"), bDisplayAddresses);
             break;
        case Language:
            settings.setValue("language", value);
            break;
        case WalletStylesheet:
            walletStylesheet = value.toString();
            settings.setValue(GUIUtil::nodeSettingsKey("walletStylesheet"), walletStylesheet);
            emit walletStylesheetChanged(walletStylesheet);
            break;
        case CoinControlFeatures: {
            fCoinControlFeatures = value.toBool();
            settings.setValue(GUIUtil::nodeSettingsKey("fCoinControlFeatures"), fCoinControlFeatures);
            emit coinControlFeaturesChanged(fCoinControlFeatures);
            }
            break;
        case LimitTxnDisplay:
            // The Options dialog commits every mapped field on OK, so setData() runs
            // for this option on every commit; guarding on an actual change stops a
            // full transaction-model reload from being re-triggered when the setting
            // did not move (slow with a far-back limit date and many transactions).
            if (fLimitTxnDisplay != value.toBool())
            {
                fLimitTxnDisplay = value.toBool();
                settings.setValue(GUIUtil::nodeSettingsKey("fLimitTxnDisplay"), fLimitTxnDisplay);
                emit LimitTxnDisplayChanged(fLimitTxnDisplay);
            }
            break;
        case MaskValues:
            fMaskValues = value.toBool();
            settings.setValue(GUIUtil::nodeSettingsKey("fMaskValues"), fMaskValues);
            emit MaskValuesChanged(fMaskValues);
            break;
        case LimitTxnDate:
            // A changed limit date only affects the displayed set while limiting is
            // active, so persist it and drive a reload (via LimitTxnDisplayChanged,
            // whose slot re-reads the date just stored) only then. Previously this
            // case emitted nothing, so a date edit did not take effect until some
            // unrelated reload.
            if (limitTxnDate != value.toDate())
            {
                limitTxnDate = value.toDate();
                settings.setValue(GUIUtil::nodeSettingsKey("limitTxnDate"), limitTxnDate);
                if (fLimitTxnDisplay)
                {
                    emit LimitTxnDisplayChanged(fLimitTxnDisplay);
                }
            }
            break;
        case PollExpireNotification:
            pollExpireNotification = value.toDouble();
            settings.setValue(GUIUtil::nodeSettingsKey("pollExpireNotification"), pollExpireNotification);
            break;
        case DisableUpdateCheck:
            // Core read-write setting (the core scheduler and the GUI both read
            // it); route through the node so it persists to gridcoinsettings.json.
            if (SubmittedValueUnchanged(value, data(index, Qt::EditRole))) break;
            successful = changeCoreSettings({{"disableupdatecheck", value.toBool() ? "1" : "0"}});
            break;
        case DataDir:
            // There is no SetArgument here, because the core data directory cannot
            // be changed while the wallet is running.
            dataDir = value.toString();
            settings.setValue("dataDir", dataDir);
            break;
        // The following are core read-write settings stored in
        // gridcoinsettings.json; a stored value overrides the read-only config
        // file. The node validates, persists, and force-sets them (the miner
        // re-reads them live on each stake). Each is written only when it
        // changed; see MapPortUPnP.
        case EnableStaking:
            if (SubmittedValueUnchanged(value, data(index, Qt::EditRole))) break;
            successful = changeCoreSettings({{"staking", value.toBool() ? "1" : "0"}});
            break;
        case EnableStakeSplit:
            if (SubmittedValueUnchanged(value, data(index, Qt::EditRole))) break;
            successful = changeCoreSettings({{"enablestakesplit", value.toBool() ? "1" : "0"}});
            break;
        case EnableSideStaking:
            if (SubmittedValueUnchanged(value, data(index, Qt::EditRole))) break;
            successful = changeCoreSettings({{"enablesidestaking", value.toBool() ? "1" : "0"}});
            break;
        case StakingEfficiency:
            if (SubmittedValueUnchanged(value, data(index, Qt::EditRole))) break;
            successful = changeCoreSettings({{"stakingefficiency", value.toString().toStdString()}});
            break;
        case MinStakeSplitValue:
            if (SubmittedValueUnchanged(value, data(index, Qt::EditRole))) break;
            successful = changeCoreSettings({{"minstakesplitvalue", value.toString().toStdString()}});
            break;
        case ContractChangeToInput:
            if (SubmittedValueUnchanged(value, data(index, Qt::EditRole))) break;
            successful = changeCoreSettings({{"contractchangetoinputaddress", value.toBool() ? "1" : "0"}});
            break;
        default:
            break;
        }
    }
    emit dataChanged(index, index);

    return successful;
}

qint64 OptionsModel::getReserveBalance()
{
    qint64 sat = 0;
    BitcoinUnits::parse(BitcoinUnits::BTC,
                        QString::fromStdString(m_node.getSettingStr("reservebalance", "")), &sat);
    return sat;
}

bool OptionsModel::isTestNet()
{
    return m_node.isTestNet();
}

bool OptionsModel::isMainNet()
{
    return m_node.isMainNet();
}

bool OptionsModel::getCoinControlFeatures()
{
    return fCoinControlFeatures;
}

void OptionsModel::toggleCoinControlFeatures()
{
    setData(QAbstractItemModel::createIndex(CoinControlFeatures, 0), !fCoinControlFeatures, Qt::EditRole);
}

bool OptionsModel::getLimitTxnDisplay()
{
    return fLimitTxnDisplay;
}

bool OptionsModel::getSuppressNetworkGraph()
{
    return gArgs.GetArg("-suppressnetworkgraph", "false") == "true";
}

bool OptionsModel::getShowOrphans()
{
    // Routed through the node settings surface (equivalent to the former
    // gArgs.GetBoolArg("-showorphans", false)) so the transaction models can
    // read it without a direct util/system.h include.
    return m_node.getSettingBool("showorphans", false);
}

bool OptionsModel::getMaskValues()
{
    return fMaskValues;
}

QDate OptionsModel::getLimitTxnDate()
{
    return limitTxnDate;
}

int64_t OptionsModel::getLimitTxnDateTime()
{
#if QT_VERSION < QT_VERSION_CHECK(5, 14, 0)
    QDateTime limitTxnDateTime(limitTxnDate);
#else
    QDateTime limitTxnDateTime = limitTxnDate.startOfDay();
#endif

    return limitTxnDateTime.toMSecsSinceEpoch() / 1000;
}

double OptionsModel::getPollExpireNotification()
{
    return pollExpireNotification;
}

bool OptionsModel::getStartAtStartup()
{
    return fStartAtStartup;
}

bool OptionsModel::getStartMin()
{
    return fStartMin;
}

bool OptionsModel::getMinimizeToTray()
{
    return fMinimizeToTray;
}

bool OptionsModel::getConfirmOnClose()
{
    return fConfirmOnClose;
}

bool OptionsModel::getDisableTrxNotifications()
{
    return fDisableTrxNotifications;
}

bool OptionsModel::getDisablePollNotifications()
{
    return fDisablePollNotifications;
}

bool OptionsModel::getMinimizeOnClose()
{
    return fMinimizeOnClose;
}

int OptionsModel::getDisplayUnit()
{
    return nDisplayUnit;
}

bool OptionsModel::getDisplayAddresses()
{
    return bDisplayAddresses;
}

QString OptionsModel::getCurrentStyle()
{
    // Native stylesheet removed for now:
    if (walletStylesheet == "native") {
        return "dark";
    }

    return walletStylesheet;
}

void OptionsModel::setCurrentStyle(QString theme)
{
    setData(QAbstractItemModel::createIndex(WalletStylesheet, 0), theme, Qt::EditRole);
}

void OptionsModel::setMaskValues(bool privacy_mode)
{
    setData(QAbstractItemModel::createIndex(MaskValues, 0), privacy_mode, Qt::EditRole);
}

QString OptionsModel::getDataDir()
{
    return dataDir;
}

SideStakeTableModel* OptionsModel::getSideStakeTableModel()
{
    return m_sidestake_model;
}
