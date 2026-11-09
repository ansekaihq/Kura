#include "checksum.hpp"

#include <openssl/evp.h>

#if defined(__x86_64__)
#include <nmmintrin.h>
#endif

#include <cstring>
#include <new>
#include <utility>

/**
 * Usings
 */
using kakuhou::detail::Sha256;

/**
 * Constants
 */
constexpr uint32_t kCastagnoli = 0x82f63b78;


namespace
{
    // Eight tables, so a loop step takes eight bytes instead of one
    constexpr std::array<std::array<uint32_t, 256>, 8> make_tables()
    {
        std::array<std::array<uint32_t, 256>, 8> tables{};

        for (uint32_t value = 0; value < 256; value++)
        {
            uint32_t crc = value;

            for (int bit = 0; bit < 8; bit++)
            {
                crc = (crc & 1) != 0 ? (crc >> 1) ^ kCastagnoli : crc >> 1;
            }

            tables[0][value] = crc;
        }

        for (std::size_t table = 1; table < 8; table++)
        {
            for (uint32_t value = 0; value < 256; value++)
            {
                tables[table][value] = (tables[table - 1][value] >> 8) ^ tables[0][tables[table - 1][value] & 0xff];
            }
        }

        return tables;
    }

    constexpr auto kTables = make_tables();

    uint32_t crc32c_tables(std::string_view bytes, uint32_t crc)
    {
        const auto *data = reinterpret_cast<const uint8_t *>(bytes.data());
        std::size_t size = bytes.size();

        crc = ~crc;

        while (size >= 8)
        {
            uint64_t word = 0;

            std::memcpy(&word, data, 8);
            word ^= crc;

            crc = kTables[7][word & 0xff] ^ kTables[6][(word >> 8) & 0xff] ^ kTables[5][(word >> 16) & 0xff] ^ kTables[4][(word >> 24) & 0xff] ^
                  kTables[3][(word >> 32) & 0xff] ^ kTables[2][(word >> 40) & 0xff] ^ kTables[1][(word >> 48) & 0xff] ^ kTables[0][word >> 56];

            data += 8;
            size -= 8;
        }

        while (size-- > 0)
        {
            crc = (crc >> 8) ^ kTables[0][(crc ^ *data++) & 0xff];
        }

        return ~crc;
    }

#if defined(__x86_64__)
    __attribute__((target("sse4.2"))) uint32_t crc32c_hardware(std::string_view bytes, uint32_t crc)
    {
        const auto *data = reinterpret_cast<const uint8_t *>(bytes.data());
        std::size_t size = bytes.size();
        uint64_t value = ~crc;

        while (size >= 8)
        {
            uint64_t word = 0;

            std::memcpy(&word, data, 8);
            value = _mm_crc32_u64(value, word);
            data += 8;
            size -= 8;
        }

        uint32_t small = static_cast<uint32_t>(value);

        while (size-- > 0)
        {
            small = _mm_crc32_u8(small, *data++);
        }

        return ~small;
    }
#endif
} // namespace

/**
 * CRC-32C
 */
uint32_t kakuhou::detail::crc32c(std::string_view bytes, uint32_t crc)
{
#if defined(__x86_64__)
    // The CPU has an instruction for exactly this polynomial, it is several times faster than the tables
    static const bool hardware = __builtin_cpu_supports("sse4.2");

    if (hardware)
    {
        return crc32c_hardware(bytes, crc);
    }
#endif

    return crc32c_tables(bytes, crc);
}

Sha256::Sha256() : context_(EVP_MD_CTX_new())
{
    if (context_ == nullptr || EVP_DigestInit_ex(context_, EVP_sha256(), nullptr) != 1)
    {
        throw std::bad_alloc();
    }
}

Sha256::~Sha256()
{
    EVP_MD_CTX_free(context_);
}

Sha256::Sha256(Sha256 &&other) noexcept : context_(std::exchange(other.context_, nullptr))
{
}

Sha256 &Sha256::operator=(Sha256 &&other) noexcept
{
    std::swap(context_, other.context_);

    return *this;
}

/**
 * Add bytes
 */
void Sha256::update(std::string_view bytes)
{
    EVP_DigestUpdate(context_, bytes.data(), bytes.size());
}

/**
 * Get the hash
 */
std::array<uint8_t, 32> Sha256::finish()
{
    std::array<uint8_t, 32> hash{};
    unsigned int size = 0;

    EVP_DigestFinal_ex(context_, hash.data(), &size);

    return hash;
}

/**
 * Get the hex text of bytes
 */
std::string kakuhou::detail::to_hex(const uint8_t *bytes, std::size_t size)
{
    constexpr std::string_view kDigits = "0123456789abcdef";
    std::string text;

    text.reserve(size * 2);

    for (std::size_t index = 0; index < size; index++)
    {
        text.push_back(kDigits[bytes[index] >> 4]);
        text.push_back(kDigits[bytes[index] & 0xf]);
    }

    return text;
}
