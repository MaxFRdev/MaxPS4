#include "../Native/PM4Type3Decoder.hpp"
#include <cassert>
#include <cstdint>
using namespace maxps4::gpu;
int main() {
    std::vector<PM4Packet> reused;
    auto error = [&](const std::uint32_t* words, std::size_t count,
                    std::size_t packets = kPM4MaxPackets, std::size_t limit = kPM4MaxWords) {
        const auto decoded = decodePM4Type3(words, count, packets, limit);
        const auto validated = validatePM4Type3(words, count, packets, limit);
        assert(decodePM4Type3Into(words, count, reused, packets, limit) == validated);
        assert(decoded.error == validated && decoded.packets.size() == reused.size());
        for (std::size_t i = 0; i < reused.size(); ++i) {
            assert(reused[i].opcode == decoded.packets[i].opcode);
            assert(reused[i].headerWord == decoded.packets[i].headerWord);
            assert(reused[i].payloadWord == decoded.packets[i].payloadWord);
            assert(reused[i].payloadCount == decoded.packets[i].payloadCount);
        }
        assert(decoded || decoded.packets.empty());
        return validated;
    };
    const std::uint32_t commands[] = {
        (3u << 30) | (1u << 16) | (0x2du << 8), 12u, 34u,
        (3u << 30) | (0x10u << 8), 56u
    };
    auto ok = decodePM4Type3(commands, 5);
    assert(ok && ok.packets.size() == 2);
    assert(ok.packets[0].opcode == 0x2d && ok.packets[0].payloadCount == 2);
    assert(ok.packets[1].opcode == 0x10 && ok.packets[1].payloadWord == 4);
    assert(error(commands, 5, 2) == PM4Error::none);
    assert(error(commands, 4) == PM4Error::truncated_packet);
    assert(error(nullptr, 1) == PM4Error::null_input);
    assert(error(commands, 5, 1) == PM4Error::too_many_packets);
    const std::uint32_t invalid[] = {0u};
    assert(error(invalid, 1) == PM4Error::unsupported_packet_type);
    // Type 2 fillers between and after packets are skipped.
    const std::uint32_t padded[] = {0x80000000u, commands[0], commands[1], commands[2], 0x80000000u, commands[3], commands[4], 0x80000000u};
    auto skipped = decodePM4Type3(padded, 8);
    assert(skipped && skipped.packets.size() == 2 && skipped.packets[0].payloadWord == 2 && skipped.packets[1].headerWord == 5);
    assert(error(padded, 8) == PM4Error::none);
    assert(error(padded, 8, 2) == PM4Error::too_many_packets);
    assert(error(nullptr, 0) == PM4Error::none);
    assert(error(commands, kPM4MaxWords + 1) == PM4Error::too_many_words);

    const auto onlyDraw = [](const PM4Packet& packet) { return packet.opcode == 0x2d; };
    assert(decodePM4Type3IntoIf(padded, 8, reused, onlyDraw) == PM4Error::none);
    assert(reused.size() == 1 && reused[0].headerWord == 1 && reused[0].payloadWord == 2);
    assert(decodePM4Type3IntoIf(commands, 5, reused, onlyDraw, 1) == PM4Error::too_many_packets);
    assert(reused.empty());
    assert(decodePM4Type3IntoIf(commands, 4, reused, onlyDraw) == PM4Error::truncated_packet);
    assert(reused.empty());
}

