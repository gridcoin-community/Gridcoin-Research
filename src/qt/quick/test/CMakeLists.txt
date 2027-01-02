add_subdirectory(fixture)

add_executable(test_gridcoin-qml
    test_main.cpp
    interfacefakes_qml.h
    qmltestutil.h
    bridgetests.cpp
    bridgetests.h
    callrunnertests.cpp
    callrunnertests.h
    carriedqmltests.cpp
    carriedqmltests.h
    fonttests.cpp
    fonttests.h
    moduletests.cpp
    moduletests.h
    pumptests.cpp
    pumptests.h
    quittests.cpp
    quittests.h
    rootwiringtests.cpp
    rootwiringtests.h
    modelharness.h
    statusadaptertests.cpp
    statusadaptertests.h
    overviewwiringtests.cpp
    overviewwiringtests.h
    walletopgatetests.cpp
    walletopgatetests.h
    sendadaptertests.cpp
    sendadaptertests.h
    walletpromptqmltests.cpp
    walletpromptqmltests.h
    settingsadaptertests.cpp
    settingsadaptertests.h
    settingswiringtests.cpp
    settingswiringtests.h
    securityfakes.h
    securitytests.cpp
    securitytests.h
    psgtfakes.h
    psgtpooltests.cpp
    psgtpooltests.h
    psgtworkbenchtests.cpp
    psgtworkbenchtests.h
    researchersetuptests.cpp
    researchersetuptests.h
    researcherwizardqmltests.cpp
    researcherwizardqmltests.h
    polltestutil.h
    polltests.cpp
    polltests.h
    pollwiringtests.cpp
    pollwiringtests.h
    historyfakes.h
    ../../../test/walletless_tx_store.cpp
    transactionhistorytests.cpp
    transactionhistorytests.h
    addressbookfakes.h
    addressbooktests.cpp
    addressbooktests.h
    addressbookqmltests.cpp
    addressbookqmltests.h
    windowtestutil.h
    backuptests.cpp
    backuptests.h
    networkadaptertests.cpp
    networkadaptertests.h
    debuginfotests.cpp
    debuginfotests.h
    debugwindowwiringtests.cpp
    debugwindowwiringtests.h
)

# Outside bin/: bin/ holds the modules' on-disk qmldir files, which would
# satisfy an import without the qrc:/qt/qml import path the module tests pin.
set_target_properties(test_gridcoin-qml PROPERTIES
    AUTOMOC ON
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/qmltest"
)

target_link_libraries(test_gridcoin-qml PRIVATE
    ${RUNTIME_LIBS}
    gridcoinqml
    gridcoinqmlplugin
    gridcoinqmlfixtureplugin
    gridcoinqmlapp
    gridcoinqmlappplugin
    gridcoinqmltheme
    gridcoinqmlthemeplugin
    gridcoinqmltime
    gridcoinqmltimeplugin
    ${QT}::Test
    ${QT}::Quick
    ${QT}::Qml
    ${QT}::Widgets
    gridcoinguimain
    gridcoinqt
    gridcoin_util
)

# The settings tests compare upnpAvailable with what was compiled in.
if(ENABLE_UPNP)
    if(DEFAULT_UPNP)
        target_compile_definitions(test_gridcoin-qml PRIVATE USE_UPNP=1)
    else()
        target_compile_definitions(test_gridcoin-qml PRIVATE USE_UPNP=0)
    endif()
endif()

# The offscreen platform plugin import: see the long comment in
# src/qt/test/CMakeLists.txt.
if(TARGET ${QT}::QOffscreenIntegrationPlugin)
    if(COMMAND qt_import_plugins)
        qt_import_plugins(test_gridcoin-qml INCLUDE ${QT}::QOffscreenIntegrationPlugin)
    elseif(COMMAND qt5_import_plugins)
        qt5_import_plugins(test_gridcoin-qml INCLUDE ${QT}::QOffscreenIntegrationPlugin)
    endif()
endif()

add_test(NAME gridcoin_qml_tests COMMAND test_gridcoin-qml WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/qmltest")
