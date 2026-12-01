// Inflate for libSceZlib (sceZlibInflate): a zlib stream (RFC 1950: header,
// deflate blocks of RFC 1951, Adler-32) decoded into a bounded buffer, as
// zlib's uncompress() does. Stored, fixed and dynamic Huffman blocks; every
// read and write is checked, nothing is allocated. Canonical Huffman decoding
// after Mark Adler's puff.
#pragma once
#include <cstddef>
#include <cstdint>

namespace maxps4 {

enum class InflateStatus { ok, no_space, bad_data };

namespace inflate_detail {
struct Bits {
    const uint8_t* in;
    size_t size, pos = 0;
    uint32_t buffer = 0;
    int count = 0;
    // n <= 16 bits, least significant first.
    bool get(int n, uint32_t& value) {
        while (count < n) {
            if (pos >= size) return false;
            buffer |= uint32_t(in[pos++]) << count;
            count += 8;
        }
        value = buffer & ((1u << n) - 1);
        buffer >>= n;
        count -= n;
        return true;
    }
};
constexpr int max_bits = 15, max_lengths = 286, max_distances = 30, fixed_lengths = 288;
struct Huffman {
    uint16_t count[max_bits + 1];
    uint16_t symbol[fixed_lengths];
};
// Canonical codes from code lengths: < 0 over-subscribed, > 0 incomplete, 0 complete.
inline int build(Huffman& h, const uint8_t* lengths, int n) {
    for (int length = 0; length <= max_bits; ++length) h.count[length] = 0;
    for (int s = 0; s < n; ++s) ++h.count[lengths[s]];
    if (h.count[0] == n) return 0;
    int left = 1;
    for (int length = 1; length <= max_bits; ++length) {
        left <<= 1;
        left -= h.count[length];
        if (left < 0) return left;
    }
    uint16_t offsets[max_bits + 1];
    offsets[1] = 0;
    for (int length = 1; length < max_bits; ++length) offsets[length + 1] = uint16_t(offsets[length] + h.count[length]);
    for (int s = 0; s < n; ++s)
        if (lengths[s]) h.symbol[offsets[lengths[s]]++] = uint16_t(s);
    return left;
}
// A symbol, or -1 when the input ends or no code matches.
inline int decode(Bits& bits, const Huffman& h) {
    int code = 0, first = 0, index = 0;
    for (int length = 1; length <= max_bits; ++length) {
        uint32_t bit;
        if (!bits.get(1, bit)) return -1;
        code |= int(bit);
        const int count = h.count[length];
        if (code - count < first) return h.symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}
struct Output {
    uint8_t* out;
    size_t size, at = 0;
};
// Literals and copies until the end-of-block symbol.
inline InflateStatus codes(Bits& bits, Output& o, const Huffman& lengths, const Huffman& distances) {
    static constexpr uint16_t length_base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                                 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static constexpr uint8_t length_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                                 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr uint16_t distance_base[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                                   257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
                                                   8193, 12289, 16385, 24577};
    static constexpr uint8_t distance_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                                   7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    for (;;) {
        int symbol = decode(bits, lengths);
        if (symbol < 0) return InflateStatus::bad_data;
        if (symbol < 256) {
            if (o.at == o.size) return InflateStatus::no_space;
            o.out[o.at++] = uint8_t(symbol);
            continue;
        }
        if (symbol == 256) return InflateStatus::ok;
        symbol -= 257;
        if (symbol >= 29) return InflateStatus::bad_data;
        uint32_t extra;
        if (!bits.get(length_extra[symbol], extra)) return InflateStatus::bad_data;
        size_t length = length_base[symbol] + extra;
        symbol = decode(bits, distances);
        if (symbol < 0 || symbol >= 30) return InflateStatus::bad_data;
        if (!bits.get(distance_extra[symbol], extra)) return InflateStatus::bad_data;
        const size_t distance = distance_base[symbol] + extra;
        if (distance > o.at) return InflateStatus::bad_data;
        // Like zlib, fill the output to its end before reporting it too small.
        const bool fits = length <= o.size - o.at;
        if (!fits) length = o.size - o.at;
        for (; length; --length, ++o.at) o.out[o.at] = o.out[o.at - distance];
        if (!fits) return InflateStatus::no_space;
    }
}
inline InflateStatus stored(Bits& bits, Output& o) {
    bits.buffer = 0; // the rest of the current byte
    bits.count = 0;
    if (bits.size - bits.pos < 4) return InflateStatus::bad_data;
    const size_t length = size_t(bits.in[bits.pos]) | size_t(bits.in[bits.pos + 1]) << 8;
    const size_t complement = size_t(bits.in[bits.pos + 2]) | size_t(bits.in[bits.pos + 3]) << 8;
    bits.pos += 4;
    if ((length ^ 0xffff) != complement) return InflateStatus::bad_data;
    if (bits.size - bits.pos < length) return InflateStatus::bad_data;
    const size_t fits = length < o.size - o.at ? length : o.size - o.at;
    for (size_t i = 0; i < fits; ++i) o.out[o.at++] = bits.in[bits.pos++];
    return fits == length ? InflateStatus::ok : InflateStatus::no_space;
}
inline InflateStatus fixed(Bits& bits, Output& o) {
    Huffman lengths, distances;
    uint8_t code_lengths[fixed_lengths];
    int s = 0;
    for (; s < 144; ++s) code_lengths[s] = 8;
    for (; s < 256; ++s) code_lengths[s] = 9;
    for (; s < 280; ++s) code_lengths[s] = 7;
    for (; s < fixed_lengths; ++s) code_lengths[s] = 8;
    build(lengths, code_lengths, fixed_lengths);
    for (s = 0; s < max_distances; ++s) code_lengths[s] = 5;
    build(distances, code_lengths, max_distances);
    return codes(bits, o, lengths, distances);
}
inline InflateStatus dynamic(Bits& bits, Output& o) {
    static constexpr uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    uint32_t value;
    if (!bits.get(5, value)) return InflateStatus::bad_data;
    const int length_count = int(value) + 257;
    if (!bits.get(5, value)) return InflateStatus::bad_data;
    const int distance_count = int(value) + 1;
    if (!bits.get(4, value)) return InflateStatus::bad_data;
    const int code_count = int(value) + 4;
    if (length_count > max_lengths || distance_count > max_distances) return InflateStatus::bad_data;
    uint8_t code_lengths[max_lengths + max_distances] = {};
    for (int i = 0; i < code_count; ++i) {
        if (!bits.get(3, value)) return InflateStatus::bad_data;
        code_lengths[order[i]] = uint8_t(value);
    }
    Huffman lengths, distances;
    if (build(lengths, code_lengths, 19) != 0) return InflateStatus::bad_data; // complete set required
    // The literal/length and distance code lengths, run-length coded.
    uint8_t all[max_lengths + max_distances] = {};
    for (int index = 0; index < length_count + distance_count;) {
        int symbol = decode(bits, lengths);
        if (symbol < 0) return InflateStatus::bad_data;
        if (symbol < 16) { all[index++] = uint8_t(symbol); continue; }
        uint8_t repeated = 0;
        int times;
        if (symbol == 16) {
            if (index == 0) return InflateStatus::bad_data;
            repeated = all[index - 1];
            if (!bits.get(2, value)) return InflateStatus::bad_data;
            times = 3 + int(value);
        } else if (symbol == 17) {
            if (!bits.get(3, value)) return InflateStatus::bad_data;
            times = 3 + int(value);
        } else {
            if (!bits.get(7, value)) return InflateStatus::bad_data;
            times = 11 + int(value);
        }
        if (index + times > length_count + distance_count) return InflateStatus::bad_data;
        while (times--) all[index++] = repeated;
    }
    if (all[256] == 0) return InflateStatus::bad_data; // no end-of-block code
    // An incomplete code is only allowed as a single one-bit code.
    int left = build(lengths, all, length_count);
    if (left < 0 || (left > 0 && length_count != lengths.count[0] + lengths.count[1])) return InflateStatus::bad_data;
    left = build(distances, all + length_count, distance_count);
    if (left < 0 || (left > 0 && distance_count != distances.count[0] + distances.count[1])) return InflateStatus::bad_data;
    return codes(bits, o, lengths, distances);
}
inline uint32_t adler32(const uint8_t* data, size_t size) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < size; ++i) {
        a = (a + data[i]) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}
} // namespace inflate_detail

// Decodes in[0, in_size) into out[0, out_size); written is the bytes produced
// (also on failure). no_space: the output was too small (zlib's Z_BUF_ERROR);
// it is then filled to its end, as zlib fills it.
inline InflateStatus zlib_uncompress(const uint8_t* in, size_t in_size, uint8_t* out, size_t out_size, size_t& written) {
    using namespace inflate_detail;
    written = 0;
    // CMF: deflate (8), window up to 32 KiB; FLG: check bits, no preset dictionary.
    if (in_size < 2) return InflateStatus::bad_data;
    const unsigned cmf = in[0], flg = in[1];
    if ((cmf & 0x0f) != 8 || (cmf >> 4) > 7 || (cmf * 256 + flg) % 31 != 0 || (flg & 0x20)) return InflateStatus::bad_data;
    Bits bits{in + 2, in_size - 2};
    Output o{out, out_size};
    for (bool last = false; !last;) {
        uint32_t final_block, type;
        if (!bits.get(1, final_block) || !bits.get(2, type)) { written = o.at; return InflateStatus::bad_data; }
        last = final_block != 0;
        const InflateStatus status = type == 0 ? stored(bits, o) : type == 1 ? fixed(bits, o)
                                   : type == 2 ? dynamic(bits, o) : InflateStatus::bad_data;
        if (status != InflateStatus::ok) { written = o.at; return status; }
    }
    written = o.at;
    // Adler-32 of the output, big-endian, from the next whole byte.
    if (bits.size - bits.pos < 4) return InflateStatus::bad_data;
    const uint8_t* check = bits.in + bits.pos;
    const uint32_t expected = uint32_t(check[0]) << 24 | uint32_t(check[1]) << 16 | uint32_t(check[2]) << 8 | check[3];
    return adler32(out, o.at) == expected ? InflateStatus::ok : InflateStatus::bad_data;
}

} // namespace maxps4
