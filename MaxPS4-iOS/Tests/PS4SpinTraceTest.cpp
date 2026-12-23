// The stop report's polling-loop replay (maxps4_spin_trace.h) and the record
// of the labels the GPU wrote (maxps4_gpu_labels.h).
#include "maxps4_gpu_labels.h"
#include "maxps4_spin_trace.h"
#include <cassert>
#include <map>
#include <string>

namespace {
struct Memory {
    std::map<uint64_t, uint8_t> bytes;
    void put(uint64_t at, uint64_t value, size_t n) { for (size_t k = 0; k < n; ++k) bytes[at + k] = uint8_t(value >> (8 * k)); }
    void code(uint64_t at, const char* hex) {
        for (size_t i = 0; hex[i]; i += 2) bytes[at + i / 2] = uint8_t(std::stoul(std::string(hex + i, 2), nullptr, 16));
    }
    bool operator()(uint64_t at, void* out, size_t n) const {
        if (at < 0x10000) return false;
        auto* o = static_cast<uint8_t*>(out);
        for (size_t k = 0; k < n; ++k) { auto it = bytes.find(at + k); o[k] = it == bytes.end() ? 0 : it->second; }
        return true;
    }
};
}

int main() {
    using maxps4::trace_spin;
    {
        // Sleeping Dogs' render thread (CUSA01004), from its report: the index
        // byte, the label pointer it selects, then cmpq $0 on the label.
        Memory m;
        const uint64_t ip = 0x7000ee1827, rbx = 0x7006da22a0, label = 0x7012345678;
        m.code(ip, "0fb683a0460000488b84c3904600004883380075e4");
        m.put(rbx + 0x46a0, 1, 1); m.put(rbx + 0x4690 + 8, label, 8); m.put(label, 2, 8);
        std::array<uint64_t, 16> regs{}; std::array<bool, 16> known{};
        regs[3] = rbx; known[3] = true;
        const auto reads = trace_spin(ip, regs, known, m);
        assert(reads.size() == 3);
        assert(reads[0].address == rbx + 0x46a0 && reads[0].bytes == 1 && reads[0].value == 1 && !reads[0].compare);
        assert(reads[1].address == rbx + 0x4698 && reads[1].bytes == 8 && reads[1].value == label);
        assert(reads[2].address == label && reads[2].bytes == 8 && reads[2].value == 2 && reads[2].compare &&
               reads[2].has_immediate && reads[2].immediate == 0);
        const std::string text = maxps4::describe_spin(reads);
        assert(text == "lit 1 o en 0x7006da6940 = 0x1 · lit 8 o en 0x7006da6938 = 0x7012345678 · compare 8 o en 0x7012345678 = 0x2 à 0x0");
        // Without rbx the first address is unknown: nothing to report.
        known[3] = false;
        assert(trace_spin(ip, regs, known, m).empty());
    }
    {
        // RIP-relative 32-bit compare with a register, a nop with SIB, then
        // a test with an immediate through r13 + disp8, then a branch.
        Memory m;
        const uint64_t ip = 0x40000, data = 0x50000;
        // cmp 0x1000(%rip),%ecx ; nopw 0x0(%rax,%rax,1) ; testb $0x4,0x10(%r13) ; jne
        m.code(ip, "3b0d00100000" "660f1f440000" "41f6451004" "75f0");
        m.put(ip + 6 + 0x1000, 7, 4); m.put(data + 0x10, 0x5, 1);
        std::array<uint64_t, 16> regs{}; std::array<bool, 16> known{};
        regs[1] = 9; known[1] = true; regs[13] = data; known[13] = true;
        const auto reads = trace_spin(ip, regs, known, m);
        assert(reads.size() == 2);
        assert(reads[0].address == ip + 6 + 0x1000 && reads[0].bytes == 4 && reads[0].value == 7 && reads[0].immediate == 9);
        assert(reads[1].address == data + 0x10 && reads[1].bytes == 1 && reads[1].value == 5 && reads[1].immediate == 4);
        // An unreadable address ends the trace with that read marked.
        regs[13] = 0x100;
        const auto cut = trace_spin(ip, regs, known, m);
        assert(cut.size() == 2 && cut[1].read == false && maxps4::describe_spin(cut).find("illisible") != std::string::npos);
    }
    std::puts("PASS a polling loop's loads are replayed from its saved registers");
    {
        maxps4::PS4GpuLabels labels;
        Memory m;
        m.put(0x20000, 1, 8);
        labels.record(0x20000, 0, 8, maxps4::PS4GpuLabels::eop);
        labels.record(0x20000, 0, 8, maxps4::PS4GpuLabels::eop);
        labels.record(0x20100, 0x99, 4, maxps4::PS4GpuLabels::flip);
        maxps4::PS4GpuLabels::Entry e;
        assert(labels.find(0x20004, 4, e) && e.address == 0x20000 && e.count == 2 && e.source == maxps4::PS4GpuLabels::eop);
        assert(!labels.find(0x20008, 8, e));
        const uint64_t now = maxps4::PS4GpuLabels::now();
        const std::string line = maxps4::PS4GpuLabels::line(e, now, m);
        assert(line.find("0x20000 : 0x0 (EOP, 8 o)") == 0 && line.find("2 fois · valeur actuelle 0x1, changée depuis") != std::string::npos);
        const std::string recent = labels.describe_recent(8, now, m);
        assert(recent.find("Labels écrits par le GPU (3 écritures") == 0);
        assert(recent.find("  - 0x20100 : 0x99 (label de flip, 4 o)") < recent.find("  - 0x20000"));
        // Past 128 addresses the oldest gives way.
        for (uint64_t k = 0; k < 128; ++k) labels.record(0x30000 + 8 * k, k, 4, maxps4::PS4GpuLabels::write_data);
        assert(!labels.find(0x20000, 8, e) && labels.find(0x30000 + 8 * 127, 4, e) && e.value == 127);
        labels.reference(0x40000, 0x1e); labels.reference(0x40000, 0x1e); labels.reference(0x40004, 0x3c);
        const std::string named = labels.describe_references(0x40000, 8, now);
        assert(named.find("ATOMIC_MEM (0x1e) il y a") != std::string::npos && named.find("2 fois") != std::string::npos);
        assert(named.find("WAIT_REG_MEM (0x3c)") != std::string::npos && labels.describe_references(0x40008, 8, now).empty());
        labels.clear();
        assert(labels.describe_recent(8, now, m).empty());
        assert(labels.describe_references(0x40000, 8, now).empty());
    }
    std::puts("PASS GPU label writes are recorded with their source, count and current value");
}
