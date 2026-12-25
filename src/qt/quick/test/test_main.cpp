// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include "addressbookqmltests.h"
#include "addressbooktests.h"
#include "backuptests.h"
#include "bridgetests.h"
#include "callrunnertests.h"
#include "carriedqmltests.h"
#include "debuginfotests.h"
#include "debugwindowwiringtests.h"
#include "fonttests.h"
#include "moduletests.h"
#include "networkadaptertests.h"
#include "overviewwiringtests.h"
#include "psgtpooltests.h"
#include "psgtworkbenchtests.h"
#include "polltests.h"
#include "pollwiringtests.h"
#include "pumptests.h"
#include "qmltestutil.h"
#include "quittests.h"
#include "researchersetuptests.h"
#include "researcherwizardqmltests.h"
#include "rootwiringtests.h"
#include "securitytests.h"
#include "sendadaptertests.h"
#include "settingsadaptertests.h"
#include "settingswiringtests.h"
#include "statusadaptertests.h"
#include "transactionhistorytests.h"
#include "walletopgatetests.h"
#include "walletpromptqmltests.h"

#include <chainparams.h>
#include <logging.h>

#include <QTest>
#include <QThreadPool>
#include <QtGlobal>

#include <algorithm>
#include <cstring>
#include <iostream>

int main(int argc, char* argv[])
{
    // QmlBridgeTests::unloadableRootEndsTheGui runs GuiMain in a child copy of
    // this binary, and guiThreadExceptionCaughtInPlace hands
    // HandleGuiThreadException one exception in another; neither child runs a
    // test.
    if (argc > 1 && std::strcmp(argv[1], qml_test::GUIMAIN_CHILD_ARG) == 0) {
        return qml_test::RunGuiMainChild(argc, argv);
    }
    if (argc > 2 && std::strcmp(argv[1], qml_test::GUITHREAD_EXCEPTION_CHILD_ARG) == 0) {
        return qml_test::RunGuiThreadExceptionChild(argc, argv);
    }
    // The shell asks QSystemTrayIcon and the quit test shows windows, so the
    // application needs a platform plugin and a scene-graph backend that run
    // headless; an explicit setting still wins.
    if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) {
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
    if (!qEnvironmentVariableIsSet("QT_QUICK_BACKEND")) {
        qputenv("QT_QUICK_BACKEND", "software");
    }
    // Until StartLogging() the core logger only buffers, and calls no callback;
    // a test that counts log lines needs it to run. It writes nowhere else.
    LogInstance().m_print_to_console = false;
    LogInstance().m_print_to_file = false;
    if (!LogInstance().StartLogging()) {
        std::cerr << "The core logger did not start" << std::endl;
        return 1;
    }
    qml_test::QmlTestApplication app(argc, argv);

    // Qt 6.4.2 may paint a large area on threads of the global pool, and the GUI
    // thread waits for them; newer versions have another pool for that. With one
    // CPU the global pool has one thread, and a test may hold it in a call.
    QThreadPool* pool = QThreadPool::globalInstance();
    pool->setMaxThreadCount(std::max(pool->maxThreadCount(), 2));

    // SendAdapter::setChainHeight reaches Params() through
    // GetMessageContractDisableHeight, and the wiring classes emit
    // ClientModel::numBlocksChanged on an attached front end before any class
    // selects a chain of its own, so the whole binary runs on regtest.
    SelectParams(CBaseChainParams::REGTEST);

    bool fInvalid = false;

    // First: these two test the application's event loop itself. A few later
    // cases run it too.
    QmlQuitTests test1;
    if (QTest::qExec(&test1) != 0) fInvalid = true;

    QmlRootWiringTests test2;
    if (QTest::qExec(&test2) != 0) fInvalid = true;

    QmlModuleTests test3;
    if (QTest::qExec(&test3) != 0) fInvalid = true;

    QmlCallRunnerTests test4;
    if (QTest::qExec(&test4) != 0) fInvalid = true;

    QmlBridgeTests test5;
    if (QTest::qExec(&test5) != 0) fInvalid = true;

    QmlFontTests test6;
    if (QTest::qExec(&test6) != 0) fInvalid = true;

    QmlCarriedQmlTests test7;
    if (QTest::qExec(&test7) != 0) fInvalid = true;

    QmlStatusAdapterTests test8;
    if (QTest::qExec(&test8) != 0) fInvalid = true;

    QmlOverviewWiringTests test9;
    if (QTest::qExec(&test9) != 0) fInvalid = true;

    QmlWalletOpGateTests test10;
    if (QTest::qExec(&test10) != 0) fInvalid = true;

    QmlSendAdapterTests test11;
    if (QTest::qExec(&test11) != 0) fInvalid = true;

    QmlWalletPromptTests test12;
    if (QTest::qExec(&test12) != 0) fInvalid = true;

    QmlSettingsAdapterTests test13;
    if (QTest::qExec(&test13) != 0) fInvalid = true;

    QmlSettingsWiringTests test14;
    if (QTest::qExec(&test14) != 0) fInvalid = true;

    QmlSecurityTests test15;
    if (QTest::qExec(&test15) != 0) fInvalid = true;

    QmlPumpTests test16;
    if (QTest::qExec(&test16) != 0) fInvalid = true;

    QmlBackupTests test17;
    if (QTest::qExec(&test17) != 0) fInvalid = true;

    QmlNetworkAdapterTests test18;
    if (QTest::qExec(&test18) != 0) fInvalid = true;

    QmlDebugInfoTests test19;
    if (QTest::qExec(&test19) != 0) fInvalid = true;

    QmlDebugWindowWiringTests test20;
    if (QTest::qExec(&test20) != 0) fInvalid = true;

    QmlAddressBookTests test21;
    if (QTest::qExec(&test21) != 0) fInvalid = true;

    QmlAddressBookQmlTests test22;
    if (QTest::qExec(&test22) != 0) fInvalid = true;

    QmlTransactionHistoryTests test23;
    if (QTest::qExec(&test23) != 0) fInvalid = true;

    QmlPollTests test24;
    if (QTest::qExec(&test24) != 0) fInvalid = true;

    QmlPollWiringTests test25;
    if (QTest::qExec(&test25) != 0) fInvalid = true;

    QmlResearcherSetupTests test26;
    if (QTest::qExec(&test26) != 0) fInvalid = true;

    QmlResearcherWizardTests test27;
    if (QTest::qExec(&test27) != 0) fInvalid = true;

    QmlPsgtWorkbenchTests test32;
    if (QTest::qExec(&test32) != 0) fInvalid = true;

    QmlPsgtPoolTests test33;
    if (QTest::qExec(&test33) != 0) fInvalid = true;

    // The test application swallows what its notify() catches; nothing a test
    // did not expect may be left.
    if (!qml_test::g_rethrown.empty()) {
        for (const auto& entry : qml_test::g_rethrown) {
            std::cerr << "UNEXPECTED RETHROW: " << entry.first << std::endl;
        }
        fInvalid = true;
    }
    if (!qml_test::g_failed.empty()) {
        for (const auto& entry : qml_test::g_failed) {
            std::cerr << "UNEXPECTED FAILURE: " << entry.first << std::endl;
        }
        fInvalid = true;
    }

    return fInvalid;
}
