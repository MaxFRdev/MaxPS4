#pragma once
// What a guest polling loop reads: from the return address of its sleep call,
// follow the loop's next instructions (plain loads, compares and tests through
// base + index * scale + displacement addresses) with the registers known at
// the call, up to its first branch. Sleeping Dogs' render thread waited with
//   movzbl 0x46a0(%rbx),%eax ; mov 0x4690(%rbx,%rax,8),%rax ; cmpq $0,(%rax)
// and the report showed only rbx: the label address and its value need these
// loads replayed. Only decodes the forms below; anything else ends the trace.
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace maxps4 {

struct SpinRead {
    uint64_t address = 0, value = 0, immediate = 0;
    uint8_t bytes = 0;
    bool read = false;          // the address could be read
    bool compare = false;       // a cmp/test of this value
    bool has_immediate = false; // ... against `immediate`
};

// regs: rax..r15 in x86 order (0 rax, 3 rbx, 4 rsp, 5 rbp, 8-15 r8-r15),
// `known` the ones whose value is meaningful at `rip`.
template <class Read>
std::vector<SpinRead> trace_spin(uint64_t rip, std::array<uint64_t, 16> regs, std::array<bool, 16> known,
                                 const Read& read, size_t max_instructions = 12) {
    std::vector<SpinRead> reads;
    uint64_t ip = rip;
    for (size_t step = 0; step < max_instructions; ++step) {
        uint8_t b[16];
        if (!read(ip, b, sizeof b)) break;
        size_t pos = 0;
        bool size16 = false;
        uint8_t rex = 0;
        while (pos < 4 && (b[pos] == 0x66 || b[pos] == 0x2e || b[pos] == 0x3e)) { if (b[pos] == 0x66) size16 = true; ++pos; }
        if ((b[pos] & 0xf0) == 0x40) rex = b[pos++];
        const bool w = rex & 8;
        uint32_t op = b[pos++];
        if (op == 0x0f) op = 0x0f00 | b[pos++];
        if (op == 0x90) { ip += pos; continue; }
        // Kinds: load into reg, compare/test (memory read), lea, reg move, xor-zero, skip (nop with modrm).
        enum Kind { load, load_byte, zx8, zx16, sx8, sx16, sx32, cmp, cmp_byte, alu_imm, alu_imm_byte, test_imm, test_imm_byte, lea, store, store_byte, xor_zero, nop } kind;
        size_t immediate = 0;
        switch (op) {
        case 0x8b: kind = load; break;
        case 0x8a: kind = load_byte; break;
        case 0x63: kind = sx32; break;
        case 0x0fb6: kind = zx8; break;
        case 0x0fb7: kind = zx16; break;
        case 0x0fbe: kind = sx8; break;
        case 0x0fbf: kind = sx16; break;
        case 0x39: case 0x3b: case 0x85: kind = cmp; break;
        case 0x38: case 0x3a: case 0x84: kind = cmp_byte; break;
        case 0x80: kind = alu_imm_byte; immediate = 1; break;
        case 0x81: kind = alu_imm; immediate = size16 ? 2 : 4; break;
        case 0x83: kind = alu_imm; immediate = 1; break;
        case 0xf6: kind = test_imm_byte; immediate = 1; break;
        case 0xf7: kind = test_imm; immediate = size16 ? 2 : 4; break;
        case 0x8d: kind = lea; break;
        case 0x89: kind = store; break;
        case 0x88: kind = store_byte; break;
        case 0x31: case 0x33: kind = xor_zero; break;
        case 0x0f1f: kind = nop; break;
        default: return reads; // A branch, a call or an unknown instruction.
        }
        const uint8_t modrm = b[pos++];
        const unsigned mod = modrm >> 6, field = (modrm >> 3) & 7;
        const unsigned reg = field | (rex & 4 ? 8 : 0);
        unsigned rm = (modrm & 7) | (rex & 1 ? 8 : 0);
        bool memory = mod != 3, computable = true, rip_relative = false;
        uint64_t address = 0;
        if (memory) {
            int64_t disp = 0;
            if ((modrm & 7) == 4) {
                const uint8_t sib = b[pos++];
                const unsigned index = ((sib >> 3) & 7) | (rex & 2 ? 8 : 0), base = (sib & 7) | (rex & 1 ? 8 : 0);
                if (index != 4) { if (known[index]) address += regs[index] << (sib >> 6); else computable = false; }
                if ((sib & 7) == 5 && mod == 0) { int32_t d; std::memcpy(&d, b + pos, 4); pos += 4; disp = d; }
                else if (known[base]) address += regs[base]; else computable = false;
            } else if ((modrm & 7) == 5 && mod == 0) {
                int32_t d; std::memcpy(&d, b + pos, 4); pos += 4; disp = d; rip_relative = true;
            } else if (known[rm]) address = regs[rm]; else computable = false;
            if (mod == 1) { disp = int8_t(b[pos++]); }
            else if (mod == 2) { int32_t d; std::memcpy(&d, b + pos, 4); pos += 4; disp = d; }
            address += uint64_t(disp);
        }
        uint64_t imm = 0;
        for (size_t k = 0; k < immediate; ++k) imm |= uint64_t(b[pos + k]) << (8 * k);
        if (immediate == 1 && kind == alu_imm && (imm & 0x80)) imm |= ~uint64_t(0xff); // sign-extended imm8
        if (immediate == 4 && (imm & 0x80000000ull)) imm |= ~uint64_t(0xffffffff);
        pos += immediate;
        if (pos > sizeof b) return reads;
        if (rip_relative) address += ip + pos;
        ip += pos;
        if (kind == nop) continue;
        if (kind == xor_zero) {
            if (!memory && rm == reg) { regs[reg] = 0; known[reg] = true; } else if (!memory) known[reg] = false;
            continue;
        }
        if (kind == lea) { if (memory && computable) { regs[reg] = address; known[reg] = true; } else known[reg] = false; continue; }
        if (kind == store || kind == store_byte) {
            if (!memory && kind == store) { regs[rm] = w ? regs[reg] : (regs[reg] & 0xffffffffull); known[rm] = known[reg]; }
            else if (!memory) known[rm] = false;
            continue; // A store to memory: nothing to read.
        }
        const bool byte_op = kind == load_byte || kind == zx8 || kind == sx8 || kind == cmp_byte ||
                             kind == alu_imm_byte || kind == test_imm_byte;
        const uint8_t bytes = byte_op ? 1 : (kind == zx16 || kind == sx16) ? 2 : kind == sx32 ? 4 :
                              w ? 8 : size16 ? 2 : 4;
        uint64_t value = 0;
        if (memory) {
            if (!computable) return reads;
            SpinRead r;
            r.address = address; r.bytes = bytes;
            uint8_t wire[8] = {};
            r.read = read(address, wire, bytes);
            for (size_t k = 0; k < bytes; ++k) r.value |= uint64_t(wire[k]) << (8 * k);
            value = r.value;
            r.compare = kind == cmp || kind == cmp_byte || kind == test_imm || kind == test_imm_byte ||
                        ((kind == alu_imm || kind == alu_imm_byte) && field == 7);
            if (r.compare && immediate) { r.has_immediate = true; r.immediate = bytes == 8 ? imm : imm & ((1ull << (8 * bytes)) - 1); }
            else if (r.compare && known[reg]) { r.has_immediate = true; r.immediate = bytes == 8 ? regs[reg] : regs[reg] & ((1ull << (8 * bytes)) - 1); }
            reads.push_back(r);
            if (!r.read) return reads;
        } else {
            const bool loads = kind == load || kind == load_byte || kind == zx8 || kind == zx16 ||
                               kind == sx8 || kind == sx16 || kind == sx32;
            // add/sub/and... on a register: its value is no longer followed.
            if ((kind == alu_imm || kind == alu_imm_byte) && field != 7) { known[rm] = false; continue; }
            if (!loads) continue;
            if (!known[rm]) { known[reg] = false; continue; }
            value = regs[rm];
        }
        switch (kind) {
        case load: regs[reg] = w ? value : value & (size16 ? 0xffff : 0xffffffffull); known[reg] = true; break;
        case load_byte: // Into a low byte (AH-BH without REX: left unknown).
            if (known[reg] && (rex || reg < 4)) regs[reg] = (regs[reg] & ~0xffull) | (value & 0xff);
            else known[rex ? reg : reg & 3] = false;
            break;
        case zx8: regs[reg] = value & 0xff; known[reg] = true; break;
        case zx16: regs[reg] = value & 0xffff; known[reg] = true; break;
        case sx8: regs[reg] = uint64_t(int64_t(int8_t(value))); if (!w) regs[reg] &= 0xffffffffull; known[reg] = true; break;
        case sx16: regs[reg] = uint64_t(int64_t(int16_t(value))); if (!w) regs[reg] &= 0xffffffffull; known[reg] = true; break;
        case sx32: regs[reg] = w ? uint64_t(int64_t(int32_t(value))) : value & 0xffffffffull; known[reg] = true; break;
        default: break; // Compares and tests change no register.
        }
    }
    return reads;
}

// "lit 1 o en 0x… = 0x… · compare 8 o en 0x… = 0x1 à 0x0"
inline std::string describe_spin(const std::vector<SpinRead>& reads) {
    std::string out;
    for (const auto& r : reads) {
        char item[160];
        if (!r.read)
            std::snprintf(item, sizeof item, "%s%s %u o en 0x%llx illisible", out.empty() ? "" : " · ",
                          r.compare ? "compare" : "lit", unsigned(r.bytes), (unsigned long long)r.address);
        else if (r.compare && r.has_immediate)
            std::snprintf(item, sizeof item, "%scompare %u o en 0x%llx = 0x%llx à 0x%llx", out.empty() ? "" : " · ",
                          unsigned(r.bytes), (unsigned long long)r.address, (unsigned long long)r.value, (unsigned long long)r.immediate);
        else
            std::snprintf(item, sizeof item, "%s%s %u o en 0x%llx = 0x%llx", out.empty() ? "" : " · ",
                          r.compare ? "compare" : "lit", unsigned(r.bytes), (unsigned long long)r.address, (unsigned long long)r.value);
        out += item;
    }
    return out;
}

}
