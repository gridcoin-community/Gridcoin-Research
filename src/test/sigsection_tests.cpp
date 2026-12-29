// Copyright (c) 2026 The Gridcoin developers
// Distributed under the MIT/X11 software license, see the accompanying
// file COPYING or https://opensource.org/licenses/mit-license.php.

#include <consensus/validation.h>
#include <primitives/sigsection.h>
#include <primitives/transaction.h>
#include <script/interpreter.h>
#include <serialize.h>
#include <sigscheme.h>
#include <span.h>
#include <streams.h>
#include <validation.h>
#include <version.h>

#include <boost/test/unit_test.hpp>

#include <initializer_list>
#include <ios>
#include <vector>

namespace {

using Bytes = std::vector<unsigned char>;

//! The bytes a transaction is written as, under the type given.
template <typename Tx>
Bytes Written(const Tx& tx, const int type = SER_NETWORK)
{
    CDataStream stream(type, PROTOCOL_VERSION);
    stream << tx;

    const Span<const unsigned char> written = MakeUCharSpan(stream);

    return Bytes(written.begin(), written.end());
}

//! The transaction a reader makes of the bytes, under the type given. The bytes must be read to the end.
CMutableTransaction Read(const Bytes& bytes, const int type = SER_NETWORK)
{
    CDataStream stream(bytes, type, PROTOCOL_VERSION);
    CMutableTransaction tx;
    stream >> tx;

    BOOST_CHECK(stream.empty());

    return tx;
}

Bytes Filled(const size_t size, const unsigned char first)
{
    Bytes bytes(size);

    for (size_t i = 0; i < size; ++i) {
        bytes[i] = static_cast<unsigned char>(first + i);
    }

    return bytes;
}

TxSignatureEntry EntryOf(const sigscheme::Algorithm algorithm, std::vector<uint32_t> inputs, const unsigned char first)
{
    TxSignatureEntry entry;
    entry.algorithm = algorithm;
    entry.public_key = Filled(sigscheme::GetForm(algorithm).public_key_size, first);
    entry.inputs = std::move(inputs);
    entry.signature = Filled(sigscheme::GetForm(algorithm).signature_size, first + 1);

    return entry;
}

TxShownAddress TwoPartAddress(const unsigned char first)
{
    TxShownTwoPartAddress shown;
    shown.owner_key_id = uint256(Filled(32, first));
    shown.staker_part = uint256(Filled(32, first + 64));

    return TxShownAddress(shown);
}

//! A transaction of the version given with two inputs, one output and no section. A version 2 or 3
//! transaction has an empty list of contracts and a version 1 transaction an empty string.
CMutableTransaction BaseTransaction(const int version)
{
    CMutableTransaction tx;
    tx.nVersion = version;
    tx.nTime = 1798500000;
    tx.vin.emplace_back(uint256(Filled(32, 1)), 0);
    tx.vin.emplace_back(uint256(Filled(32, 2)), 7, CScript() << Filled(71, 3) << Filled(33, 4));
    tx.vout.emplace_back(5 * COIN, CScript() << OP_1 << Filled(32, 5));
    tx.nLockTime = 0;

    return tx;
}

//! A coinbase of the version given: one input that names no output, and one output.
CMutableTransaction Coinbase(const int version)
{
    CMutableTransaction tx;
    tx.nVersion = version;
    tx.nTime = 1798500000;
    tx.vin.resize(1);
    tx.vin[0].prevout.SetNull();
    tx.vin[0].scriptSig = CScript() << 100 << OP_0;
    tx.vout.emplace_back(0, CScript());
    tx.nLockTime = 0;

    return tx;
}

//! A version 3 transaction whose first input is signed for by one hash-based key at one two-part
//! address: the smallest section a payment has.
CMutableTransaction OneKeyOneAddress()
{
    CMutableTransaction tx = BaseTransaction(3);
    tx.sig_section.emplace();
    tx.sig_section->addresses.push_back(TwoPartAddress(10));
    tx.sig_section->entries.push_back(EntryOf(sigscheme::Algorithm::SLH_DSA_SHA2_128S, {0}, 20));

    return tx;
}

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(sigsection_tests)

// A transaction that holds no section is written as it always was, whatever its version number: the
// version, the time, the inputs, the outputs, the lock time, and the contracts or the old string.
BOOST_AUTO_TEST_CASE(a_transaction_without_a_section_is_written_as_before)
{
    for (const int version : {1, 2, 3}) {
        const CMutableTransaction tx = BaseTransaction(version);

        CDataStream expected(SER_NETWORK, PROTOCOL_VERSION);
        expected << tx.nVersion << tx.nTime << tx.vin << tx.vout << tx.nLockTime;

        if (version >= 2) {
            expected << tx.vContracts;
        } else {
            expected << tx.hashBoinc;
        }

        const Bytes bytes = Written(tx);

        const Span<const unsigned char> expected_bytes = MakeUCharSpan(expected);

        BOOST_CHECK_MESSAGE(bytes == Bytes(expected_bytes.begin(), expected_bytes.end()), "version " << version);
        BOOST_CHECK_MESSAGE(Written(CTransaction(tx)) == bytes, "version " << version);
        BOOST_CHECK_MESSAGE(Written(tx, SER_NETWORK | SER_SKIPSIGSECTION) == bytes, "version " << version);

        const CMutableTransaction read = Read(bytes);

        BOOST_CHECK_MESSAGE(!read.sig_section.has_value(), "version " << version);
        BOOST_CHECK_MESSAGE(Written(read) == bytes, "version " << version);
        BOOST_CHECK_MESSAGE(read.GetHash() == tx.GetHash(), "version " << version);
    }
}

// The marker and the flag stand where the count of inputs would be, and the section follows the
// contracts. The sizes are the design's: an entry of a hash-based key with one input is 7,891 bytes, a
// two-part address shown is 65, and a section for one key at one address is 7,958, or 7,960 with the
// two bytes of the marker and the flag.
BOOST_AUTO_TEST_CASE(a_section_is_written_after_the_marker_and_read_back)
{
    const CMutableTransaction tx = OneKeyOneAddress();

    CMutableTransaction base = tx;
    base.sig_section.reset();

    const Bytes base_bytes = Written(base);
    const Bytes bytes = Written(tx);

    BOOST_CHECK_EQUAL(GetSerializeSize(tx.sig_section->entries[0], SER_NETWORK, PROTOCOL_VERSION), 7891U);
    BOOST_CHECK_EQUAL(GetSerializeSize(tx.sig_section->addresses[0], SER_NETWORK, PROTOCOL_VERSION), 65U);
    BOOST_CHECK_EQUAL(GetSerializeSize(*tx.sig_section, SER_NETWORK, PROTOCOL_VERSION), 7958U);
    BOOST_REQUIRE_EQUAL(bytes.size(), base_bytes.size() + 7960U);

    // The version and the time, four bytes each, then the marker and the flag.
    BOOST_CHECK(Bytes(bytes.begin(), bytes.begin() + 8) == Bytes(base_bytes.begin(), base_bytes.begin() + 8));
    BOOST_CHECK_EQUAL(bytes[8], 0x00);
    BOOST_CHECK_EQUAL(bytes[9], 0x01);

    // Then the base part's remaining bytes, unchanged, and the section.
    const Bytes section_bytes = Written(*tx.sig_section);

    BOOST_CHECK(Bytes(bytes.begin() + 10, bytes.begin() + 10 + (base_bytes.size() - 8))
                == Bytes(base_bytes.begin() + 8, base_bytes.end()));
    BOOST_CHECK(Bytes(bytes.end() - 7958, bytes.end()) == section_bytes);

    // The section's own layout: one address of kind 01, one entry of tag 01 with one position, 0.
    BOOST_CHECK_EQUAL(section_bytes[0], 1);    // count of addresses
    BOOST_CHECK_EQUAL(section_bytes[1], 0x01); // kind: two-part
    BOOST_CHECK_EQUAL(section_bytes[66], 1);   // count of entries
    BOOST_CHECK_EQUAL(section_bytes[67], 0x01); // algorithm tag
    BOOST_CHECK_EQUAL(section_bytes[68 + 32], 1); // count of inputs
    BOOST_CHECK_EQUAL(section_bytes[68 + 33], 0); // the position

    const CMutableTransaction read = Read(bytes);

    BOOST_REQUIRE(read.sig_section.has_value());
    BOOST_CHECK(Written(*read.sig_section) == Written(*tx.sig_section));
    BOOST_CHECK(read.vin == tx.vin);
    BOOST_CHECK(read.vout == tx.vout);
    BOOST_CHECK_EQUAL(read.nVersion, 3);
    BOOST_CHECK(Written(read) == bytes);

    const CTransaction final_tx(tx);
    CDataStream stream(bytes, SER_NETWORK, PROTOCOL_VERSION);
    CTransaction final_read;
    stream >> final_read;

    BOOST_CHECK(stream.empty());
    BOOST_CHECK(Written(final_tx) == bytes);
    BOOST_CHECK(final_read.GetHash() == final_tx.GetHash());
    BOOST_REQUIRE(final_read.sig_section.has_value());
    BOOST_CHECK(Written(*final_read.sig_section) == Written(*tx.sig_section));
}

// An entry of a lattice key: 1 + 1,312 + 1 + 1 + 2,420 bytes with one position. A position above 252
// takes three bytes, as any compact size does.
BOOST_AUTO_TEST_CASE(an_entry_has_its_tags_lengths)
{
    const TxSignatureEntry lattice = EntryOf(sigscheme::Algorithm::ML_DSA_44, {0}, 1);

    BOOST_CHECK_EQUAL(GetSerializeSize(lattice, SER_NETWORK, PROTOCOL_VERSION), 1U + 1312U + 1U + 1U + 2420U);

    const TxSignatureEntry three = EntryOf(sigscheme::Algorithm::SLH_DSA_SHA2_128S, {0, 252, 253}, 1);

    BOOST_CHECK_EQUAL(GetSerializeSize(three, SER_NETWORK, PROTOCOL_VERSION), 1U + 32U + 1U + (1U + 1U + 3U) + 7856U);

    CDataStream stream(SER_NETWORK, PROTOCOL_VERSION);
    stream << three << lattice;

    TxSignatureEntry read_three;
    TxSignatureEntry read_lattice;
    stream >> read_three >> read_lattice;

    BOOST_CHECK(stream.empty());
    BOOST_CHECK(Written(read_three) == Written(three));
    BOOST_CHECK(Written(read_lattice) == Written(lattice));
}

// A script address is shown as its script and the arguments it is run with, each with its length.
BOOST_AUTO_TEST_CASE(a_script_address_is_shown_with_its_arguments)
{
    TxShownScriptAddress shown;
    shown.script = CScript() << OP_HASH160 << Filled(20, 1) << OP_EQUAL;
    shown.arguments = {Filled(32, 9), Bytes{}, Bytes{0x01}};

    const TxShownAddress address(shown);

    // The kind, the script with its length, the count of arguments, and each argument with its length.
    BOOST_CHECK_EQUAL(GetSerializeSize(address, SER_NETWORK, PROTOCOL_VERSION),
                      1U + (1U + shown.script.size()) + 1U + (1U + 32U) + 1U + (1U + 1U));

    const Bytes bytes = Written(address);

    BOOST_CHECK_EQUAL(bytes[0], 0x02);

    CDataStream stream(bytes, SER_NETWORK, PROTOCOL_VERSION);
    TxShownAddress read;
    stream >> read;

    BOOST_CHECK(stream.empty());
    BOOST_CHECK(Written(read) == bytes);
    BOOST_REQUIRE(read.Script() != nullptr);
    BOOST_CHECK(read.TwoPart() == nullptr);
    BOOST_CHECK(read.Script()->arguments == shown.arguments);
}

// The transaction's identifier is the hash of every byte it is written as, the section included. Its
// base part is what it is written as without the marker, the flag and the section.
BOOST_AUTO_TEST_CASE(the_identifier_covers_the_section_and_the_base_part_leaves_it_out)
{
    const CMutableTransaction tx = OneKeyOneAddress();

    CMutableTransaction other_signature = tx;
    other_signature.sig_section->entries[0].signature[100] ^= 0x01;

    CMutableTransaction other_address = tx;
    other_address.sig_section->addresses[0] = TwoPartAddress(11);

    CMutableTransaction no_section = tx;
    no_section.sig_section.reset();

    CMutableTransaction empty_section = tx;
    empty_section.sig_section.emplace();

    BOOST_CHECK(other_signature.GetHash() != tx.GetHash());
    BOOST_CHECK(other_address.GetHash() != tx.GetHash());
    BOOST_CHECK(no_section.GetHash() != tx.GetHash());
    BOOST_CHECK(empty_section.GetHash() != tx.GetHash());
    BOOST_CHECK(empty_section.GetHash() != no_section.GetHash());
    BOOST_CHECK(CTransaction(tx).GetHash() == tx.GetHash());

    const int base_type = SER_NETWORK | SER_SKIPSIGSECTION;
    const Bytes base_bytes = Written(no_section);

    BOOST_CHECK(Written(tx, base_type) == base_bytes);
    BOOST_CHECK(Written(other_signature, base_type) == base_bytes);
    BOOST_CHECK(Written(empty_section, base_type) == base_bytes);
    BOOST_CHECK(Written(CTransaction(tx), base_type) == base_bytes);
    BOOST_CHECK_EQUAL(GetSerializeSize(tx, SER_NETWORK, PROTOCOL_VERSION)
                          - GetSerializeSize(tx, base_type, PROTOCOL_VERSION),
                      7960U);

    // The section's size is that difference: the marker and the flag are counted, and a transaction
    // that holds no section has none.
    BOOST_CHECK_EQUAL(GetSigSectionSize(CTransaction(tx)), 7960U);
    BOOST_CHECK_EQUAL(GetSigSectionSize(CTransaction(empty_section)), 4U);
    BOOST_CHECK_EQUAL(GetSigSectionSize(CTransaction(no_section)), 0U);

    // A base part is read as it was written: with no section.
    const CMutableTransaction read = Read(base_bytes, base_type);

    BOOST_CHECK(!read.sig_section.has_value());
    BOOST_CHECK(read.GetHash() == no_section.GetHash());

    // A copy of the base part holds every field but the section: written, it is the transaction under
    // the base part's type. The lock time and a version 1 transaction's old string are among the fields.
    CMutableTransaction locked = tx;
    locked.nLockTime = 7;

    const CMutableTransaction base_copy = CMutableTransaction::BasePartOf(CTransaction(locked));

    BOOST_CHECK(!base_copy.sig_section.has_value());
    BOOST_CHECK(Written(base_copy) == Written(locked, base_type));
    BOOST_CHECK(Written(base_copy) != base_bytes);

    CMutableTransaction first_version = BaseTransaction(1);
    first_version.hashBoinc = "an old string";

    BOOST_CHECK(Written(CMutableTransaction::BasePartOf(CTransaction(first_version))) == Written(first_version));
}

// A version 3 transaction written with the marker holds a section whatever the section contains, an
// empty one included. Whether such a transaction is valid is not the reader's to say.
BOOST_AUTO_TEST_CASE(a_version_3_transaction_with_the_marker_is_read_whatever_its_section_holds)
{
    CMutableTransaction tx = BaseTransaction(3);
    tx.sig_section.emplace();

    const Bytes bytes = Written(tx);
    const CMutableTransaction read = Read(bytes);

    BOOST_CHECK(bytes[8] == 0x00 && bytes[9] == 0x01);
    BOOST_REQUIRE(read.sig_section.has_value());
    BOOST_CHECK(read.sig_section->addresses.empty());
    BOOST_CHECK(read.sig_section->entries.empty());
    BOOST_CHECK(read.vin == tx.vin);
    BOOST_CHECK(Written(read) == bytes);

    // The empty section is two bytes, two counts of zero, after the marker's two.
    BOOST_CHECK_EQUAL(bytes.size(), Written(tx, SER_NETWORK | SER_SKIPSIGSECTION).size() + 4);

    // With no inputs behind the marker either.
    CMutableTransaction no_inputs = BaseTransaction(3);
    no_inputs.vin.clear();
    no_inputs.sig_section.emplace();

    const CMutableTransaction read_no_inputs = Read(Written(no_inputs));

    BOOST_CHECK(read_no_inputs.vin.empty());
    BOOST_CHECK(read_no_inputs.vout == no_inputs.vout);
    BOOST_CHECK(read_no_inputs.sig_section.has_value());
}

// The marker is looked for in a version 3 transaction alone, so a section held by a transaction of
// another version would not be read back. It cannot be written, under either type, and no
// transaction can be made of it.
BOOST_AUTO_TEST_CASE(a_section_in_a_transaction_of_another_version_cannot_be_written)
{
    for (const int version : {-1, 0, 1, 2, 4}) {
        CMutableTransaction tx = BaseTransaction(version);
        tx.sig_section.emplace();

        CDataStream stream(SER_NETWORK, PROTOCOL_VERSION);
        CDataStream base_stream(SER_NETWORK | SER_SKIPSIGSECTION, PROTOCOL_VERSION);

        BOOST_CHECK_THROW(stream << tx, std::ios_base::failure);
        BOOST_CHECK_THROW(base_stream << tx, std::ios_base::failure);
        BOOST_CHECK_THROW(tx.GetHash(), std::ios_base::failure);
        BOOST_CHECK_THROW(CTransaction{tx}, std::ios_base::failure);

        tx.sig_section.reset();

        BOOST_CHECK_NO_THROW(stream << tx);
    }
}

// A transaction with no inputs is invalid, and it is read as before: what follows the empty count of
// inputs is its count of outputs. That holds for every count in a transaction of version 1, 2 or 4,
// whose bytes are read exactly as they always were. In a version 3 transaction a count of exactly one
// output is the flag.
BOOST_AUTO_TEST_CASE(a_transaction_with_no_inputs_is_read_as_before)
{
    for (const int version : {1, 2, 3, 4}) {
        for (const size_t outputs : {0U, 1U, 2U, 3U, 253U}) {
            if (version == 3 && outputs == 1) {
                continue;
            }

            CMutableTransaction tx = BaseTransaction(version);
            tx.vin.clear();
            tx.vout.assign(outputs, CTxOut(COIN, CScript() << OP_TRUE));

            const Bytes bytes = Written(tx);

            BOOST_CHECK_EQUAL(bytes[8], 0x00);

            const CMutableTransaction read = Read(bytes);

            BOOST_CHECK_MESSAGE(read.vin.empty(), "version " << version << ", " << outputs << " outputs");
            BOOST_CHECK_MESSAGE(read.vout == tx.vout, "version " << version << ", " << outputs << " outputs");
            BOOST_CHECK_MESSAGE(!read.sig_section.has_value(), "version " << version << ", " << outputs << " outputs");
            BOOST_CHECK_MESSAGE(Written(read) == bytes, "version " << version << ", " << outputs << " outputs");
            BOOST_CHECK_MESSAGE(read.GetHash() == tx.GetHash(), "version " << version << ", " << outputs << " outputs");
        }
    }

    // Version 3, no inputs and one output: the same two bytes as the marker and the flag. The reader
    // takes them for those, so what follows is not read as the output it was written as. Read as a
    // base part, it is.
    CMutableTransaction one_output = BaseTransaction(3);
    one_output.vin.clear();

    const Bytes bytes = Written(one_output);

    BOOST_CHECK_EQUAL(bytes[8], 0x00);
    BOOST_CHECK_EQUAL(bytes[9], 0x01);

    bool read_as_written = false;

    try {
        CDataStream stream(bytes, SER_NETWORK, PROTOCOL_VERSION);
        CMutableTransaction read;
        stream >> read;
        read_as_written = stream.empty() && !read.sig_section.has_value() && read.vout == one_output.vout;
    } catch (const std::ios_base::failure&) {
    }

    BOOST_CHECK(!read_as_written);

    const CMutableTransaction read_base = Read(bytes, SER_NETWORK | SER_SKIPSIGSECTION);

    BOOST_CHECK(read_base.vin.empty());
    BOOST_CHECK(read_base.vout == one_output.vout);
    BOOST_CHECK(!read_base.sig_section.has_value());

    // The bytes of a version 3 transaction with the marker, given another version number, are a
    // transaction with no inputs and one output, or no transaction at all: never one with a section.
    // Whether the rest of the bytes can be read that way or not, no section comes of them.
    for (const int version : {1, 2, 4}) {
        Bytes other = Written(OneKeyOneAddress());
        other[0] = static_cast<unsigned char>(version);

        CDataStream stream(other, SER_NETWORK, PROTOCOL_VERSION);
        CMutableTransaction read;
        bool read_whole = true;

        try {
            stream >> read;
        } catch (const std::ios_base::failure&) {
            read_whole = false;
        }

        BOOST_CHECK_MESSAGE(!read.sig_section.has_value(), "version " << version);
        BOOST_CHECK_MESSAGE(read.vin.empty(), "version " << version);

        if (read_whole) {
            BOOST_CHECK_MESSAGE(read.vout.size() == 1, "version " << version);
        }
    }

    // What a release that does not know the marker makes of a version 3 transaction written with it is the
    // reading of a base part: no inputs, and so no transaction it takes, if it can read the rest at all.
    {
        CDataStream stream(Written(OneKeyOneAddress()), SER_NETWORK | SER_SKIPSIGSECTION, PROTOCOL_VERSION);
        CMutableTransaction read;
        bool refused = false;

        try {
            stream >> read;

            CValidationState state;

            refused = read.vin.empty() && !CheckTransaction(CTransaction(read), state);
        } catch (const std::ios_base::failure&) {
            refused = true;
        }

        BOOST_CHECK(refused);
        BOOST_CHECK(!read.sig_section.has_value());
    }
}

// A reader leaves nothing in the object it reads into of what the object held before.
BOOST_AUTO_TEST_CASE(a_read_replaces_all_that_the_object_held)
{
    // A section, where the transaction read has none.
    {
        CMutableTransaction used = OneKeyOneAddress();
        const CMutableTransaction plain = BaseTransaction(2);
        CDataStream stream(Written(plain), SER_NETWORK, PROTOCOL_VERSION);

        stream >> used;

        BOOST_CHECK(!used.sig_section.has_value());
        BOOST_CHECK(Written(used) == Written(plain));
    }

    // Outputs, where a version 3 transaction with no inputs is read output by output.
    {
        CMutableTransaction no_inputs = BaseTransaction(3);
        no_inputs.vin.clear();
        no_inputs.vout.assign(2, CTxOut(COIN, CScript() << OP_TRUE));

        CMutableTransaction used = BaseTransaction(3);
        used.vout.assign(3, CTxOut(2 * COIN, CScript() << OP_FALSE));

        CDataStream stream(Written(no_inputs), SER_NETWORK, PROTOCOL_VERSION);

        stream >> used;

        BOOST_CHECK(used.vin.empty());
        BOOST_CHECK(used.vout == no_inputs.vout);
    }

    // An entry's positions.
    {
        TxSignatureEntry used = EntryOf(sigscheme::Algorithm::SLH_DSA_SHA2_128S, {5, 6, 7}, 1);
        const TxSignatureEntry one = EntryOf(sigscheme::Algorithm::SLH_DSA_SHA2_128S, {0}, 2);
        CDataStream stream(Written(one), SER_NETWORK, PROTOCOL_VERSION);

        stream >> used;

        BOOST_CHECK(used.inputs == std::vector<uint32_t>{0});
        BOOST_CHECK(Written(used) == Written(one));
    }
}

// A count that is not in its shortest form is refused wherever the section has one, by the reader of
// compact sizes that every count goes through.
BOOST_AUTO_TEST_CASE(a_count_that_is_not_in_its_shortest_form_is_refused)
{
    const TxSignatureEntry entry = EntryOf(sigscheme::Algorithm::SLH_DSA_SHA2_128S, {5}, 1);
    Bytes bytes = Written(entry);

    // The position, one byte at 1 + 32 + 1, written in three: fd 05 00.
    BOOST_REQUIRE_EQUAL(bytes[34], 5);
    bytes[34] = 0xfd;
    bytes.insert(bytes.begin() + 35, {0x05, 0x00});

    CDataStream stream(bytes, SER_NETWORK, PROTOCOL_VERSION);
    TxSignatureEntry read;

    BOOST_CHECK_THROW(stream >> read, std::ios_base::failure);

    // The count of addresses of an empty section, one byte, written in three.
    CDataStream section_stream(Bytes{0xfd, 0x00, 0x00, 0x00}, SER_NETWORK, PROTOCOL_VERSION);
    TxSignatureSection section;

    BOOST_CHECK_THROW(section_stream >> section, std::ios_base::failure);
}

// A kind of address and an algorithm tag each fix the lengths that follow them, so a reader cannot go
// on past one it does not know. The elliptic-curve scheme's tag is one of those: its signatures stay
// in input scripts.
BOOST_AUTO_TEST_CASE(an_unknown_kind_of_address_or_algorithm_tag_is_refused)
{
    for (const unsigned char kind : {0x00, 0x03, 0xff}) {
        Bytes bytes = Written(TwoPartAddress(1));
        bytes[0] = kind;

        CDataStream stream(bytes, SER_NETWORK, PROTOCOL_VERSION);
        TxShownAddress read;

        BOOST_CHECK_THROW(stream >> read, std::ios_base::failure);
    }

    for (const unsigned char tag : {0x00, 0x03, 0xff}) {
        Bytes bytes = Written(EntryOf(sigscheme::Algorithm::SLH_DSA_SHA2_128S, {0}, 1));
        bytes[0] = tag;

        CDataStream stream(bytes, SER_NETWORK, PROTOCOL_VERSION);
        TxSignatureEntry read;

        BOOST_CHECK_THROW(stream >> read, std::ios_base::failure);
    }

    // The two known kinds and the two known tags are read.
    for (const sigscheme::Algorithm algorithm : {sigscheme::Algorithm::SLH_DSA_SHA2_128S, sigscheme::Algorithm::ML_DSA_44}) {
        const TxSignatureEntry entry = EntryOf(algorithm, {0}, 1);

        CDataStream stream(Written(entry), SER_NETWORK, PROTOCOL_VERSION);
        TxSignatureEntry read;
        stream >> read;

        BOOST_CHECK(Written(read) == Written(entry));
    }
}

// A key and a signature are written with no length, so an entry that holds one of another length than
// its tag fixes cannot be written, and no transaction can be made of it.
BOOST_AUTO_TEST_CASE(an_entry_not_of_its_tags_lengths_cannot_be_written)
{
    for (const int which : {0, 1, 2, 3, 4}) {
        TxSignatureEntry entry = EntryOf(sigscheme::Algorithm::SLH_DSA_SHA2_128S, {0}, 1);

        switch (which) {
            case 0: entry.public_key.pop_back(); break;
            case 1: entry.public_key.push_back(0); break;
            case 2: entry.signature.pop_back(); break;
            case 3: entry.signature.push_back(0); break;
            case 4: entry.algorithm = sigscheme::Algorithm::ECDSA_SECP256K1; break;
        }

        CDataStream stream(SER_NETWORK, PROTOCOL_VERSION);

        BOOST_CHECK_THROW(stream << entry, std::ios_base::failure);

        CMutableTransaction tx = OneKeyOneAddress();
        tx.sig_section->entries[0] = entry;

        BOOST_CHECK_THROW(CTransaction{tx}, std::ios_base::failure);
    }

    // A lattice key's lengths under the hash-based tag.
    TxSignatureEntry mixed = EntryOf(sigscheme::Algorithm::ML_DSA_44, {0}, 1);
    mixed.algorithm = sigscheme::Algorithm::SLH_DSA_SHA2_128S;

    CDataStream stream(SER_NETWORK, PROTOCOL_VERSION);

    BOOST_CHECK_THROW(stream << mixed, std::ios_base::failure);

    // Keys of the two post-quantum algorithms sign an entry. The elliptic-curve scheme's do not, and
    // neither does a value that names no algorithm.
    BOOST_CHECK(TxSignatureEntry::HasEntryForm(sigscheme::Algorithm::SLH_DSA_SHA2_128S));
    BOOST_CHECK(TxSignatureEntry::HasEntryForm(sigscheme::Algorithm::ML_DSA_44));
    BOOST_CHECK(!TxSignatureEntry::HasEntryForm(sigscheme::Algorithm::ECDSA_SECP256K1));
    BOOST_CHECK(!TxSignatureEntry::HasEntryForm(static_cast<sigscheme::Algorithm>(0x7f)));
}

// A copy and a moved transaction keep the section and the identifier.
BOOST_AUTO_TEST_CASE(a_copy_keeps_the_section)
{
    const CTransaction tx(OneKeyOneAddress());
    const CTransaction copy(tx);
    CTransaction assigned;
    assigned = tx;
    CTransaction moved_from(tx);
    const CTransaction moved(std::move(moved_from));
    const CMutableTransaction mutable_copy(tx);

    for (const CTransaction* other : std::initializer_list<const CTransaction*>{&copy, &assigned, &moved}) {
        BOOST_REQUIRE(other->sig_section.has_value());
        BOOST_CHECK(Written(*other->sig_section) == Written(*tx.sig_section));
        BOOST_CHECK(other->GetHash() == tx.GetHash());
    }

    BOOST_REQUIRE(mutable_copy.sig_section.has_value());
    BOOST_CHECK(mutable_copy.GetHash() == tx.GetHash());
}

// A signature in an input's script is over the base part: the hash it signs is the same with a
// section, with another section and with none.
BOOST_AUTO_TEST_CASE(the_hash_an_input_script_signs_leaves_the_section_out)
{
    const CMutableTransaction with_section = OneKeyOneAddress();

    CMutableTransaction other_section = with_section;
    other_section.sig_section->entries[0].signature[0] ^= 0x01;

    CMutableTransaction no_section = with_section;
    no_section.sig_section.reset();

    const CScript script_code = CScript() << OP_DUP << OP_HASH160 << Filled(20, 1) << OP_EQUALVERIFY << OP_CHECKSIG;

    for (const int hash_type : std::initializer_list<int>{SIGHASH_ALL, SIGHASH_NONE, SIGHASH_SINGLE,
                                                          SIGHASH_ALL | SIGHASH_ANYONECANPAY}) {
        const uint256 expected = SignatureHash(script_code, CTransaction(no_section), 1, hash_type);

        BOOST_CHECK_MESSAGE(SignatureHash(script_code, CTransaction(with_section), 1, hash_type) == expected,
                            "hash type " << hash_type);
        BOOST_CHECK_MESSAGE(SignatureHash(script_code, CTransaction(other_section), 1, hash_type) == expected,
                            "hash type " << hash_type);
    }
}

// Below block version 16 a transaction written with a signature section is refused, whatever the
// section holds, and every other transaction is judged as before, a version 3 or 4 transaction
// included, and a coinbase. In a block the refusal scores 10, as a transaction with no inputs does,
// which is what a release that does not know the marker reads the same bytes as.
BOOST_AUTO_TEST_CASE(below_version_16_a_section_is_refused_and_nothing_else_changes)
{
    for (const int version : {-1, 0, 1, 2, 3, 4, 5}) {
        CValidationState state;

        BOOST_CHECK_MESSAGE(CheckTransactionForm(CTransaction(BaseTransaction(version)), state, false),
                            "version " << version);
        BOOST_CHECK_MESSAGE(state.IsValid(), "version " << version);
    }

    CMutableTransaction empty_section = BaseTransaction(3);
    empty_section.sig_section.emplace();

    for (const CMutableTransaction& tx : {OneKeyOneAddress(), empty_section}) {
        CValidationState state;
        int score = 0;

        BOOST_CHECK(!CheckTransactionForm(CTransaction(tx), state, false));
        BOOST_CHECK(state.IsInvalid(score));
        BOOST_CHECK_EQUAL(score, 10);
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-sigsection-early");
    }

    // A coinbase is a transaction like another to this rule.
    {
        CValidationState state;

        BOOST_CHECK(CheckTransactionForm(CTransaction(Coinbase(2)), state, false));
        BOOST_CHECK(CheckTransactionForm(CTransaction(Coinbase(3)), state, false));
        BOOST_CHECK(state.IsValid());
    }

    {
        CMutableTransaction coinbase = Coinbase(3);
        coinbase.sig_section.emplace();

        CValidationState state;

        BOOST_CHECK(!CheckTransactionForm(CTransaction(coinbase), state, false));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-sigsection-early");
    }
}

// From block version 16 a transaction's version is 1, 2 or 3, and it is written with a section
// exactly when its version is 3.
BOOST_AUTO_TEST_CASE(from_version_16_a_section_goes_with_version_3_and_no_version_is_above_it)
{
    for (const int version : {1, 2}) {
        CValidationState state;

        BOOST_CHECK_MESSAGE(CheckTransactionForm(CTransaction(BaseTransaction(version)), state, true),
                            "version " << version);
    }

    for (const int version : {-1, 0, 4, 5}) {
        CValidationState state;
        int score = 0;

        BOOST_CHECK_MESSAGE(!CheckTransactionForm(CTransaction(BaseTransaction(version)), state, true),
                            "version " << version);
        BOOST_CHECK_MESSAGE(state.IsInvalid(score) && score == 100, "version " << version);
        BOOST_CHECK_MESSAGE(state.GetRejectReason() == "bad-txns-version", "version " << version);
    }

    {
        CValidationState state;
        int score = 0;

        BOOST_CHECK(!CheckTransactionForm(CTransaction(BaseTransaction(3)), state, true));
        BOOST_CHECK(state.IsInvalid(score) && score == 100);
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-sigsection-missing");
    }

    {
        CValidationState state;

        BOOST_CHECK(CheckTransactionForm(CTransaction(OneKeyOneAddress()), state, true));
        BOOST_CHECK(state.IsValid());
    }

    // A coinbase spends no coin, so nothing would judge a section it held: it holds none. Without one it
    // is version 1 or 2 like any transaction that spends no coin of a new shape.
    {
        CValidationState state;

        BOOST_CHECK(CheckTransactionForm(CTransaction(Coinbase(2)), state, true));
        BOOST_CHECK(state.IsValid());
    }

    {
        CMutableTransaction coinbase = Coinbase(3);
        coinbase.sig_section.emplace();

        CValidationState state;
        int score = 0;

        BOOST_REQUIRE(CTransaction(coinbase).IsCoinBase());
        BOOST_CHECK(!CheckTransactionForm(CTransaction(coinbase), state, true));
        BOOST_CHECK(state.IsInvalid(score) && score == 100);
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-cb-sigsection");
    }

    {
        CValidationState state;

        BOOST_CHECK(!CheckTransactionForm(CTransaction(Coinbase(3)), state, true));
        BOOST_CHECK_EQUAL(state.GetRejectReason(), "bad-txns-sigsection-missing");
    }
}

BOOST_AUTO_TEST_SUITE_END()
