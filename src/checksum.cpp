#include "checksum.hpp"

#include <cstring>

/**
 * Usings
 */
using kakuhou::detail::Sha256;

/**
 * Constants
 */
constexpr uint32_t kCastagnoli = 0x82f63b78;

constexpr std::array<uint32_t, 64> kRounds = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
    0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
    0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
    0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
    0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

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

    constexpr uint32_t rotate(uint32_t value, int bits)
    {
        return (value >> bits) | (value << (32 - bits));
    }
} // namespace

/**
 * CRC-32C
 */
uint32_t kakuhou::detail::crc32c(std::string_view bytes, uint32_t crc)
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

Sha256::Sha256() : state_{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}
{
}

/**
 * Add bytes
 */
void Sha256::update(std::string_view bytes)
{
    const auto *data = reinterpret_cast<const uint8_t *>(bytes.data());
    std::size_t size = bytes.size();

    length_ += size;

    if (buffered_ > 0)
    {
        std::size_t taken = std::min(size, buffer_.size() - buffered_);

        std::memcpy(buffer_.data() + buffered_, data, taken);
        buffered_ += taken;
        data += taken;
        size -= taken;

        if (buffered_ < buffer_.size())
        {
            return;
        }

        block(buffer_.data());
        buffered_ = 0;
    }

    while (size >= 64)
    {
        block(data);
        data += 64;
        size -= 64;
    }

    std::memcpy(buffer_.data(), data, size);
    buffered_ = size;
}

/**
 * Get the hash
 */
std::array<uint8_t, 32> Sha256::finish()
{
    uint64_t bits = length_ * 8;
    std::array<uint8_t, 72> tail{};
    std::size_t padding = (buffered_ < 56 ? 56 : 120) - buffered_;

    tail[0] = 0x80;

    for (int index = 0; index < 8; index++)
    {
        tail[padding + index] = static_cast<uint8_t>(bits >> (56 - index * 8));
    }

    update(std::string_view(reinterpret_cast<const char *>(tail.data()), padding + 8));

    std::array<uint8_t, 32> hash{};

    for (std::size_t word = 0; word < 8; word++)
    {
        for (std::size_t index = 0; index < 4; index++)
        {
            hash[word * 4 + index] = static_cast<uint8_t>(state_[word] >> (24 - index * 8));
        }
    }

    return hash;
}

void Sha256::block(const uint8_t *data)
{
    std::array<uint32_t, 64> words{};

    for (std::size_t index = 0; index < 16; index++)
    {
        words[index] = static_cast<uint32_t>(data[index * 4]) << 24 | static_cast<uint32_t>(data[index * 4 + 1]) << 16 |
                       static_cast<uint32_t>(data[index * 4 + 2]) << 8 | data[index * 4 + 3];
    }

    for (std::size_t index = 16; index < 64; index++)
    {
        uint32_t low = rotate(words[index - 15], 7) ^ rotate(words[index - 15], 18) ^ (words[index - 15] >> 3);
        uint32_t high = rotate(words[index - 2], 17) ^ rotate(words[index - 2], 19) ^ (words[index - 2] >> 10);

        words[index] = words[index - 16] + low + words[index - 7] + high;
    }

    auto [a, b, c, d, e, f, g, h] = state_;

    for (std::size_t index = 0; index < 64; index++)
    {
        uint32_t big = rotate(e, 6) ^ rotate(e, 11) ^ rotate(e, 25);
        uint32_t choice = (e & f) ^ (~e & g);
        uint32_t first = h + big + choice + kRounds[index] + words[index];
        uint32_t small = rotate(a, 2) ^ rotate(a, 13) ^ rotate(a, 22);
        uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
        uint32_t second = small + majority;

        h = g;
        g = f;
        f = e;
        e = d + first;
        d = c;
        c = b;
        b = a;
        a = first + second;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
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
