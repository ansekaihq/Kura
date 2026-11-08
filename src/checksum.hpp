#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace kakuhou::detail
{
    // CRC-32C, every chunk and every log record carries one so a flipped bit is found on read
    uint32_t crc32c(std::string_view bytes, uint32_t crc = 0);

    // SHA-256 in pieces, it names the content of an object
    class Sha256
    {
    public:
        Sha256();

        // Add bytes
        void update(std::string_view bytes);

        // Get the hash, the object can't take more bytes after this
        std::array<uint8_t, 32> finish();

    private:
        void block(const uint8_t *data);

        std::array<uint32_t, 8> state_;
        std::array<uint8_t, 64> buffer_{};
        std::size_t buffered_ = 0;
        uint64_t length_ = 0;
    };

    // Get the hex text of bytes
    std::string to_hex(const uint8_t *bytes, std::size_t size);
} // namespace kakuhou::detail
