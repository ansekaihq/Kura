#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

struct evp_md_ctx_st;

namespace kakuhou::detail
{
    // CRC-32C, every chunk and every log record carries one so a flipped bit is found on read
    uint32_t crc32c(std::string_view bytes, uint32_t crc = 0);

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
} // namespace kakuhou::detail
