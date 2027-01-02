// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/coincontroladapter.h>

#include <key_io.h>
#include <pubkey.h>
#include <qt/optionsmodel.h>
#include <qt/quick/qmlcallrunner.h>
#include <qt/quick/qmlprovider.h>
#include <qt/walletmodel.h>

#include <QCoreApplication>
#include <QJSEngine>

#include <memory>
#include <string>
#include <variant>

//! What the wallet knows about an address. A plain value.
struct CoinControlAdapter::LookupResult {
    std::string label;
    bool has_key{false};
};

CoinControlAdapter::CoinControlAdapter(int marker) : QObject(nullptr), m_marker(marker)
{
}

CoinControlAdapter* CoinControlAdapter::create(QQmlEngine*, QJSEngine*)
{
    QmlProvider* provider = QmlProvider::installed();
    if (!provider) {
        // A programming error that would hand QML a null singleton; qFatal
        // halts in every build.
        qFatal("CoinControlAdapter::create: no QmlProvider is installed");
    }
    QJSEngine::setObjectOwnership(&provider->coinControl(), QJSEngine::CppOwnership);
    return &provider->coinControl();
}

void CoinControlAdapter::attach(WalletModel& wallet, QmlCallRunner& runner)
{
    m_wallet = &wallet;
    m_runner = &runner;
    m_lookup_in_flight = false;
    if (OptionsModel* options = wallet.getOptionsModel()) {
        m_connections.push_back(connect(options, &OptionsModel::coinControlFeaturesChanged, this,
                                        &CoinControlAdapter::setFeaturesEnabled));
        setFeaturesEnabled(options->getCoinControlFeatures());
    }
    if (m_change_enabled) applyChange();
}

void CoinControlAdapter::detach()
{
    for (const QMetaObject::Connection& connection : m_connections) disconnect(connection);
    m_connections.clear();
    ++m_epoch;
    m_wallet = nullptr;
    m_runner = nullptr;
}

bool CoinControlAdapter::toggleFeatures()
{
    if (!attached() || m_locked) return false;
    OptionsModel* options = m_wallet->getOptionsModel();
    if (!options) return false;
    // featuresEnabled follows from the option's signal, as it does for a
    // change made on the settings screen.
    options->toggleCoinControlFeatures();
    return true;
}

void CoinControlAdapter::setFeaturesEnabled(bool enabled)
{
    if (enabled == m_features_enabled) return;
    m_features_enabled = enabled;
    emit featuresEnabledChanged();
    emit activeChanged();
}

bool CoinControlAdapter::reset()
{
    if (!attached() || m_locked) return false;
    m_control.SetNull();
    // The Widgets dialog leaves its box and text as they are, and so shows an
    // address it no longer uses.
    m_change_enabled = false;
    m_change_text.clear();
    applyChange();
    return true;
}

void CoinControlAdapter::setChangeEnabled(bool enabled)
{
    if (!attached() || m_locked || enabled == m_change_enabled) return;
    m_change_enabled = enabled;
    applyChange();
}

void CoinControlAdapter::setChangeText(const QString& text)
{
    if (!attached() || m_locked || text == m_change_text) return;
    m_change_text = text;
    applyChange();
}

bool CoinControlAdapter::active() const
{
    return m_features_enabled && (m_change_enabled || m_control.HasSelected());
}

std::optional<interfaces::WalletCoinControl> CoinControlAdapter::forRequest() const
{
    if (!m_features_enabled) return std::nullopt;
    return m_control;
}

bool CoinControlAdapter::changeAddressMissing() const
{
    return m_features_enabled && (m_change_state == Empty || m_change_state == Invalid);
}

void CoinControlAdapter::selectionSent()
{
    m_control.UnSelectAll();
    emit activeChanged();
}

void CoinControlAdapter::applyChange()
{
    // An answer still on its way is about an earlier address.
    ++m_lookup;
    m_control.dest_change.clear();
    m_change_label.clear();
    if (!m_change_enabled) {
        m_change_state = None;
    } else if (m_change_text.isEmpty()) {
        m_change_state = Empty;
        // The module's own text: the Widgets dialog has no warning for this.
        m_change_label = QCoreApplication::translate("SendCoinsDialog", "WARNING: no change address is entered");
    } else {
        const CTxDestination destination = DecodeDestination(m_change_text.toStdString());
        if (!IsValidDestination(destination)) {
            m_change_state = Invalid;
            m_change_label = QCoreApplication::translate("SendCoinsDialog", "WARNING: Invalid Gridcoin address");
        } else {
            // Set at once: a send uses it without the lookup's answer.
            m_control.dest_change = EncodeDestination(destination);
            m_change_state = Checking;
            if (!m_lookup_in_flight) postLookup();
        }
    }
    emit changeAddressChanged();
    emit activeChanged();
}

void CoinControlAdapter::postLookup()
{
    // The wallet outlives the call, since the lane is drained before the
    // wallet is detached.
    interfaces::Wallet& wallet = m_wallet->wallet();
    const std::string address = m_control.dest_change;
    const uint64_t epoch = m_epoch;
    const quint64 lookup = m_lookup;
    auto result = std::make_shared<LookupResult>();
    m_lookup_in_flight = m_runner->postSerial(
        [&wallet, address, result] {
            // The key before the label. When neither is there, the key again,
            // and the label again if the key is there now. A wallet loses no
            // key, and importprivkey writes the key and the label under one hold
            // of the wallet's lock, which the label's read waits for. So the
            // answer is what the wallet held at one moment, during an import too.
            const CTxDestination destination = DecodeDestination(address);
            const CKeyID* key_id = std::get_if<CKeyID>(&destination);
            const auto has_key = [&wallet, key_id] {
                CPubKey pub_key;
                return key_id && wallet.getPubKey(*key_id, pub_key);
            };
            result->has_key = has_key();
            // An address that is not in the address book leaves the label empty.
            (void)wallet.getAddressLabel(address, result->label);
            if (!result->has_key && result->label.empty() && has_key()) {
                result->has_key = true;
                (void)wallet.getAddressLabel(address, result->label);
            }
        },
        [this, epoch, lookup, result] { deliverLookup(epoch, lookup, *result); });
}

void CoinControlAdapter::deliverLookup(uint64_t epoch, quint64 lookup, const LookupResult& result)
{
    if (epoch != m_epoch) return;
    m_lookup_in_flight = false;
    if (lookup != m_lookup) {
        // The box or its text changed while this lookup ran.
        if (m_change_state == Checking) postLookup();
        return;
    }
    if (!result.label.empty()) {
        m_change_state = Label;
        m_change_label = QString::fromStdString(result.label);
    } else if (result.has_key) {
        m_change_state = NoLabel;
        m_change_label = QCoreApplication::translate("SendCoinsDialog", "(no label)");
    } else {
        m_change_state = Unknown;
        m_change_label = QCoreApplication::translate("SendCoinsDialog", "WARNING: unknown change address");
    }
    emit changeAddressChanged();
}
