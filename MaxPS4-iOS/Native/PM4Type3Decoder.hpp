#pragma once
// Experimental bounded PM4 type-3 packet framing for PS4 GPU command research.
// This parser does not yet interpret registers or submit GPU work.
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace maxps4::gpu {
struct PM4Packet {
    std::uint8_t opcode;
    std::size_t headerWord;
    std::size_t payloadWord;
    std::size_t payloadCount;
};
enum class PM4Error { none, null_input, unsupported_packet_type, truncated_packet, too_many_packets, too_many_words };
struct PM4DecodeResult {
    PM4Error error = PM4Error::none;
    std::vector<PM4Packet> packets;
    explicit operator bool() const { return error == PM4Error::none; }
};

// INDIRECT_BUFFER's IB_SIZE: 20 bits of dwords. A frame of Sleeping Dogs' city
// is one 74065-word buffer of about 13500 packets.
constexpr std::size_t kPM4MaxWords = std::size_t(1) << 20, kPM4MaxPackets = std::size_t(1) << 18;

namespace pm4_detail {
// PM4 type 3 header: [31:30]=3, [29:16]=payload dword count minus one,
// [15:8]=opcode. Type 2 is a one-word filler (0x80000000 pads command
// buffers), skipped. Reject every other packet type rather than guessing.
template <class Emit>
PM4Error frameType3(const std::uint32_t* words, std::size_t wordCount,
                    std::size_t maxPackets, std::size_t maxWords, Emit emit) {
    if (wordCount && !words) return PM4Error::null_input;
    if (wordCount > maxWords) return PM4Error::too_many_words;
    std::size_t offset = 0;
    std::size_t packets = 0;
    while (offset < wordCount) {
        if (packets >= maxPackets) return PM4Error::too_many_packets;
        const std::uint32_t header = words[offset];
        if ((header >> 30) == 2) { ++offset; continue; }
        if ((header >> 30) != 3) return PM4Error::unsupported_packet_type;
        const std::size_t count = static_cast<std::size_t>((header >> 16) & 0x3fff) + 1;
        if (count > wordCount - offset - 1) return PM4Error::truncated_packet;
        emit(PM4Packet{static_cast<std::uint8_t>((header >> 8) & 0xff), offset, offset + 1, count});
        ++packets;
        offset += count + 1;
    }
    return PM4Error::none;
}
} // namespace pm4_detail

inline PM4Error validatePM4Type3(const std::uint32_t* words, std::size_t wordCount,
                                std::size_t maxPackets = kPM4MaxPackets, std::size_t maxWords = kPM4MaxWords) {
    return pm4_detail::frameType3(words, wordCount, maxPackets, maxWords, [](PM4Packet) {});
}

// Frame the whole stream and retain the selected packets. Packet limits apply
// to the stream; the caller receives an empty list on any framing error.
template <class Keep>
PM4Error decodePM4Type3IntoIf(const std::uint32_t* words, std::size_t wordCount,
                              std::vector<PM4Packet>& packets, Keep keep,
                              std::size_t maxPackets = kPM4MaxPackets, std::size_t maxWords = kPM4MaxWords) {
    packets.clear();
    const auto error = pm4_detail::frameType3(words, wordCount, maxPackets, maxWords,
                                             [&](PM4Packet packet) { if (keep(packet)) packets.push_back(packet); });
    if (error != PM4Error::none) packets.clear();
    return error;
}

// Decode into caller-owned storage, keeping its capacity across submissions.
inline PM4Error decodePM4Type3Into(const std::uint32_t* words, std::size_t wordCount,
                                  std::vector<PM4Packet>& packets,
                                  std::size_t maxPackets = kPM4MaxPackets, std::size_t maxWords = kPM4MaxWords) {
    return decodePM4Type3IntoIf(words, wordCount, packets, [](PM4Packet) { return true; }, maxPackets, maxWords);
}

inline PM4DecodeResult decodePM4Type3(const std::uint32_t* words, std::size_t wordCount,
                                      std::size_t maxPackets = kPM4MaxPackets, std::size_t maxWords = kPM4MaxWords) {
    PM4DecodeResult result;
    result.error = decodePM4Type3Into(words, wordCount, result.packets, maxPackets, maxWords);
    return result;
}
} // namespace maxps4::gpu

