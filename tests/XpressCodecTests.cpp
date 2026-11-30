#include "document/XpressCodec.h"

#include <bit>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
std::vector<std::uint8_t> Probe(std::size_t size) {
    std::vector<std::uint8_t> result(size);
    std::uint32_t state = 0xC0DEC0DEU;
    for (std::size_t i = 0; i < size; ++i) {
        state ^= state << 13U; state ^= state >> 17U; state ^= state << 5U;
        result[i] = static_cast<std::uint8_t>(state & 127U);
        if (i % 8192U >= 4096U) result[i] = static_cast<std::uint8_t>((i / 8192U) & 127U);
    }
    return result;
}
std::uint32_t ReadU32(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
    return static_cast<std::uint32_t>(bytes[offset])
        | (static_cast<std::uint32_t>(bytes[offset + 1]) << 8U)
        | (static_cast<std::uint32_t>(bytes[offset + 2]) << 16U)
        | (static_cast<std::uint32_t>(bytes[offset + 3]) << 24U);
}
void PutU32(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value) {
    for (unsigned i = 0; i != 4; ++i) bytes[offset + i] = static_cast<std::uint8_t>(value >> (i * 8U));
}
}

int main() {
    try {
        const std::vector<std::uint8_t> independentFrame = { 0x0A, 0x51, 0xE5, 0xC0, 0x18, 0x00, 0x93, 0x04, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x43, 0x02, 0x00, 0x00, 0x89, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x99, 0x99, 0x99, 0x99, 0x99, 0x99, 0x69, 0x99, 0x99, 0x99, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x78, 0x87, 0x88, 0x88, 0x88, 0x87, 0x88, 0x77, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x88, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x07, 0xF6, 0x88, 0x07, 0x89, 0x08, 0x8A, 0x09, 0x8B, 0x0A, 0x8C, 0x0B, 0x8D, 0x0C, 0x8E, 0x0D, 0x8F, 0x0E, 0x90, 0x0F, 0x91, 0x10, 0x92, 0x11, 0x93, 0x12, 0x94, 0x13, 0x95, 0x14, 0x96, 0x15, 0x7D, 0x7B, 0xFF, 0xDE, 0xC7, 0x87, 0xF3, 0xE5, 0x7D, 0xFA, 0xDF, 0x7E, 0xC7, 0x7F, 0x0F, 0xE4, 0xEF, 0xD7, 0xFD, 0xF9, 0x7F, 0xFF, 0x4B, 0xCB, 0xCC, 0x8B, 0x4C, 0x0C, 0xCD, 0x8C, 0x4D, 0x0D, 0xCE, 0x8D, 0x4E, 0x0E, 0xCF, 0x8E, 0x4F, 0x0F, 0xD0, 0x8F, 0x50, 0x10, 0xD1, 0x90, 0x51, 0x11, 0xD2, 0x91, 0x52, 0x12, 0xD3, 0x92, 0x53, 0x13, 0xD4, 0x93, 0x54, 0x14, 0xD5, 0x94, 0x55, 0x15, 0xD6, 0x95, 0x56, 0x16, 0xD7, 0x96, 0x41, 0x17, 0x5E, 0x03, 0x60, 0x5F, 0x62, 0x61, 0x64, 0x63, 0xCA, 0x08, 0xCE, 0xCC, 0x33, 0x14, 0x4B, 0x43, 0x5B, 0x53, 0x6B, 0x63, 0x7B, 0x73, 0x8B, 0x83, 0x9B, 0x93, 0xAB, 0xA3, 0xBB, 0xB3, 0xCB, 0xC3, 0xDB, 0xD3, 0xEB, 0xE3, 0xFC, 0xF3, 0x0C, 0x04, 0x1C, 0x14, 0x2C, 0x24, 0x3C, 0x34, 0x4C, 0x44, 0x5C, 0x54, 0x6C, 0x64, 0x7C, 0x74, 0x8C, 0x84, 0x9C, 0x94, 0xAC, 0xA4, 0xBC, 0xB4, 0xCC, 0xC4, 0xDC, 0xD4, 0xEC, 0xE4, 0xFD, 0xF4, 0x0D, 0x05, 0x1D, 0x15, 0x2D, 0x25, 0x3D, 0x35, 0x4D, 0x45, 0x5D, 0x55, 0x6D, 0x65, 0x7D, 0x75, 0x8D, 0x85, 0x9D, 0x95, 0xAD, 0xA5, 0xBD, 0xB5, 0xCD, 0xC5, 0xDD, 0xD5, 0xED, 0xE5, 0xFE, 0xF5, 0x0E, 0x06, 0x1E, 0x16, 0x2E, 0x26, 0x3E, 0x36, 0x4E, 0x46, 0x5E, 0x56, 0x6E, 0x66, 0x7E, 0x76, 0x8E, 0x86, 0x9E, 0x96, 0xAE, 0xA6, 0xBE, 0xB6, 0xCE, 0xC6, 0xDE, 0xD6, 0xEE, 0xE6, 0xFF, 0xF6, 0x0F, 0x07, 0x1F, 0x17, 0x2F, 0x27, 0x3F, 0x37, 0x4F, 0x47, 0x5F, 0x57, 0x6F, 0x67, 0x7F, 0x77, 0x8F, 0x87, 0x9A, 0x97, 0x46, 0xE0, 0x80, 0x56, 0x36, 0x40, 0x05, 0x33, 0x18, 0x04, 0x0B, 0x30, 0x20, 0x6D, 0x82, 0xC1, 0x00, 0x0A, 0xAB, 0x30, 0x8C, 0x4C, 0x17, 0x01, 0x2C, 0x80, 0x2A, 0x2B, 0x28, 0x29, 0x26, 0x27, 0x24, 0x25, 0x22, 0x23, 0x20, 0x21, 0x1E, 0x1F, 0x1C, 0x1D, 0x1A, 0x1B, 0x18, 0x19, 0x16, 0x17, 0x14, 0x15, 0x12, 0x13, 0x10, 0x11, 0x0E, 0x0F, 0x3B, 0xF5, 0x00, 0xF4, 0xFF, 0xC1, 0xFE, 0x00, 0x00 };
        const auto independent = cnote::DecompressXpressBuffer(independentFrame, 65535);
        Require(independent.has_value(), "independent Cabinet frame rejected");
        Require(independent->size() == 65535U, "independent frame size mismatch");
        // This fixture is independently captured repetitive-65535, not generated by this codec.
        Require((*independent)[0] == 0U && (*independent)[1] == 1U && (*independent)[255] == 255U,
            "independent frame content mismatch");

        for (const std::size_t size : {65535U, 65536U, 65537U, 1048576U, 2097152U}) {
            const auto input = Probe(size);
            const auto encoded = cnote::CompressXpressBuffer(input);
            Require(encoded.has_value(), "probe encode failed");
            const auto decoded = cnote::DecompressXpressBuffer(*encoded, input.size());
            Require(decoded.has_value() && *decoded == input, "probe round trip failed");
            Require(encoded->size() > 28U, "probe frame missing body");
            const std::uint32_t bodySize = static_cast<std::uint32_t>((*encoded)[24])
                | (static_cast<std::uint32_t>((*encoded)[25]) << 8U)
                | (static_cast<std::uint32_t>((*encoded)[26]) << 16U)
                | (static_cast<std::uint32_t>((*encoded)[27]) << 24U);
            Require(bodySize < size, "probe did not use compressed body");
        }

        // Steeply skewed literal frequencies (symbol k about twice as rare as
        // k - 1) give codes up to the 15-bit limit, past the decoder's
        // 12-bit lookup window, so its tree fallback decodes real data too.
        {
            std::vector<std::uint8_t> skewed(1U << 20U);
            std::uint32_t state = 0x9E3779B9U;
            for (std::uint8_t& byte : skewed) {
                state ^= state << 13U; state ^= state >> 17U; state ^= state << 5U;
                byte = static_cast<std::uint8_t>(std::countr_zero(state | 0x00800000U) * 7U);
            }
            const auto encoded = cnote::CompressXpressBuffer(skewed);
            Require(encoded.has_value(), "skewed encode failed");
            const auto decoded = cnote::DecompressXpressBuffer(*encoded, skewed.size());
            Require(decoded.has_value() && *decoded == skewed, "skewed round trip failed");
        }

        const auto input = Probe(65537U);
        const auto encoded = cnote::CompressXpressBuffer(input);
        Require(encoded.has_value(), "boundary encode failed");
        auto truncated = *encoded; truncated.pop_back();
        Require(!cnote::DecompressXpressBuffer(truncated, input.size()), "truncated frame accepted");
        auto badCrc = *encoded; badCrc[6] ^= 1U;
        Require(!cnote::DecompressXpressBuffer(badCrc, input.size()), "bad CRC accepted");
        Require(!cnote::DecompressXpressBuffer(*encoded, input.size() + 1U), "wrong size accepted");
        // The encoded frame is pinned: removing the encode staging buffers must
        // not change a single output byte (the hash is from the pre-change
        // encoder, so this is exact-output parity with the old path).
        const auto pinned = cnote::CompressXpressBuffer(Probe(65537U));
        Require(pinned.has_value() && pinned->size() == 29366U, "pinned frame size changed");
        std::uint64_t pinnedHash = 1469598103934665603ULL;
        for (const std::uint8_t byte : *pinned) {
            pinnedHash ^= byte;
            pinnedHash *= 1099511628211ULL;
        }
        Require(pinnedHash == 0x7BC6BBDB69F2892BULL, "pinned encoded frame bytes changed");
        // Windows Compression API buffer framing above the 64 MiB chunk limit:
        // the outer header keeps chunk == 64 MiB and each following record is a
        // little-endian uint32 body size followed by that body. The pre-fix
        // writer emitted a single frame at any size (rejected natively with
        // GetLastError 605) and the pre-fix reader required chunk == size, so a
        // native >64 MiB payload was unreadable.
        constexpr std::size_t chunkLimit = 64U * 1024U * 1024U;
        {
            const auto input = Probe(chunkLimit);
            const auto encoded = cnote::CompressXpressBuffer(input);
            Require(encoded.has_value(), "64 MiB encode failed");
            Require(ReadU32(*encoded, 8) == chunkLimit && ReadU32(*encoded, 16) == chunkLimit,
                "64 MiB frame header fields");
            const auto decoded = cnote::DecompressXpressBuffer(*encoded, input.size());
            Require(decoded.has_value() && *decoded == input, "64 MiB round trip failed");
        }
        {
            const auto input = Probe(chunkLimit + 1U);
            const auto encoded = cnote::CompressXpressBuffer(input);
            Require(encoded.has_value(), "64 MiB + 1 encode failed");
            Require(ReadU32(*encoded, 8) == input.size(), "64 MiB + 1 size field");
            Require(ReadU32(*encoded, 16) == chunkLimit, "64 MiB + 1 chunk field");
            const std::uint32_t firstBody = ReadU32(*encoded, 24);
            Require(firstBody < chunkLimit && 28U + firstBody + 4U < encoded->size(),
                "64 MiB + 1 missing second record");
            Require(28U + firstBody + 4U + ReadU32(*encoded, 28U + firstBody) == encoded->size(),
                "64 MiB + 1 second record length mismatch");
            const auto decoded = cnote::DecompressXpressBuffer(*encoded, input.size());
            Require(decoded.has_value() && *decoded == input, "64 MiB + 1 round trip failed");

            auto truncated = *encoded;
            truncated.pop_back();
            Require(!cnote::DecompressXpressBuffer(truncated, input.size()), "truncated second record accepted");
            auto cutPrefix = *encoded;
            cutPrefix.resize(28U + firstBody + 3U);
            Require(!cnote::DecompressXpressBuffer(cutPrefix, input.size()), "partial record prefix accepted");
            auto bogusRecord = *encoded;
            PutU32(bogusRecord, 28U + firstBody, 0xFFFFFFFFU);
            Require(!cnote::DecompressXpressBuffer(bogusRecord, input.size()), "bogus record size accepted");
            auto badCrc = *encoded;
            badCrc[6] ^= 1U;
            Require(!cnote::DecompressXpressBuffer(badCrc, input.size()), "bad CRC accepted");
            auto singleFrame = *encoded;
            PutU32(singleFrame, 16, static_cast<std::uint32_t>(input.size()));
            Require(!cnote::DecompressXpressBuffer(singleFrame, input.size()),
                "single frame above the chunk limit accepted");
            Require(!cnote::DecompressXpressBuffer(*encoded, input.size() + 1U), "false larger size accepted");
            Require(!cnote::DecompressXpressBuffer(*encoded, input.size() - 1U), "false smaller size accepted");
        }
        {
            // A compressible multi-chunk payload used to be decoded through a
            // staged block plus a growing insert, peaking at twice the declared
            // size.  Decoding writes straight into the final buffer and caps its
            // growth at the declared payload, so the working set stays within
            // the payload plus one block of slack.
            const std::vector<std::uint8_t> input(chunkLimit + 1U, 0U);
            const auto encoded = cnote::CompressXpressBuffer(input);
            Require(encoded.has_value(), "64 MiB + 1 zeros encode failed");
            const auto decoded = cnote::DecompressXpressBuffer(*encoded, input.size());
            Require(decoded.has_value() && *decoded == input, "64 MiB + 1 zeros round trip failed");
            Require(decoded->capacity() <= input.size() + 65536U,
                "decode grew past the declared payload");
        }
        {
            // A 28-byte header declaring a huge size must fail without trusting it.
            std::vector<std::uint8_t> crafted(29U, 0U);
            PutU32(crafted, 0, 0xC0E5510AU);
            crafted[4] = 24U;
            crafted[7] = 4U;
            PutU32(crafted, 8, 0xFFFFFFFEU);
            PutU32(crafted, 16, 0xFFFFFFFEU);
            PutU32(crafted, 24, 1U);
            std::uint32_t crc = 0xFFFFFFFFU;
            auto update = [&crc](std::uint8_t value) {
                crc ^= value;
                for (unsigned bit = 0; bit != 8; ++bit) {
                    crc = (crc >> 1U) ^ (0xEDB88320U & (0U - (crc & 1U)));
                }
            };
            for (std::size_t i = 0; i != 6; ++i) update(crafted[i]);
            for (std::size_t i = 7; i != 24; ++i) update(crafted[i]);
            crafted[6] = static_cast<std::uint8_t>(crc ^ 0xFFFFFFFFU);
            Require(!cnote::DecompressXpressBuffer(crafted, 0xFFFFFFFEU), "untrusted declared size accepted");
        }

        std::cout << "XPRESS checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
