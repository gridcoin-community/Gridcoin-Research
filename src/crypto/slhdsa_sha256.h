// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#ifndef GRIDCOIN_CRYPTO_SLHDSA_SHA256_H
#define GRIDCOIN_CRYPTO_SLHDSA_SHA256_H

//! The SHA-256 block function of the vendored SLH-DSA library (slhdsa-c).
//!
//! slhdsa-c keeps its own SHA-256 state and padding, and computes every
//! 64-byte block through one function, sha2_256_compress(). In this tree that
//! function is defined in slhdsa_sha256.cpp and runs the node's own SHA-256
//! compression function: the one SHA256AutoDetect() selects for the processor.
//! The library's own plain C function is kept as the reference, and the unit
//! tests check that the two agree.
//!
//! A block buffer is 96 bytes: 32 bytes of state (eight big-endian words)
//! followed by the 64-byte block. The state is updated in place. The buffer
//! must be aligned for uint32_t, as the library's own buffers are.

//! One block through the node's SHA-256 compression function.
void SlhDsaSha256BlockNode(unsigned char* state_and_block);

//! One block through slhdsa-c's own plain C function.
void SlhDsaSha256BlockReference(unsigned char* state_and_block);

//! Tests only. Make the library compute its blocks with its own plain C
//! function (true) or with the node's (false, the default).
void SlhDsaUseReferenceSha256(bool use_reference);

#endif // GRIDCOIN_CRYPTO_SLHDSA_SHA256_H
