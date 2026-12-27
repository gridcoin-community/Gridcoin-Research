// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_QUICK_APPNAP_H
#define BITCOIN_QT_QUICK_APPNAP_H

#include <QObject>

#include <functional>

class ClientStatus;

//! Whether macOS may slow the program down while its windows are hidden (App
//! Nap): not while it stakes, and not until it is in sync.
bool AppNapAllowed(bool staking, bool in_sync);

//! Applies AppNapAllowed() to the client's status, at once and at each change
//! of the staking state or the sync state.
class AppNapControl : public QObject
{
    Q_OBJECT

public:
    //! `allow` is called with false from the constructor, and then with each
    //! new answer. `status` must outlive this object.
    AppNapControl(ClientStatus& status, std::function<void(bool)> allow);

private:
    void update();

    ClientStatus& m_status;
    std::function<void(bool)> m_allow;
    bool m_allowed{false};
};

//! The system's switch: macOS's App Nap; does nothing on other systems. App Nap
//! is allowed again when the function is destroyed.
std::function<void(bool)> MakeAppNapSwitch();

#endif // BITCOIN_QT_QUICK_APPNAP_H
