#pragma once

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace kura::detail
{
    // Little endian on the disk, the same file opens on any machine
    class Encoder
    {
    public:
        void u8(uint8_t value)
        {
            bytes_.push_back(static_cast<char>(value));
        }

        void u32(uint32_t value)
        {
            for (int shift = 0; shift < 32; shift += 8)
            {
                bytes_.push_back(static_cast<char>(value >> shift));
            }
        }

        void u64(uint64_t value)
        {
            for (int shift = 0; shift < 64; shift += 8)
            {
                bytes_.push_back(static_cast<char>(value >> shift));
            }
        }

        void text(std::string_view value)
        {
            u32(static_cast<uint32_t>(value.size()));
            bytes_.append(value);
        }

        std::string &bytes()
        {
            return bytes_;
        }

    private:
        std::string bytes_;
    };

    // Reads what Encoder wrote, a short or broken buffer makes ok() false instead of reading past the end
    class Decoder
    {
    public:
        explicit Decoder(std::string_view bytes) : bytes_(bytes)
        {
        }

        uint8_t u8()
        {
            return static_cast<uint8_t>(take(1, 0));
        }

        uint32_t u32()
        {
            return static_cast<uint32_t>(take(4, 0));
        }

        uint64_t u64()
        {
            return take(8, 0);
        }

        std::string text()
        {
            return std::string(view());
        }

        // Get a text without a copy, it points into the buffer
        std::string_view view()
        {
            uint32_t size = u32();

            if (!ok_ || bytes_.size() - position_ < size)
            {
                ok_ = false;
                return {};
            }

            std::string_view value = bytes_.substr(position_, size);

            position_ += size;

            return value;
        }

        bool ok() const
        {
            return ok_;
        }

        bool done() const
        {
            return position_ == bytes_.size();
        }

    private:
        uint64_t take(std::size_t size, uint64_t fallback)
        {
            if (!ok_ || bytes_.size() - position_ < size)
            {
                ok_ = false;
                return fallback;
            }

            uint64_t value = 0;

            for (std::size_t index = 0; index < size; index++)
            {
                value |= static_cast<uint64_t>(static_cast<uint8_t>(bytes_[position_ + index])) << (index * 8);
            }

            position_ += size;

            return value;
        }

        std::string_view bytes_;
        std::size_t position_ = 0;
        bool ok_ = true;
    };
} // namespace kura::detail
