#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// How a chunk lies in a segment: a header, its bytes, and behind the bytes of a big one the checksums of its blocks
namespace kura::detail
{
    // Magic, length and checksum before the bytes of every chunk
    inline constexpr std::size_t kChunkHeader = 12;

    // An object of one chunk up to this size also travels inside its log record
    // Its answer then waits for one fsync of the log instead of the segment and then the log
    inline constexpr std::size_t kInlineLimit = 64 * 1024;

    // A chunk above kInlineLimit has a checksum for every so many bytes, a small range reads and checks only the blocks it touches
    inline constexpr std::size_t kBlockSize = 16 * 1024;

    // Get what the checksums of the blocks take, zero for a chunk that has none
    std::size_t blocks_size(std::size_t length);

    // Get everything a chunk takes in its segment
    std::size_t chunk_space(std::size_t length);

    // Fill the header and add the checksums of the blocks, the string has room for the header and then the bytes
    // It gives the checksum of the bytes back
    uint32_t seal_chunk(std::string &chunk);

    // Get the checksums of the blocks from what lies behind the bytes of a chunk
    // It is empty when something else lies there, like behind a chunk of an older version
    std::vector<uint32_t> decode_blocks(std::string_view behind, std::size_t length, uint32_t crc);
} // namespace kura::detail
