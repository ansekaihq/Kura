#include "chunk.hpp"

#include "checksum.hpp"
#include "encoding.hpp"

#include <algorithm>

/**
 * Usings
 */
using kura::detail::CrcJoiner;
using kura::detail::Decoder;
using kura::detail::Encoder;

/**
 * Constants
 */
constexpr uint32_t kChunkMagic = 0x3148484b;  // KHH1
constexpr uint32_t kBlocksMagic = 0x4248484b; // KHHB
constexpr std::size_t kBlocksFrame = 8;       // Magic before the checksums, a checksum of all of it after them

/**
 * Get what the checksums of the blocks take
 */
std::size_t kura::detail::blocks_size(std::size_t length)
{
    return length <= kInlineLimit ? 0 : kBlocksFrame + (length + kBlockSize - 1) / kBlockSize * sizeof(uint32_t);
}

/**
 * Get everything a chunk takes
 */
std::size_t kura::detail::chunk_space(std::size_t length)
{
    return kChunkHeader + length + blocks_size(length);
}

/**
 * Fill the header and add the checksums of the blocks
 */
uint32_t kura::detail::seal_chunk(std::string &chunk)
{
    static const CrcJoiner kJoiner(kBlockSize);

    std::string_view bytes = std::string_view(chunk).substr(kChunkHeader);
    std::size_t length = bytes.size();
    uint32_t crc = 0;

    if (blocks_size(length) == 0)
    {
        crc = crc32c(bytes);
    }
    else
    {
        Encoder blocks;

        blocks.u32(kBlocksMagic);

        // One pass over the bytes, the checksums of the blocks make the one of the chunk
        for (std::size_t offset = 0; offset < length; offset += kBlockSize)
        {
            std::string_view block = bytes.substr(offset, kBlockSize);
            uint32_t sum = crc32c(block);

            blocks.u32(sum);
            crc = block.size() == kBlockSize ? kJoiner.join(crc, sum) : crc32c_join(crc, sum, block.size());
        }

        // It starts from the checksum of the chunk, so the checksums of another chunk never pass for these
        blocks.u32(crc32c(blocks.bytes(), crc));
        chunk.append(blocks.bytes());
    }

    Encoder header;

    header.u32(kChunkMagic);
    header.u32(static_cast<uint32_t>(length));
    header.u32(crc);
    std::copy(header.bytes().begin(), header.bytes().end(), chunk.begin());

    return crc;
}

/**
 * Get the checksums of the blocks
 */
std::vector<uint32_t> kura::detail::decode_blocks(std::string_view behind, std::size_t length, uint32_t crc)
{
    if (behind.empty() || behind.size() != blocks_size(length))
    {
        return {};
    }

    std::size_t covered = behind.size() - sizeof(uint32_t);
    Decoder in(behind);
    std::vector<uint32_t> blocks;

    if (in.u32() != kBlocksMagic || Decoder(behind.substr(covered)).u32() != crc32c(behind.substr(0, covered), crc))
    {
        return {};
    }

    for (std::size_t count = (covered - sizeof(uint32_t)) / sizeof(uint32_t); count > 0; count--)
    {
        blocks.push_back(in.u32());
    }

    return blocks;
}
