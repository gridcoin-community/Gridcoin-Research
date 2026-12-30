// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_TEST_SOCK_TEST_HELPERS_H
#define GRIDCOIN_TEST_SOCK_TEST_HELPERS_H

#include <compat.h>

#include <boost/test/unit_test.hpp>

#ifndef WIN32
#include <fcntl.h>
#endif

//! Shared by the unit tests that work on a socket's own descriptor (sock_tests, net_tests).
namespace sock_test {

//! Put a socket in non-blocking mode.
inline void SetNonBlocking(SOCKET s)
{
#ifdef WIN32
    u_long on = 1;
    BOOST_REQUIRE(::ioctlsocket(s, FIONBIO, &on) == 0);
#else
    const int flags = ::fcntl(s, F_GETFL);
    BOOST_REQUIRE(flags != -1);
    BOOST_REQUIRE(::fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0);
#endif
}

} // namespace sock_test

#endif // GRIDCOIN_TEST_SOCK_TEST_HELPERS_H
