# Gridcoin.Qml: the C++ side of the QML front end. Form: a STATIC backing
# library created first, with AUTOMOC set before qt_add_qml_module (Qt 6.4
# reads it immediately), and no STATIC keyword on qt_add_qml_module (it
# rejects one for an existing target).
set(QT_QML_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

qt_add_library(gridcoinqml STATIC)
set_target_properties(gridcoinqml PROPERTIES AUTOMOC ON)
qt_add_qml_module(gridcoinqml
    URI Gridcoin.Qml
    VERSION 1.0
    RESOURCE_PREFIX /qt/qml
    PLUGIN_TARGET gridcoinqmlplugin
    SOURCES
        qmlcallrunner.cpp
        qmlcallrunner.h
        qmlengine.cpp
        qmlengine.h
        qmlfonts.cpp
        qmlfonts.h
        qmlfrontend.cpp
        qmlfrontend.h
        qmlprovider.cpp
        qmlprovider.h
        shelladapter.cpp
        shelladapter.h
        splashadapter.cpp
        splashadapter.h
        clientstatus.cpp
        clientstatus.h
        walletsummary.cpp
        walletsummary.h
        researchersummary.cpp
        researchersummary.h
        recenttransactions.cpp
        recenttransactions.h
        transactionhistory.cpp
        transactionhistory.h
        transactionicons.cpp
        transactionicons.h
        votingsummary.cpp
        votingsummary.h
        polllistmodel.cpp
        polllistmodel.h
        pollsadapter.cpp
        pollsadapter.h
        pollsubmitter.cpp
        pollsubmitter.h
        aboutinfo.cpp
        aboutinfo.h
        clipboard.cpp
        clipboard.h
        modalanswer.h
        walletpromptlatch.h
        walletopgate.cpp
        walletopgate.h
        sendrecipientmodel.cpp
        sendrecipientmodel.h
        sendadapter.cpp
        sendadapter.h
        settingsadapter.cpp
        settingsadapter.h
        sidestakelistmodel.cpp
        sidestakelistmodel.h
        securityadapter.cpp
        securityadapter.h
        psgtworkbench.cpp
        psgtworkbench.h
        researchersetup.cpp
        researchersetup.h
        addresslistmodel.cpp
        addresslistmodel.h
        addressbookadapter.cpp
        addressbookadapter.h
        walletbackup.cpp
        walletbackup.h
        networkadapter.cpp
        networkadapter.h
        debuginfo.cpp
        debuginfo.h
        corefile.cpp
        corefile.h
        diagnosticsadapter.cpp
        diagnosticsadapter.h
        psgtpooladapter.cpp
        psgtpooladapter.h
)
target_include_directories(gridcoinqml PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(gridcoinqml PUBLIC
    gridcoinqt
    ${QT}::Qml
    ${QT}::Quick
)

# Settings tells the screen whether UPnP was compiled in, as OptionsModel
# does: the same definition src/qt/CMakeLists.txt gives gridcoinqt.
if(ENABLE_UPNP)
    if(DEFAULT_UPNP)
        target_compile_definitions(gridcoinqml PRIVATE USE_UPNP=1)
    else()
        target_compile_definitions(gridcoinqml PRIVATE USE_UPNP=0)
    endif()
endif()

# The QML front end's executable: the GUI composition root (gridcoinguimain)
# with QmlFrontEnd and the carried QML modules. Built only with ENABLE_QML.
add_executable(gridcoinresearch-qml qml_main.cpp)
target_link_libraries(gridcoinresearch-qml PRIVATE
    ${RUNTIME_LIBS}
    gridcoinguimain
    gridcoinqml
    gridcoinqmlplugin
    gridcoinqmlapp
    gridcoinqmlappplugin
    gridcoinqmltheme
    gridcoinqmlthemeplugin
    gridcoinqmltime
    gridcoinqmltimeplugin
    ${QT}::Qml
    ${QT}::Quick
    ${QT}::Widgets
    CURL::libcurl
    gridcoin_util
    gridcoinqt
)
if(ENABLE_MULTIPROCESS)
    target_link_libraries(gridcoinresearch-qml PRIVATE gridcoin_ipc)
endif()
set_target_properties(gridcoinresearch-qml PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

if(ENABLE_TESTS)
    add_subdirectory(test)
endif()
