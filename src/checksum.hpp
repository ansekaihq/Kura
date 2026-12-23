#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

struct evp_md_ctx_st;

namespace kura::detail
{
    // CRC-32C, every chunk and every log record carries one so a flipped bit is found on read
    uint32_t crc32c(std::string_view bytes, uint32_t crc = 0);

    // Get the checksum of two pieces that lie behind each other from the checksum of each, for a file whose first bytes are known last
    uint32_t crc32c_join(uint32_t first, uint32_t second, uint64_t second_size);

    // Joins the checksums of pieces that all have one size, a few lookups for each instead of a pass over as many zeros
    class CrcJoiner
    {
    public:
        explicit CrcJoiner(std::size_t size);

        // Get the checksum of what was joined so far and one more piece behind it
        uint32_t join(uint32_t first, uint32_t second) const;

    private:
        std::array<std::array<uint32_t, 256>, 4> tables_; // What a piece of zeros makes of every byte of a checksum
    };

    // SHA-256 in pieces, it names the content of an object
    // OpenSSL does the work, it uses the SHA instructions of the CPU where they exist
    class Sha256
    {
    public:
        Sha256();

        // Destructor
        ~Sha256();

        Sha256(Sha256 &&other) noexcept;
        Sha256 &operator=(Sha256 &&other) noexcept;

        // Add bytes
        void update(std::string_view bytes);

        // Get the hash, the object can't take more bytes after this
        std::array<uint8_t, 32> finish();

    private:
        evp_md_ctx_st *context_;
    };

    // Get the hex text of bytes
    std::string to_hex(const uint8_t *bytes, std::size_t size);
} // namespace kura::detail
