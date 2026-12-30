// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <crypto/slhdsa_sha256.h>

#include <crypto/common.h>
#include <crypto/sha256.h>

#include <atomic>
#include <cstdint>

extern "C" {
//! slhdsa-c's own block function. The one local change to the vendored source
//! gives it this name (see slhdsa-c/README.gridcoin.md).
void sha2_256_compress_ref(void* v);
//! The name slhdsa-c calls for every SHA-256 block.
void sha2_256_compress(void* v);
}

namespace {
void CompressWithNodeSha256(void* v)
{
    unsigned char* const p = static_cast<unsigned char*>(v);
    uint32_t state[8];

    for (int i = 0; i < 8; ++i) {
        state[i] = ReadBE32(p + 4 * i);
    }

    SHA256Transform(state, p + 32, 1);

    for (int i = 0; i < 8; ++i) {
        WriteBE32(p + 4 * i, state[i]);
    }
}

std::atomic<void (*)(void*)> g_compress{&CompressWithNodeSha256};
} // anonymous namespace

extern "C" void sha2_256_compress(void* v)
{
    g_compress.load(std::memory_order_relaxed)(v);
}

void SlhDsaSha256BlockNode(unsigned char* state_and_block)
{
    CompressWithNodeSha256(state_and_block);
}

void SlhDsaSha256BlockReference(unsigned char* state_and_block)
{
    sha2_256_compress_ref(state_and_block);
}

void SlhDsaUseReferenceSha256(bool use_reference)
{
    g_compress.store(use_reference ? &sha2_256_compress_ref : &CompressWithNodeSha256);
}
