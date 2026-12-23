#include "checksum.hpp"
#include "chunk.hpp"
#include "support.hpp"

using kura::detail::crc32c;
using kura::detail::Sha256;
using kura::detail::to_hex;

namespace
{
    std::string sha(std::string_view bytes, std::size_t piece = SIZE_MAX)
    {
        Sha256 hash;

        for (std::size_t start = 0; start < bytes.size(); start += piece)
        {
            hash.update(bytes.substr(start, piece));
        }

        auto digest = hash.finish();

        return to_hex(digest.data(), digest.size());
    }
} // namespace

KURA_TEST(crc32c_matches_the_standard)
{
    KURA_CHECK(crc32c("123456789") == 0xe3069283);
    KURA_CHECK(crc32c("") == 0);

    std::string bytes = kura::test::pattern(10007, 3);

    // Pieces chain to the same result, and a flipped bit changes it
    KURA_CHECK(crc32c(std::string_view(bytes).substr(500), crc32c(std::string_view(bytes).substr(0, 500))) == crc32c(bytes));

    std::string flipped = bytes;
    flipped[777] ^= 1;
    KURA_CHECK(crc32c(flipped) != crc32c(bytes));
}

KURA_TEST(checksums_of_two_pieces_join)
{
    std::string bytes = kura::test::pattern(200003, 4);

    // The first piece can come last, like the header of a file that counts what is behind it
    for (std::size_t split : {0u, 1u, 32u, 65536u, 70000u, 200002u, 200003u})
    {
        std::string_view first = std::string_view(bytes).substr(0, split);
        std::string_view second = std::string_view(bytes).substr(split);

        KURA_CHECK(kura::detail::crc32c_join(crc32c(first), crc32c(second), second.size()) == crc32c(bytes));
    }

    // Many pieces of one size, from nothing on
    kura::detail::CrcJoiner joiner(1000);
    uint32_t joined = 0;

    for (std::size_t offset = 0; offset < 200000; offset += 1000)
    {
        joined = joiner.join(joined, crc32c(std::string_view(bytes).substr(offset, 1000)));
        KURA_CHECK(joined == crc32c(std::string_view(bytes).substr(0, offset + 1000)));
    }
}

KURA_TEST(a_sealed_chunk_has_the_checksum_of_its_bytes)
{
    using namespace kura::detail;

    for (std::size_t length : {std::size_t(1), kInlineLimit, kInlineLimit + 1, 5 * kBlockSize, 1024 * std::size_t(1024) + 7})
    {
        std::string bytes = kura::test::pattern(length, 6);
        std::string chunk = std::string(kChunkHeader, '\0') + bytes;
        uint32_t crc = seal_chunk(chunk);

        KURA_CHECK(crc == crc32c(bytes) && chunk.size() == chunk_space(length) && chunk.substr(kChunkHeader, length) == bytes);

        std::string behind = chunk.substr(kChunkHeader + length);
        auto blocks = decode_blocks(behind, length, crc);

        KURA_CHECK(blocks.size() == (length > kInlineLimit ? (length + kBlockSize - 1) / kBlockSize : 0));

        for (std::size_t block = 0; block < blocks.size(); block++)
        {
            KURA_CHECK(blocks[block] == crc32c(std::string_view(bytes).substr(block * kBlockSize, kBlockSize)));
        }

        // They count only for the chunk they were made for, and only whole
        KURA_CHECK(decode_blocks(behind, length, crc + 1).empty());
        KURA_CHECK(decode_blocks(std::string(behind.size(), '\0'), length, crc).empty());
        KURA_CHECK(decode_blocks(std::string_view(behind).substr(0, behind.size() / 2), length, crc).empty());
    }
}

KURA_TEST(sha256_matches_the_standard)
{
    KURA_CHECK(sha("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    KURA_CHECK(sha("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    KURA_CHECK(sha("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    KURA_CHECK(sha(std::string(1000000, 'a')) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

    std::string bytes = kura::test::pattern(100003, 9);

    for (std::size_t piece : {1u, 63u, 64u, 65u, 4096u})
    {
        KURA_CHECK(sha(bytes, piece) == sha(bytes));
    }
}
