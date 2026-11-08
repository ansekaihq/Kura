#include "checksum.hpp"
#include "support.hpp"

using kakuhou::detail::crc32c;
using kakuhou::detail::Sha256;
using kakuhou::detail::to_hex;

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

KAKUHOU_TEST(crc32c_matches_the_standard)
{
    KAKUHOU_CHECK(crc32c("123456789") == 0xe3069283);
    KAKUHOU_CHECK(crc32c("") == 0);

    std::string bytes = kakuhou::test::pattern(10007, 3);

    // Pieces chain to the same result, and a flipped bit changes it
    KAKUHOU_CHECK(crc32c(std::string_view(bytes).substr(500), crc32c(std::string_view(bytes).substr(0, 500))) == crc32c(bytes));

    std::string flipped = bytes;
    flipped[777] ^= 1;
    KAKUHOU_CHECK(crc32c(flipped) != crc32c(bytes));
}

KAKUHOU_TEST(sha256_matches_the_standard)
{
    KAKUHOU_CHECK(sha("") == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    KAKUHOU_CHECK(sha("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    KAKUHOU_CHECK(sha("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    KAKUHOU_CHECK(sha(std::string(1000000, 'a')) == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

    std::string bytes = kakuhou::test::pattern(100003, 9);

    for (std::size_t piece : {1u, 63u, 64u, 65u, 4096u})
    {
        KAKUHOU_CHECK(sha(bytes, piece) == sha(bytes));
    }
}
