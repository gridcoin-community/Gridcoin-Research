// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <qt/quick/appnap.h>

#include <qt/quick/clientstatus.h>

#ifdef Q_OS_MACOS
#include <qt/macos_appnap.h>
#endif

#include <memory>
#include <utility>

bool AppNapAllowed(bool staking, bool in_sync)
{
    return !staking && in_sync;
}

AppNapControl::AppNapControl(ClientStatus& status, std::function<void(bool)> allow)
    : QObject(nullptr), m_status(status), m_allow(std::move(allow))
{
    m_allow(false);
    connect(&status, &ClientStatus::stakingChanged, this, &AppNapControl::update);
    connect(&status, &ClientStatus::syncChanged, this, &AppNapControl::update);
    update();
}

void AppNapControl::update()
{
    const bool allowed = AppNapAllowed(m_status.stakingState() == ClientStatus::Staking, m_status.inSync());
    if (allowed == m_allowed) return;
    m_allowed = allowed;
    m_allow(allowed);
}

std::function<void(bool)> MakeAppNapSwitch()
{
#ifdef Q_OS_MACOS
    auto inhibitor = std::make_shared<CAppNapInhibitor>();
    return [inhibitor](bool allow) {
        if (allow) {
            inhibitor->enableAppNap();
        } else {
            inhibitor->disableAppNap();
        }
    };
#else
    return [](bool) {};
#endif
}
