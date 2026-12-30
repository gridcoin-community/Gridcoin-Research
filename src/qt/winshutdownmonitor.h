// Copyright (c) 2014 The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_QT_WINSHUTDOWNMONITOR_H
#define BITCOIN_QT_WINSHUTDOWNMONITOR_H

#ifdef WIN32
#include <QByteArray>
#include <QString>

#include <windef.h> // for HWND

#include <QAbstractNativeEventFilter>

#include <functional>
#include <utility>

namespace interfaces { class Node; }

class WinShutdownMonitor : public QAbstractNativeEventFilter
{
public:
    //! On WM_QUERYENDSESSION, BitcoinGUI::requestQuitForSessionEnd(\p node,
    //! \p multiprocess, \p quit). \p node is process-lifetime (GuiMain()'s
    //! gui_node), so holding a reference is safe.
    WinShutdownMonitor(interfaces::Node& node, bool multiprocess, std::function<void()> quit = {})
        : m_node(node), m_multiprocess(multiprocess), m_quit(std::move(quit)) {}

    /** Implements QAbstractNativeEventFilter interface for processing Windows messages.
     *  \p pnResult is null for a message from the thread's queue. */
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    bool nativeEventFilter(const QByteArray &eventType, void *pMessage, qintptr *pnResult);
#else
    bool nativeEventFilter(const QByteArray &eventType, void *pMessage, long *pnResult);
#endif

    /** Register the reason for blocking shutdown on Windows to allow clean client exit */
    static void registerShutdownBlockReason(const QString& strReason, const HWND& mainWinId);

private:
    interfaces::Node& m_node;
    const bool m_multiprocess;
    const std::function<void()> m_quit;
};
#endif

#endif // BITCOIN_QT_WINSHUTDOWNMONITOR_H
