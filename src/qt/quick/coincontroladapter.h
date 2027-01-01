// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_COINCONTROLADAPTER_H
#define BITCOIN_QT_QUICK_COINCONTROLADAPTER_H

#include <interfaces/wallet.h> // For WalletCoinControl.

#include <QtQml/qqmlregistration.h>

#include <QMetaObject>
#include <QObject>
#include <QString>
#include <QtGlobal>

#include <cstdint>
#include <optional>
#include <type_traits>
#include <vector>

class QmlCallRunner;
class QQmlEngine;
class QJSEngine;
class WalletModel;

//! The QML singleton `CoinControl`: the send page's coin control section. It is
//! owned by QmlProvider, which hands QML this instance through create().
//!
//! It holds the session's coin control: the ticked coins, the custom change
//! address, and the box and text that address comes from. While the option
//! CoinControlFeatures is on, the section is shown and each send takes a copy
//! of the coin control. Hidden, it is remembered but not used, as in the
//! Widgets send dialog; a send that succeeds unticks the coins all the same.
//!
//! While its box is ticked, the change address takes effect as soon as its text
//! changes. Only what is shown beside it waits for the wallet: its label, or
//! whether the wallet has its key, is read on the serial lane.
class CoinControlAdapter : public QObject
{
    Q_OBJECT
    QML_NAMED_ELEMENT(CoinControl)
    QML_SINGLETON
    Q_PROPERTY(int marker READ marker CONSTANT)
    Q_PROPERTY(bool featuresEnabled READ featuresEnabled NOTIFY featuresEnabledChanged)
    Q_PROPERTY(bool changeEnabled READ changeEnabled WRITE setChangeEnabled NOTIFY changeAddressChanged)
    Q_PROPERTY(QString changeText READ changeText WRITE setChangeText NOTIFY changeAddressChanged)
    Q_PROPERTY(ChangeState changeState READ changeState NOTIFY changeAddressChanged)
    Q_PROPERTY(QString changeLabelText READ changeLabelText NOTIFY changeAddressChanged)
    Q_PROPERTY(bool active READ active NOTIFY activeChanged)

public:
    //! What the change address is: the box is not ticked; ticked without a
    //! text; an address the wallet is being asked about; one with a label; one
    //! without, of this wallet; not an address; an address the wallet has
    //! neither a label nor a key for.
    enum ChangeState { None, Empty, Checking, Label, NoLabel, Invalid, Unknown };
    Q_ENUM(ChangeState)

    //! `marker` identifies the provider that owns this instance.
    explicit CoinControlAdapter(int marker);

    //! The singleton factory: hands QML the installed provider's instance with
    //! C++ ownership. Halts the process when no provider is installed.
    static CoinControlAdapter* create(QQmlEngine* qml_engine, QJSEngine* js_engine);

    //! Follows the wallet model's options. The model and the runner must
    //! outlive the matching detach().
    void attach(WalletModel& wallet, QmlCallRunner& runner);
    //! Disconnects from the options; an address lookup still running delivers
    //! nothing. The coin control is kept.
    void detach();

    //! Shows or hides the section, through the stored option. False, and
    //! nothing changes, while unattached or during a send.
    Q_INVOKABLE bool toggleFeatures();
    //! Drops the ticked coins and the change address, unticks its box and
    //! empties its text. False, and nothing changes, while unattached or during
    //! a send.
    Q_INVOKABLE bool reset();

    int marker() const { return m_marker; }
    bool featuresEnabled() const { return m_features_enabled; }
    //! The box and the text of the custom change address. A write does nothing
    //! while unattached or during a send. The text is kept while the box is not
    //! ticked.
    bool changeEnabled() const { return m_change_enabled; }
    void setChangeEnabled(bool enabled);
    QString changeText() const { return m_change_text; }
    void setChangeText(const QString& text);
    ChangeState changeState() const { return m_change_state; }
    //! The text beside the address, plain: a label, "(no label)" or a warning.
    //! Empty while the box is not ticked or the address is looked up.
    QString changeLabelText() const { return m_change_label; }
    //! Coin control has a part in the next send: the section is shown, and a
    //! coin is ticked or the box is.
    bool active() const;

    //! The session's coin control (C++ only). Its change address is empty
    //! unless the box is ticked and the text is an address.
    interfaces::WalletCoinControl& control() { return m_control; }

    // For SendAdapter.

    //! A copy of the coin control for a send, or nothing while the section is
    //! hidden.
    std::optional<interfaces::WalletCoinControl> forRequest() const;
    //! The section is shown and its box is ticked, but there is no address.
    bool changeAddressMissing() const;
    //! While locked, the section's box, text, Reset and toggle change nothing.
    void setLocked(bool locked) { m_locked = locked; }
    //! A send succeeded: unticks the coins, also if they had no part in it. The
    //! change address is kept.
    void selectionSent();

signals:
    void featuresEnabledChanged();
    void changeAddressChanged();
    void activeChanged();

private:
    struct LookupResult;

    bool attached() const { return m_wallet != nullptr; }
    void setFeaturesEnabled(bool enabled);
    //! Takes the change address from the box and the text, and has it looked up
    //! if there is one.
    void applyChange();
    //! Asks the wallet about the change address. One lookup runs at a time; the
    //! delivery of an outdated one asks again for the address there is then.
    void postLookup();
    void deliverLookup(uint64_t epoch, quint64 lookup, const LookupResult& result);

    int m_marker;
    interfaces::WalletCoinControl m_control;
    WalletModel* m_wallet{nullptr};
    QmlCallRunner* m_runner{nullptr};
    std::vector<QMetaObject::Connection> m_connections;
    bool m_features_enabled{false};
    bool m_locked{false};
    bool m_change_enabled{false};
    QString m_change_text;
    ChangeState m_change_state{None};
    QString m_change_label;
    //! Counts the detaches: a delivery of an earlier attach is dropped.
    uint64_t m_epoch{0};
    //! Counts the changes of the box and its text, and the attaches with the
    //! box ticked: an answer about an earlier state is dropped.
    quint64 m_lookup{0};
    bool m_lookup_in_flight{false};
};

static_assert(!std::is_default_constructible_v<CoinControlAdapter>,
              "Qt 6.4 prefers new T over create() for a default-constructible singleton");

#endif // BITCOIN_QT_QUICK_COINCONTROLADAPTER_H
