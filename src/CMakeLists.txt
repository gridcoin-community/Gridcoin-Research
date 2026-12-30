# Generate the config.h file
# ===========================
# This creates config/gridcoin-config.h in the build directory
# (e.g., build/config/gridcoin-config.h) with all the
# correct HAVE_... definitions from the checks above.
configure_file(
    config/gridcoin-config.h.cmake.in
    config/gridcoin-config.h
)
configure_file(
    obj/build.h.in
    obj/build.h
)

add_compile_definitions(
    BOOST_SPIRIT_THREADSAFE
    __STDC_FORMAT_MACROS
)

# Multiprocess (IPC) build, RFC #2937: src/ipc is add_subdirectory'd later in this
# file (after gridcoin_util is defined, since the generated proxy layer links it
# for the core interface headers). See the ENABLE_MULTIPROCESS block near the end.

if(WIN32)
    # _WIN32_WINNT is already defined by the toolchain/CMake.
    # We remove it here to avoid "redefined" warnings.
    add_compile_definitions(_MT _WINDOWS)
    add_compile_definitions(WIN32 BOOST_THREAD_USE_LIB UNICODE)
elseif(UNIX AND NOT APPLE)
    add_compile_definitions(_FILE_OFFSET_BITS=64)
endif()

# These two files MUST be removed during a cmake build to ensure that an unclean autotools
# in-source build does not pollute the cmake build process.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/config/gridcoin-config.h")
    message(STATUS "Detected stale Autotools configuration file. Removing: ${CMAKE_CURRENT_SOURCE_DIR}/config/gridcoin-config.h")
    file(REMOVE "${CMAKE_CURRENT_SOURCE_DIR}/config/gridcoin-config.h")
endif()

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/obj/build.h")
    message(STATUS "Detected stale Autotools configuration file. Removing: ${CMAKE_CURRENT_SOURCE_DIR}/obj/build.h")
    file(REMOVE "${CMAKE_CURRENT_SOURCE_DIR}/obj/build.h")
endif()

# Dependencies
# ============

if(SYSTEM_BDB)
    set(LIBBDB_CXX BerkeleyDB::CXX)
else()
    add_subdirectory(bdb53)
    set(LIBBDB_CXX libdb_cxx)
endif()

if(SYSTEM_LEVELDB)
    set(LIBLEVELDB leveldb::leveldb)
else()
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)

    set(LEVELDB_BUILD_TESTS OFF)
    set(LEVELDB_BUILD_BENCHMARKS OFF)
    set(LEVELDB_INSTALL OFF)

    set(HAVE_CRC32C OFF)
    set(HAVE_SNAPPY OFF)
    set(HAVE_TCMALLOC OFF)
    set(HAVE_CLANG_THREAD_SAFETY OFF)

    set(BUILD_SHARED_LIBS_ORIG ${BUILD_SHARED_LIBS})
    set(BUILD_SHARED_LIBS OFF)

    add_subdirectory(leveldb)
    set(LIBLEVELDB leveldb)

    # src/leveldb is an upstream import that this tree does not style-own -- the
    # lint suite skips it alongside secp256k1, univalue and the other vendored
    # trees -- so a local edit here is divergence to carry across every future
    # import. These warnings fire inside it, and each is suppressed in LevelDB
    # only, leaving the tree's own code under them:
    #
    #   -Wimplicit-fallthrough      util/hash.cc annotates with
    #                               FALLTHROUGH_INTENDED, but the definition it
    #                               carries is the do-nothing fallback and the
    #                               comment there says the real one comes from
    #                               outside.
    #   -Wconditional-uninitialized db/version_set.cc, Clang only.
    #   -Wmaybe-uninitialized       db/db_impl.cc, CompactionState::Output's
    #                               file_size through vector::push_back; GCC
    #                               only, at -O2 as well as -O3 (the distro CI
    #                               jobs).
    #   -Wmissing-field-initializers util/env_windows.cc, a partly initialised
    #                               OVERLAPPED; Windows only.
    #
    # The first two are suppressed on the leveldb target and probed by the same
    # variables the top-level loop set, so a compiler that rejected the positive
    # form never sees the negative one. The other two come with -Wall and -Wextra
    # rather than from that loop, so their positive forms are probed here, under
    # -Werror as the loop probes (Clang does not know -Wmaybe-uninitialized), and
    # each is suppressed only in the file it fires in.
    if(WARN_CXX_Wimplicit_fallthrough)
        target_compile_options(leveldb PRIVATE -Wno-implicit-fallthrough)
    endif()
    if(WARN_CXX_Wconditional_uninitialized)
        target_compile_options(leveldb PRIVATE -Wno-conditional-uninitialized)
    endif()

    set(_leveldb_saved_required_flags "${CMAKE_REQUIRED_FLAGS}")
    if(WARN_HAVE_WERROR)
        string(APPEND CMAKE_REQUIRED_FLAGS " -Werror")
    endif()
    check_cxx_compiler_flag("-Wmaybe-uninitialized" WARN_CXX_Wmaybe_uninitialized)
    check_cxx_compiler_flag("-Wmissing-field-initializers" WARN_CXX_Wmissing_field_initializers)
    set(CMAKE_REQUIRED_FLAGS "${_leveldb_saved_required_flags}")
    unset(_leveldb_saved_required_flags)

    if(WARN_CXX_Wmaybe_uninitialized)
        set_property(SOURCE leveldb/db/db_impl.cc TARGET_DIRECTORY leveldb
            APPEND PROPERTY COMPILE_OPTIONS -Wno-maybe-uninitialized)
    endif()
    if(WARN_CXX_Wmissing_field_initializers)
        set_property(SOURCE leveldb/util/env_windows.cc TARGET_DIRECTORY leveldb
            APPEND PROPERTY COMPILE_OPTIONS -Wno-missing-field-initializers)
    endif()

    set(BUILD_SHARED_LIBS ${BUILD_SHARED_LIBS_ORIG})
endif()

if(SYSTEM_SECP256K1)
    set(LIBSECP256K1 PkgConfig::SECP256K1)
else()
    # CMP0077 makes the subtree's option()s take the values set below, and
    # CMP0126 does the same for its set(... CACHE) string settings, ASM and
    # VALGRIND. Without CMP0126 a first configure dropped both and used AUTO,
    # so USE_ASM=OFF still built the x86_64 assembly; a re-configure honoured
    # them, because by then the cache entries existed.
    set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
    set(CMAKE_POLICY_DEFAULT_CMP0126 NEW)

    set(SECP256K1_DISABLE_SHARED ON CACHE BOOL "" FORCE)
    set(SECP256K1_ENABLE_MODULE_ECDH OFF)
    set(SECP256K1_ENABLE_MODULE_RECOVERY ON)
    set(SECP256K1_ENABLE_MODULE_EXTRAKEYS OFF)
    set(SECP256K1_ENABLE_MODULE_SCHNORRSIG OFF)
    set(SECP256K1_ENABLE_MODULE_MUSIG OFF)
    set(SECP256K1_VALGRIND OFF)

    set(SECP256K1_BUILD_BENCHMARK OFF)
    set(SECP256K1_BUILD_TESTS OFF)
    set(SECP256K1_BUILD_EXHAUSTIVE_TESTS OFF)
    set(SECP256K1_BUILD_CTIME_TESTS OFF)

    if(USE_ASM)
        set(SECP256K1_ASM "AUTO")
    else()
        set(SECP256K1_ASM "OFF")
    endif()

    add_subdirectory(secp256k1 EXCLUDE_FROM_ALL)
    set(LIBSECP256K1 secp256k1)
endif()

if(SYSTEM_UNIVALUE)
    set(LIBUNIVALUE PkgConfig::UNIVALUE)
else()
    add_subdirectory(univalue)
    set(LIBUNIVALUE univalue)
endif()


# libgridcoin_crypto
# ==================

add_subdirectory(crypto)


# libgridcoin_util
# ================

add_library(gridcoin_util STATIC
    addrdb.cpp
    addrman.cpp
    arith_uint256.cpp
    banman.cpp
    base58.cpp
    bech32.cpp
    chain.cpp
    chainparams.cpp
    chainparamsbase.cpp
    checkpoints.cpp
    clientversion.cpp
    compat/stdin.cpp
    consensus/merkle.cpp
    consensus/sigsection.cpp
    consensus/tx_verify.cpp
    crypter.cpp
    dbwrapper.cpp
    fs.cpp
    htlc.cpp
    gridcoin/accrual/snapshot.cpp
    gridcoin/autogreylist.cpp
    gridcoin/autogreylist_v2.cpp
    gridcoin/backup.cpp
    gridcoin/beacon.cpp
    gridcoin/block_claims.cpp
    gridcoin/boinc.cpp
    gridcoin/crypto/rsaverify.cpp
    gridcoin/claim.cpp
    gridcoin/consensus/block_rewards.cpp
    gridcoin/contract/contract.cpp
    gridcoin/contract/message.cpp
    gridcoin/contract/registry.cpp
    gridcoin/cpid.cpp
    gridcoin/gridcoin.cpp
    gridcoin/interfaces.cpp
    gridcoin/mnemonics.cpp
    gridcoin/mrc.cpp
    gridcoin/pool.cpp
    gridcoin/project.cpp
    gridcoin/protocol.cpp
    gridcoin/quorum.cpp
    gridcoin/researcher.cpp
    gridcoin/scraper/http.cpp
    gridcoin/scraper/scraper.cpp
    gridcoin/scraper/scraper_net.cpp
    gridcoin/scraper/scraper_registry.cpp
    gridcoin/sidestake.cpp
    gridcoin/staking/chain_trust.cpp
    gridcoin/staking/difficulty.cpp
    gridcoin/staking/exceptions.cpp
    gridcoin/staking/kernel.cpp
    gridcoin/staking/reward.cpp
    gridcoin/staking/status.cpp
    gridcoin/superblock.cpp
    gridcoin/support/block_finder.cpp
    gridcoin/tally.cpp
    gridcoin/tx_message.cpp
    gridcoin/upgrade.cpp
    gridcoin/voting/builders.cpp
    gridcoin/voting/claims.cpp
    gridcoin/voting/legacy_store.cpp
    gridcoin/voting/poll.cpp
    gridcoin/voting/poll_result_cache.cpp
    gridcoin/voting/poll_entry.cpp
    gridcoin/voting/registry.cpp
    gridcoin/voting/result.cpp
    gridcoin/voting/vote.cpp
    hash.cpp
    init.cpp
    interfaces/connection_scope.cpp
    interfaces/file_transfer.cpp
    interfaces/handler.cpp
    interfaces/init.cpp
    interfaces/notification_dispatcher.cpp
    key.cpp
    key_io.cpp
    keystore.cpp
    logging.cpp
    merkleblock.cpp
    miner.cpp
    net.cpp
    net_processing.cpp
    netaddress.cpp
    netbase.cpp
    node/access_policy.cpp
    node/blockstorage.cpp
    node/chainman.cpp
    node/coherence.cpp
    node/gui_cache.cpp
    node/interfaces.cpp
    node/mempool_persist.cpp
    node/orphan_blocks.cpp
    node/psgt_pool.cpp
    node/shutdown.cpp
    node/ui_interface.cpp
    noui.cpp
    pbkdf2.cpp
    policy/policy.cpp
    primitives/transaction.cpp
    primitives/block.cpp
    psgt.cpp
    protocol.cpp
    pubkey.cpp
    random.cpp
    randomenv.cpp
    rpc/blockchain.cpp
    rpc/htlc.cpp
    rpc/client.cpp
    rpc/dataacq.cpp
    rpc/listener_check.cpp
    rpc/passphrase_params.cpp
    rpc/mempool.cpp
    rpc/mining.cpp
    rpc/misc.cpp
    rpc/net.cpp
    rpc/protocol.cpp
    rpc/psgt.cpp
    rpc/rawtransaction.cpp
    rpc/bind_policy.cpp
    rpc/server.cpp
    rpc/util.cpp
    rpc/voting.cpp
    scheduler.cpp
    script/interpreter.cpp
    script/script.cpp
    script/sign.cpp
    script/standard.cpp
    sigscheme.cpp
    sigscheme_node.cpp
    scrypt.cpp
    support/cleanse.cpp
    support/lockedpool.cpp
    sync.cpp
    timedata.cpp
    txmempool.cpp
    uint256.cpp
    util.cpp
    util/bip32.cpp
    util/childreaper.cpp
    util/proc_hardening.cpp
    util/tls_libraries.cpp
    util/sdnotify.cpp
    util/settings.cpp
    util/sock.cpp
    util/strencodings.cpp
    util/string.cpp
    util/syserror.cpp
    util/dir_permissions.cpp
    util/fsmodes.cpp
    util/system.cpp
    util/threadinterrupt.cpp
    util/threadnames.cpp
    util/time.cpp
    util/tokenpipe.cpp
    util/transfer_file.cpp
    util/win_acl.cpp
    util/win_admin_drop.cpp
    util/winservice.cpp
    validation.cpp
    validationinterface.cpp
    wallet/autounlock.cpp
    wallet/autounlock_blob.cpp
    wallet/autounlock_setup.cpp
    wallet/autounlock_store.cpp
    wallet/capability.cpp
    wallet/coinviews.cpp
    wallet/cursor.cpp
    wallet/db.cpp
    wallet/diagnose.cpp
    wallet/interfaces.cpp
    wallet/rpcdump.cpp
    wallet/rpcwallet.cpp
    wallet/staking_signer.cpp
    wallet/synthetic_coin_source.cpp
    wallet/transactionrecord.cpp
    wallet/transfer_sources.cpp
    wallet/txdetail.cpp
    wallet/txfilter.cpp
    wallet/txorder.cpp
    wallet/wallet.cpp
    wallet/wallet_coin_source.cpp
    wallet/wallet_tx_source.cpp
    wallet/walletcoinstore.cpp
    wallet/walletdb.cpp
    wallet/walletdump.cpp
    wallet/wallettxstore.cpp
    wallet/walletutil.cpp
    warnings.cpp
    winsvc/layout.cpp
    winsvc/scm.cpp
    winsvc/transfer.cpp
)

if(USE_ASM_SCRYPT)
    target_sources(gridcoin_util PRIVATE scrypt-x86.S scrypt-x86_64.S)
endif()

# The Refuse class pattern list is compiled in from the one data file, which is
# also installed for tools. The command is rerun whenever the file or the
# script changes.
set(REFUSED_SETTING_KEYS_FILE "${CMAKE_SOURCE_DIR}/share/gridcoin/refused-setting-keys.txt")
set(REFUSED_SETTING_KEYS_HEADER "${CMAKE_BINARY_DIR}/src/util/refused_setting_keys.h")
add_custom_command(
    OUTPUT "${REFUSED_SETTING_KEYS_HEADER}"
    COMMAND ${CMAKE_COMMAND} -P "${CMAKE_SOURCE_DIR}/build-aux/cmake/refusedkeys2header.cmake"
        "${REFUSED_SETTING_KEYS_FILE}" "${REFUSED_SETTING_KEYS_HEADER}"
    DEPENDS "${REFUSED_SETTING_KEYS_FILE}" "${CMAKE_SOURCE_DIR}/build-aux/cmake/refusedkeys2header.cmake"
    COMMENT "Generating util/refused_setting_keys.h"
    VERBATIM
)
target_sources(gridcoin_util PRIVATE ${CMAKE_BINARY_DIR}/src/util/refused_setting_keys.h)

target_include_directories(gridcoin_util PUBLIC
    ${CMAKE_SOURCE_DIR}/src
    ${CMAKE_BINARY_DIR}/src
)

target_link_libraries(gridcoin_util PUBLIC
    ${LIBBDB_CXX} ${LIBLEVELDB} ${LIBSECP256K1} ${LIBUNIVALUE}
    Boost::boost Boost::filesystem Boost::iostreams Boost::thread Boost::date_time
    CURL::libcurl
    # OpenSSL::SSL is linked for libcurl, NOT for the RPC server.
    #
    # -rpcssl is gone and no Gridcoin code calls into libssl any more, which
    # made this look removable. It is not: the scraper fetches project
    # statistics over HTTPS through libcurl, whose OpenSSL backend needs these
    # symbols. A dynamic build hides that -- libcurl.so pulls libssl.so in
    # transitively -- so removing it builds and links cleanly on the native
    # target and fails only in the static depends build, with 54 undefined
    # SSL_* references out of libcurl.a.
    OpenSSL::Crypto OpenSSL::SSL
    Threads::Threads
    ZLIB::ZLIB
)

if(UNIX)
    target_link_libraries(gridcoin_util PUBLIC -lm ${ATOMICS_LIBRARIES} ${RT_LIBRARIES})
endif()

target_link_libraries(gridcoin_util PUBLIC ${LIBGRIDCOIN_CRYPTO})

# EXPERIMENTAL. The dispatcher over every signature scheme (sigscheme.h) is on
# the key class and the vendored post-quantum libraries. The node signs through
# it (sigscheme_node.h), so every program built on gridcoin_util links them.
target_link_libraries(gridcoin_util PUBLIC gridcoin_crypto_pq)

# The Unix socket client for the stake-only autounlock helper (Linux service units).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(gridcoin_util PRIVATE wallet/autounlock_socket.cpp)
endif()

# The DPAPI store and fetch for the stake-only autounlock on Windows. Its
# CryptProtectData and CryptUnprotectData are in crypt32, linked below.
if(WIN32)
    target_sources(gridcoin_util PRIVATE wallet/autounlock_dpapi.cpp)
endif()

# advapi32: util/win_acl.cpp reads, builds and applies Windows access control lists
# (Get/SetNamedSecurityInfoW, GetSecurityInfo, AddAccessAllowedAceEx, the token and
# account queries), and util/dir_permissions.cpp uses it for the owner-only NTFS DACL
# that protects a freshly created data directory. This lives in gridcoin_util rather
# than gridcoin_ipc because the monolithic build creates data directories too (the Qt
# chooser) and gridcoin_ipc is only built when ENABLE_MULTIPROCESS=ON.
if(WIN32)
    target_link_libraries(gridcoin_util PUBLIC advapi32)
endif()

# Multiprocess (IPC) build, RFC #2937. src/ipc owns the libmultiprocess runtime +
# mpgen (built from the in-tree subtree in the default vendored mode) and the
# generated Cap'n Proto proxy layer (gridcoin_ipc). Added here, after gridcoin_util
# is defined, because the generated proxy code includes the interfaces:: headers,
# which transitively pull core headers (univalue, etc.); gridcoin_ipc links
# gridcoin_util for that include environment. The proxy targets are
# EXCLUDE_FROM_ALL; no Gridcoin binary links them yet (transport + client wiring
# are later Phase 2 steps).
if(ENABLE_MULTIPROCESS)
    add_subdirectory(ipc)
endif()

if(WIN32)
    target_link_libraries(gridcoin_util PUBLIC
        wsock32
        ws2_32
        wldap32
        crypt32
        bcrypt
        shlwapi
        iphlpapi
        )
endif()

target_compile_definitions(gridcoin_util PUBLIC
    HAVE_CONFIG_H
    HAVE_BUILD_INFO
    CURL_STATICLIB
)

if(ENABLE_UPNP)
    if(DEFAULT_UPNP)
        target_compile_definitions(gridcoin_util PRIVATE USE_UPNP=1)
    else()
        target_compile_definitions(gridcoin_util PRIVATE USE_UPNP=0)
    endif()

    if(WIN32)
        target_compile_definitions(gridcoin_util PRIVATE MINIUPNP_STATICLIB)
    endif()

    target_link_libraries(gridcoin_util PUBLIC ${LIBMINIUPNPC})
endif()

# Debug builds run the runtime lock checks and abort on a failed Assume(), as
# Bitcoin Core's Debug builds do. ENABLE_DEBUG_LOCKORDER adds the lock checks to
# any other build type. DEBUG_LOCKCONTENTION, which Core also defines here, is
# left out: Gridcoin's version logs every contended lock unconditionally rather
# than under a log category.
target_compile_definitions(gridcoin_util PUBLIC
    $<$<OR:$<CONFIG:Debug>,$<BOOL:${ENABLE_DEBUG_LOCKORDER}>>:DEBUG_LOCKORDER>
    $<$<CONFIG:Debug>:ABORT_ON_FAILED_ASSUME>
)

# Daemon
# ======

if(ENABLE_DAEMON)
    add_executable(gridcoinresearchd gridcoinresearchd.cpp)
    target_include_directories(gridcoinresearchd PRIVATE ${CMAKE_BINARY_DIR})
    target_compile_definitions(gridcoinresearchd PRIVATE CURL_STATICLIB) # <--- ADDED

    # Multiprocess (RFC #2937): the daemon links the IPC layer so -multiprocess can
    # serve the GUI over the socket. gridcoin_ipc is EXCLUDE_FROM_ALL, so listing it
    # here is what pulls it into the build for this configuration.
    if(ENABLE_MULTIPROCESS)
        target_link_libraries(gridcoinresearchd PRIVATE gridcoin_ipc)
    endif()

    # Link gridcoinresearchd to gridcoin_util AND all of gridcoin_util's
    # dependencies, because it is a static library.
    target_link_libraries(gridcoinresearchd PUBLIC
        ${RUNTIME_LIBS}
        gridcoin_util

        # Dependencies of gridcoin_util
        ${LIBBDB_CXX} ${LIBLEVELDB} ${LIBSECP256K1} ${LIBUNIVALUE}
        Boost::boost Boost::filesystem Boost::iostreams Boost::thread Boost::date_time
        CURL::libcurl
        OpenSSL::Crypto OpenSSL::SSL
        Threads::Threads
        ZLIB::ZLIB
    )

    if(WIN32)
        # Link the windows-specific libs
        target_link_libraries(gridcoinresearchd PUBLIC wsock32 ws2_32)

        target_sources(gridcoinresearchd PRIVATE gridcoinresearchd-res.rc)
        set_source_files_properties(gridcoinresearchd-res.rc PROPERTIES
            COMPILE_FLAGS "-I${CMAKE_BINARY_DIR}"
            COMPILE_DEFINITIONS WINDRES_PREPROC
        )
    endif()

    if(UNIX)
        # Link the unix-specific libs
        target_link_libraries(gridcoinresearchd PUBLIC
            -lm ${ATOMICS_LIBRARIES} ${RT_LIBRARIES}
        )
    endif()

    set_target_properties(gridcoinresearchd PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )

    # gridcoin-service.exe, which installs, checks and removes the Windows service that runs
    # the daemon under its own account. The service runs the daemon with -multiprocess, so the
    # tool is built with the multiprocess daemon, and it resolves the attach group by the IPC
    # layer's rule. Linked as the daemon is, plus netapi32 (the local groups), wtsapi32 (the
    # sessions' processes), ole32 and oleaut32 (Task Scheduler, reached through COM) and
    # shell32 (SHGetKnownFolderPath).
    if(WIN32 AND ENABLE_MULTIPROCESS)
        add_executable(gridcoin-service gridcoin-service.cpp winsvc/accounts.cpp winsvc/setup.cpp)
        target_include_directories(gridcoin-service PRIVATE ${CMAKE_BINARY_DIR})
        target_compile_definitions(gridcoin-service PRIVATE CURL_STATICLIB)
        target_link_libraries(gridcoin-service PRIVATE gridcoin_ipc)
        target_link_libraries(gridcoin-service PUBLIC
            ${RUNTIME_LIBS}
            gridcoin_util

            # Dependencies of gridcoin_util
            ${LIBBDB_CXX} ${LIBLEVELDB} ${LIBSECP256K1} ${LIBUNIVALUE}
            Boost::boost Boost::filesystem Boost::iostreams Boost::thread Boost::date_time
            CURL::libcurl
            OpenSSL::Crypto OpenSSL::SSL
            Threads::Threads
            ZLIB::ZLIB

            wsock32 ws2_32 netapi32 wtsapi32 ole32 oleaut32 shell32
        )
        set_target_properties(gridcoin-service PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        )
        install(TARGETS gridcoin-service COMPONENT daemon RUNTIME DESTINATION bin)
    endif()

    # Installation
    if(UNIX AND NOT APPLE)
        include(GNUInstallDirs)
        include("${CMAKE_SOURCE_DIR}/cmake/systemd_units.cmake")
        # The daemon is installed execute-only (0711): a process that may run it cannot
        # read it, and it is non-dumpable from execve.
        if(GRC_DAEMON STREQUAL "gridcoinresearchd")
            install(TARGETS gridcoinresearchd COMPONENT daemon
                DESTINATION "${CMAKE_INSTALL_BINDIR}"
                PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_EXECUTE WORLD_EXECUTE
            )
        else()
            # The testnet units name the daemon gridcointestnetd
            install(PROGRAMS "$<TARGET_FILE:gridcoinresearchd>" COMPONENT daemon
                DESTINATION "${CMAKE_INSTALL_BINDIR}"
                RENAME "${GRC_DAEMON}"
                PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_EXECUTE WORLD_EXECUTE
            )
        endif()
        install(FILES "${CMAKE_SOURCE_DIR}/share/gridcoin/refused-setting-keys.txt" COMPONENT daemon
            DESTINATION "${CMAKE_INSTALL_DATADIR}/${GRC_SHARE_SUBDIR}"
        )
        install(FILES "${CMAKE_SOURCE_DIR}/doc/gridcoinresearchd.1" COMPONENT daemon
            DESTINATION "${CMAKE_INSTALL_MANDIR}/man1"
        )
        install(FILES "${CMAKE_SOURCE_DIR}/contrib/completions/bash/gridcoinresearchd.bash" COMPONENT daemon
            DESTINATION "${CMAKE_INSTALL_DATADIR}/bash-completion/completions"
            RENAME "gridcoinresearchd"
        )
    else()
        install(TARGETS gridcoinresearchd COMPONENT daemon
            RUNTIME DESTINATION bin
            BUNDLE  DESTINATION "."
        )
        if(WIN32)
            # Bundle the PowerShell helpers that run the multiprocess core as a background
            # scheduled task (registered without a stored password), and the installer's own steps
            # (Invoke-GridcoinInstallStep.ps1). They install into the package's windows\ folder
            # (NSIS.template.in Files them into $INSTDIR\windows); from there the scripts resolve
            # the daemon at ..\daemon\gridcoinresearchd.exe and the GUI at ..\gridcoinresearch.exe,
            # matching the installed layout.
            install(FILES
                "${CMAKE_SOURCE_DIR}/contrib/windows/Install-GridcoinCoreTask.ps1"
                "${CMAKE_SOURCE_DIR}/contrib/windows/Invoke-GridcoinInstallStep.ps1"
                "${CMAKE_SOURCE_DIR}/contrib/windows/Uninstall-GridcoinCoreTask.ps1"
                "${CMAKE_SOURCE_DIR}/contrib/windows/Update-GridcoinCore.ps1"
                "${CMAKE_SOURCE_DIR}/contrib/windows/Start-GridcoinGui.ps1"
                "${CMAKE_SOURCE_DIR}/contrib/windows/GridcoinCommon.ps1"
                "${CMAKE_SOURCE_DIR}/contrib/windows/Set-GridcoinShutdownFlush.ps1"
                "${CMAKE_SOURCE_DIR}/contrib/windows/Test-GridcoinRelease.ps1"
                "${CMAKE_SOURCE_DIR}/contrib/windows/release-signer.txt"
                "${CMAKE_SOURCE_DIR}/contrib/windows/README.md"
                COMPONENT daemon
                DESTINATION windows
            )
        endif()
    endif()
endif()

# Qt GUI
# ======

if(ENABLE_GUI)
    add_subdirectory(qt)
endif()


# Tests
# =====

if(ENABLE_TESTS)
    add_subdirectory(test)
endif()
