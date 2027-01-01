// Copyright (c) 2014-2021 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_QT_UPGRADEQT_H
#define GRIDCOIN_QT_UPGRADEQT_H

#include <string>
#include <QString>
#include <QApplication>

class UpgradeQt : QObject
{
    Q_OBJECT

public:
    //!
    //! \brief Constructor.
    //!
    UpgradeQt();
    //!
    //! \brief ErrorMsg box for displaying errors that have occurred during the blockchain reset.
    //!
    //! \param text Main text displaying on QMessageBox.
    //! \param informativetext Informative text displaying on QMessageBox.
    //!
    static void ErrorMsg(const std::string& text, const std::string& informativetext);
    //!
    //! \brief Msg box for displaying informative information during snapshot process.
    //!
    //! \param text Main text displaying on QMessageBox.
    //! \param informativetext Informative text displaying on QMessageBox.
    //! \param question Are we requiring a response from the user other then 'ok'.
    //!
    //! \return Response made by user.
    //!
    static int Msg(const std::string& text, const std::string& informativetext, bool question = false);
    //!
    //! \brief Function to convert std::string to QString to keep code cleaner
    //!
    //! \param String to convert to QString
    //!
    //! \return QString
    static QString ToQString(const std::string& string);
    //! What to do about a request to delete the blockchain data once the core has stopped.
    enum class ResetAction
    {
        None,          //!< Nothing was requested.
        Keep,          //!< Keep the data; the next start checks it again.
        Delete,        //!< Delete the data and show the result.
        DeleteQuietly, //!< Delete the data and log the result.
    };
    //!
    //! \brief Decide what to do about a requested reset.
    //!
    //! The core requests one when its start finds the data damaged, the user from the menu. A stop
    //! someone asked for (a signal, the stop command, the end of a Windows session) must not wait
    //! for a click, and the core's message may then have been closed unread.
    //!
    //! \param requested      Whether a reset was requested.
    //! \param core_started   Whether the core became ready with no shutdown requested.
    //! \param stop_requested Whether someone asked for a stop (StopWasRequested()), or the user
    //!                       did not close every message of a failed start.
    //!
    static ResetAction DecideReset(bool requested, bool core_started, bool stop_requested);
    //!
    //! \brief Main function for sync from zero task.
    //!
    //! \param show_result Show the result in a message box; if false, only log a failure's details.
    //!
    //! \return Returns success of blockchain data cleanup task.
    //!
    static bool ResetBlockchain(QApplication& ResetBlockchainApp, bool show_result);
};

#endif // GRIDCOIN_QT_UPGRADEQT_H
