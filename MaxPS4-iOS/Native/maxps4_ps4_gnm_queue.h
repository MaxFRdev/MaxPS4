#pragma once
#include "maxps4_gpu_labels.h"
#include "maxps4_ps4_guest_memory.h"
#include "maxps4_ps4_abi.h"
#include "maxps4_gnm_submission_abi.h"
#include "PM4MetalDrawPlan.hpp"
#include "PM4SoftwareRenderer.hpp"
#include "PM4Capture.hpp"
#include "PM4ResourceScan.hpp"
#include <algorithm>
#include <array>
#include <iterator>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <cstdio>
#include <string>

namespace maxps4 {
// Backend 1 is the existing native triangle diagnostic pipeline. Its preflight
// refuses all guest shader/register state; acceptance means owned work
// enqueued, never GPU or display completion.
// Backend 2 (null, for the boot probe) draws nothing: it retires decodable
// work at submission, applying only its synchronization packets (EOP/EOS/
// RELEASE_MEM label writes, WRITE_DATA and COPY_DATA to memory) and counting the EOP
// interrupts they request. Waits (WAIT_REG_MEM) and constant buffers are
// ignored.
// Backend 3 (software, for the boot probe) is the null backend that also
// executes each submission with the PM4 software renderer (GCN interpreter)
// before retiring it, so colour targets receive what the game drew.
class PS4GnmQueue final {
public:
    static constexpr size_t buffer_limit=16, word_limit=gpu::kPM4MaxWords, queue_limit=4;
    static constexpr uint32_t none=0, diagnostic=1, null=2, software=3, host=4;
    using HostConsumer = int32_t (*)(void*, const uint32_t*, size_t);
    // Called synchronously before retirement. The consumer must copy resources
    // and finish GPU work before returning; it must not reenter this queue.
    int32_t host_consumer(void* context, HostConsumer consumer) {
        std::lock_guard<std::mutex> lock(lock_);
        if (kind_ == host) return -EBUSY;
        host_context_=context; host_consumer_=consumer; return 0;
    }
    static int64_t error(uint32_t code) { return ps4::signed32(0x80d10000U|code); }
    explicit PS4GnmQueue(PS4GuestMemory& memory) : memory_(memory),
        guest_{[this](uint64_t a, void* d, size_t n) {
                   const bool read=memory_.read(a,d,n);
                   // A capture records each page as it was at its first read.
                   if (read && capturing_.load(std::memory_order_relaxed)) {
                       std::lock_guard<std::mutex> held(capture_lock_);
                       if (capture_) capture_->touch(a,n);
                   }
                   return read; },
               [this](uint64_t a, const void* d, size_t n) { return memory_.write(a,d,n); }} {}
    int32_t backend(uint32_t kind) {
        if (kind>host) return -EINVAL;
        std::lock_guard<std::mutex> lock(lock_);
        if (kind==host && !host_consumer_) return -EINVAL;
        if (kind!=kind_) {
            clear();
            if (kind_==host) { host_context_=nullptr; host_consumer_=nullptr; }
        }
        kind_=kind; failed_=false;
        return 0;
    }
    // True for both backends that retire work at submission (null, software).
    bool null_backend() { std::lock_guard<std::mutex> lock(lock_); return kind_>=null; }
    bool host_backend() { std::lock_guard<std::mutex> lock(lock_); return kind_==host; }
    uint64_t compute_spans_run() const { return compute_spans_run_.load(std::memory_order_relaxed); }
    // Software backend counters and its first error (empty when none).
    gpu::PM4SoftwareRenderer::Stats software_stats() {
        std::lock_guard<std::mutex> lock(lock_);
        return renderer_ ? renderer_->stats : gpu::PM4SoftwareRenderer::Stats{};
    }
    // A capture of the software backend's work (PM4Capture.hpp), for the boot
    // probe: armed here, it starts at the next displayed frame `capture_flip`
    // reports and ends `frames` displayed frames later. Tools/pm4-metal-replay
    // replays it with the Metal renderer on a Mac.
    int32_t capture_start(const std::string& path, uint32_t frames) {
        std::lock_guard<std::mutex> held(capture_lock_);
        if (path.empty() || !frames) return -EINVAL;
        capture_path_=path; capture_frames_=frames; capture_armed_=true; capture_state_="en attente";
        return 0;
    }
    // A displayed buffer (VideoOut's flipped buffer address and size): starts
    // an armed capture, or is recorded in the running one. The state text.
    std::string capture_flip(uint64_t address, uint32_t width, uint32_t height) {
        std::lock_guard<std::mutex> queue(lock_); // between submissions
        std::lock_guard<std::mutex> held(capture_lock_);
        if (capture_) {
            capture_->flip(address,width,height);
            if (++capture_flips_>=capture_frames_) end_capture("");
            else if (capture_->full()) end_capture("limite de mémoire atteinte");
        } else if (capture_armed_) {
            capture_armed_=false;
            capture_=std::make_unique<gpu::PM4CaptureWriter>(capture_path_,
                [this](uint64_t a, void* d, size_t n) { return memory_.read(a,d,n); });
            if (!capture_->ok()) { capture_.reset(); capture_state_="échouée : fichier impossible à créer"; return capture_state_; }
            if (!renderer_) renderer_=std::make_unique<gpu::PM4SoftwareRenderer>(guest_);
            capture_scanner_=std::make_unique<gpu::PM4ResourceScanner>(guest_,true);
            capture_->state(renderer_->persistentState());
            capture_->flip(address,width,height);
            capture_flips_=0;
            renderer_->onDraw=[this](const gpu::PM4Draw& d) {
                std::unique_lock<std::mutex> held(capture_lock_);
                if (!capture_) return;
                capture_->program(d.vs); capture_->program(d.ps);
                if (d.vsUserCount>=2) capture_->program(uint64_t(d.vsUser[0])|uint64_t(d.vsUser[1])<<32); // fetch shader
                held.unlock(); // the scanner reads through guest_, which records
                capture_scanner_->scan(d);
            };
            renderer_->onDispatch=[this](const gpu::PM4Dispatch& c) {
                std::unique_lock<std::mutex> held(capture_lock_);
                if (!capture_) return;
                capture_->program(c.program);
                held.unlock();
                capture_scanner_->scan(c);
            };
            capturing_=true;
            capture_state_="en cours";
        }
        return capture_state_;
    }
    int64_t allowed() {
        std::lock_guard<std::mutex> lock(lock_);
        return kind_ && !failed_ && !sealed_ && jobs_.size()<queue_limit ? 1 : 0;
    }
    std::string submit_activity() const {
        const uint32_t stage = submit_stage_.load(std::memory_order_relaxed);
        if (!stage) return {};
        static constexpr const char* stages[] = {"", "attente du verrou GNM", "lecture des buffers de commandes",
            "traitement Metal", "retrait des commandes"};
        const uint64_t started = submit_since_ns_.load(std::memory_order_relaxed);
        const uint64_t now = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        const double seconds = double(now - std::min(now, started)) / 1e9;
        char line[192];
        const size_t stage_count = sizeof(stages) / sizeof(stages[0]);
        std::snprintf(line, sizeof line, "Soumission GNM depuis %.1f s : %s · %u buffers · %llu DWORDs\n",
            seconds, stage < stage_count ? stages[stage] : "état inconnu",
            submit_buffers_.load(std::memory_order_relaxed),
            (unsigned long long)submit_words_.load(std::memory_order_relaxed));
        return line;
    }
    // What the last DCB of sceGnmSubmitAndFlipCommandBuffers asks for once the
    // flip is done: its final 64 dwords are a "prepareFlip" NOP that the
    // driver turns into a label write and/or an EOP interrupt.
    struct PreparedFlip { bool label=false, interrupt=false; uint64_t address=0; uint32_t value=0; };
    // `interrupts` (null backend only) receives the EOP interrupts requested;
    // a non-null `flip` requires the prepareFlip packet and receives it.
    int64_t submit(uint32_t count, uint64_t addresses, uint64_t sizes,
                   uint64_t constant_addresses, uint64_t constant_sizes, uint32_t* interrupts=nullptr,
                   PreparedFlip* flip=nullptr) {
        if (interrupts) *interrupts=0;
        if (flip) *flip={};
        const uint64_t generation = submit_generation_.fetch_add(1, std::memory_order_relaxed) + 1;
        auto set_stage = [&](uint32_t stage) {
            if (submit_generation_.load(std::memory_order_relaxed) != generation) return;
            submit_since_ns_.store(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count()), std::memory_order_relaxed);
            submit_stage_.store(stage, std::memory_order_relaxed);
        };
        submit_buffers_.store(count, std::memory_order_relaxed);
        submit_words_.store(0, std::memory_order_relaxed);
        set_stage(1);
        struct ResetActivity {
            PS4GnmQueue& queue; uint64_t generation;
            ~ResetActivity() {
                if (queue.submit_generation_.load(std::memory_order_relaxed) == generation)
                    queue.submit_stage_.store(0, std::memory_order_relaxed);
            }
        } reset{*this, generation};
        std::lock_guard<std::mutex> lock(lock_);
        set_stage(2);
        if (!kind_ || failed_) return error(0x10ff);
        if (sealed_ || jobs_.size()>=queue_limit || next_==UINT64_MAX) return error(0x1001);
        if (!count || count>buffer_limit || !addresses || !sizes || (addresses&7) || (sizes&3)) return error(0x1000);
        // Constant-engine packets/synchronization are not implemented. Never
        // ignore non-null CCB tables, even if they happen to contain zero sizes,
        // unless nothing is drawn.
        if ((constant_addresses || constant_sizes) && kind_<null) return error(0x3fff);
        try {
            std::array<uint8_t,buffer_limit*8> address_bytes{};
            std::array<uint8_t,buffer_limit*4> size_bytes{};
            if (!memory_.read(addresses,address_bytes.data(),count*8) ||
                !memory_.read(sizes,size_bytes.data(),count*4)) return error(0x1000);
            Job job;
            for(size_t i=0;i<count;++i) {
                const uint64_t address=ps4::get_le(address_bytes.data()+8*i,8);
                const uint64_t bytes=ps4::get_le(size_bytes.data()+4*i,4);
                if (!address || (address&3) || !bytes || (bytes&3) || bytes/4>word_limit-job.words.size()) return error(0x1000);
                const size_t first=job.words.size();
                if (!append_words(address,size_t(bytes),job.words)) return error(0x1000);
                // Packet boundaries cannot straddle two separately submitted DCBs.
                if (gpu::validatePM4Type3(job.words.data()+first,job.words.size()-first)!=gpu::PM4Error::none) return error(0x3013);
            }
            // The constant engine's buffers (CCBs, one per DCB, null or empty
            // when unused) go first, in NOPs marked for the collector, which
            // runs them along the DCB's waits on them (PM4DrawCollector::ceMarker).
            if (constant_addresses && constant_sizes && kind_>=null) {
                std::array<uint8_t,buffer_limit*8> ccb_addresses{};
                std::array<uint8_t,buffer_limit*4> ccb_sizes{};
                if (!memory_.read(constant_addresses,ccb_addresses.data(),count*8) ||
                    !memory_.read(constant_sizes,ccb_sizes.data(),count*4)) return error(0x1000);
                std::vector<uint32_t> prefix;
                for(size_t i=0;i<count;++i) {
                    const uint64_t address=ps4::get_le(ccb_addresses.data()+8*i,8);
                    const uint64_t bytes=ps4::get_le(ccb_sizes.data()+4*i,4);
                    if (!address || !bytes) continue;
                    if ((address&3) || (bytes&3) || bytes/4>word_limit) return error(0x1000);
                    std::vector<uint8_t> wire(size_t(bytes),0);
                    if (!memory_.read(address,wire.data(),wire.size())) return error(0x1000);
                    // NOP payloads hold at most 0x4000 dwords: the marker, then the stream.
                    for (size_t at=0; at<wire.size()/4;) {
                        const size_t chunk=std::min<size_t>(0x3fff,wire.size()/4-at);
                        prefix.push_back(0xc0001000u | uint32_t(chunk)<<16); // NOP, chunk + 1 payload dwords
                        prefix.push_back(gpu::PM4DrawCollector::ceMarker);
                        for (size_t n=0;n<chunk;++n) prefix.push_back(uint32_t(ps4::get_le(wire.data()+4*(at+n),4)));
                        at+=chunk;
                    }
                }
                if (prefix.size()>word_limit-std::min<size_t>(word_limit,job.words.size())) return error(0x1000);
                job.words.insert(job.words.begin(),prefix.begin(),prefix.end());
            }
            submit_words_.store(job.words.size(), std::memory_order_relaxed);
            if (kind_>=null) {
                if (flip && !prepared_flip(job.words,*flip)) return error(0x1000);
                if (kind_==software) {
                    // Draw before the work's labels and interrupts, as the GPU does.
                    if (!renderer_) renderer_=std::make_unique<gpu::PM4SoftwareRenderer>(guest_);
                    if (capturing_.load(std::memory_order_relaxed)) {
                        std::lock_guard<std::mutex> held(capture_lock_);
                        if (capture_) capture_->submission(job.words.data(),job.words.size());
                    }
                    renderer_->execute(job.words.data(),job.words.size());
                }
                set_stage(kind_==host ? 3 : 4);
                if (kind_==host && host_consumer_(host_context_,job.words.data(),job.words.size())) {
                    failed_=true; return error(0x10ff);
                }
                set_stage(4);
                note_references(job.words);
                const auto retired=collect_retirement(job.words) ? retire(job.words) : 0;
                if (retired<0) return error(0x1000);
                if (interrupts) *interrupts=uint32_t(retired);
                ++next_; return 0;
            }
            const auto plan=gpu::planPM4Triangles(job.words.data(),job.words.size());
            if (plan.error!=gpu::PM4MetalError::none) return error(0x3fff);
            job.info={next_,uint32_t(job.words.size()),uint32_t(plan.drawCount)};
            jobs_.push_back(std::move(job)); ++next_; return 0;
        } catch(const std::bad_alloc&) { return error(0x1001); }
    }
    // A compute ring span (sceGnmDingDong): its dispatches run on the host
    // backend (through the same consumer as the DCBs, before its labels, as
    // the GPU does), its label and memory writes happen, and nothing in it can
    // fail the graphics queue. The interrupts it raises, or -1.
    int64_t compute(uint64_t address, uint64_t bytes) {
        if (!address || (address&3) || !bytes || (bytes&3) || bytes/4>word_limit) return -1;
        try {
            std::vector<uint32_t> words;
            if (!append_words(address,size_t(bytes),words)) return -1;
            std::lock_guard<std::mutex> lock(lock_);
            note_references(words);
            if (!collect_retirement(words)) return 0;
            // An asynchronous compute queue's work (CoD's): run it, ignoring a
            // failure, which belongs to the graphics queue's consumer state.
            if (kind_==host && !failed_ && host_consumer_) {
                ++compute_spans_run_;
                host_consumer_(host_context_,words.data(),words.size());
            }
            return retire(words);
        } catch(const std::bad_alloc&) { return -1; }
    }
    int64_t done() {
        std::lock_guard<std::mutex> lock(lock_);
        if (!kind_ || failed_) return error(0x10ff);
        sealed_=!jobs_.empty(); return 0;
    }
    int32_t snapshot(maxps4_gnm_submission& info, uint32_t* words, size_t capacity) {
        info={}; std::lock_guard<std::mutex> lock(lock_);
        if (!words && capacity) return -EINVAL;
        if (jobs_.empty()) return -EAGAIN;
        const auto& job=jobs_.front();
        if (words) {
            if (capacity<job.words.size()) return -EINVAL;
            std::copy(job.words.begin(),job.words.end(),words);
        }
        info=job.info; return 0;
    }
    int32_t complete(uint64_t ticket, bool success) {
        std::lock_guard<std::mutex> lock(lock_);
        if (!ticket || jobs_.empty() || jobs_.front().info.ticket!=ticket) return -EINVAL;
        jobs_.pop_front();
        if (!success) { clear(); failed_=true; }
        if (jobs_.empty()) sealed_=false;
        return 0;
    }
    void reset() {
        std::lock_guard<std::mutex> lock(lock_); clear(); kind_=none;
        host_context_=nullptr; host_consumer_=nullptr;
    }
private:
    struct Job { maxps4_gnm_submission info{}; std::vector<uint32_t> words; };
    // Both callers check the byte count and the total size before reading.
    bool append_words(uint64_t address, size_t bytes, std::vector<uint32_t>& words) {
        const size_t first=words.size();
        words.resize(first+bytes/4);
        auto* out=words.data()+first;
        if (!memory_.read(address,out,bytes)) {
            words.resize(first);
            return false;
        }
        // Guest words are little endian. Supported hosts can read the owned
        // copy directly; a big-endian host would convert it in place.
        const uint32_t one=1;
        if (*reinterpret_cast<const unsigned char*>(&one)!=1)
            for(size_t i=0;i<bytes/4;++i) out[i]=uint32_t(ps4::get_le(reinterpret_cast<const uint8_t*>(out+i),4));
        return true;
    }
    void clear() {
        gpu_labels().clear(); // a new run: its labels only
        jobs_.clear();
        sealed_=failed_=false;
        renderer_.reset();
        std::vector<gpu::PM4Packet>().swap(retire_packets_);
    }
    // NOP payload types (shadPS4 PM4CmdNop::PayloadType): PrepareFlip,
    // PrepareFlipLabel, PrepareFlipInterrupt, PrepareFlipInterruptLabel.
    static bool prepared_flip(const std::vector<uint32_t>& words, PreparedFlip& flip) {
        if (words.size()<64) return false;
        const uint32_t* p=words.data()+words.size()-64;
        if (p[0]!=0xc03e1000U) return false;
        switch (p[1]) {
        case 0x68750777U: return true;
        case 0x68750778U: // 32-bit label value, dword-aligned address
            if (p[2]&3) return false;
            flip={true,false,p[2]|uint64_t(p[3])<<32,p[4]}; return true;
        case 0x68750780U: flip={false,true,0,0}; return true;
        case 0x68750781U: // EOP: 16 address high bits
            flip={true,true,(p[2]&~3U)|uint64_t(p[3]&0xffff)<<32,p[4]}; return true;
        default: return false;
        }
    }
    // Record the guest addresses the memory packets name (PS4GpuLabels): where
    // each opcode keeps its address, and for opcodes nothing here knows, every
    // dword pair that reads as a 48-bit aligned address.
    void note_references(const std::vector<uint32_t>& words) {
        static constexpr uint8_t known[]={0x1e,0x37,0x3c,0x40,0x47,0x48,0x49,0x50};
        auto listed=[](uint32_t opcode) { return std::find(std::begin(known),std::end(known),opcode)!=std::end(known); };
        if (gpu::decodePM4Type3IntoIf(words.data(),words.size(),reference_packets_,[&](const gpu::PM4Packet& packet) {
                return listed(packet.opcode) || (!gpu::PM4DrawStats::harmless(packet.opcode) &&
                       !gpu::PM4DrawStats::ignoredName(packet.opcode) && !handled(packet.opcode));
            })!=gpu::PM4Error::none) return;
        auto& labels=gpu_labels();
        for (const auto& packet : reference_packets_) {
            const uint32_t* p=words.data()+packet.payloadWord;
            const size_t n=packet.payloadCount;
            const uint8_t op=uint8_t(packet.opcode);
            auto note=[&](size_t lo, uint32_t high_mask) {
                if (lo+1>=n) return;
                const uint64_t at=(p[lo]&~3U)|uint64_t(p[lo+1]&high_mask)<<32;
                if (at>=0x10000) labels.reference(at,op);
            };
            switch (op) {
            case 0x1e: case 0x37: case 0x3c: note(1,0xffffffffU); break;
            case 0x47: case 0x48: note(1,0xffffU); break;
            case 0x49: note(2,0xffffU); break;
            case 0x40: if ((p[0]&0xf)==1 || (p[0]&0xf)==2) note(1,0xffffffffU); note(3,0xffffffffU); break;
            case 0x50: note(1,0xffffU); note(3,0xffffU); break;
            default:
                for (size_t i=0;i+1<n;++i)
                    if (!(p[i]&3) && p[i+1]<=0xffff && (p[i]|uint64_t(p[i+1])<<32)>=0x10000) labels.reference(p[i]|uint64_t(p[i+1])<<32,op);
            }
        }
    }
    // Opcodes the collector runs (PM4DrawCollector::executeFramed): no address to note.
    static bool handled(uint32_t opcode) {
        switch (opcode) {
        case 0x11: case 0x12: case 0x15: case 0x26: case 0x27: case 0x2a: case 0x2d: case 0x35:
        case 0x69: case 0x76: case 0x79: return true;
        default: return false;
        }
    }
    // Validate before applying any effects, keeping only the packets that
    // can write to guest memory or raise an interrupt at retirement.
    bool collect_retirement(const std::vector<uint32_t>& words) {
        return gpu::decodePM4Type3IntoIf(words.data(),words.size(),retire_packets_,[](const gpu::PM4Packet& packet) {
            return packet.opcode==0x37 || packet.opcode==0x39 || packet.opcode==0x40 || packet.opcode==0x47 || packet.opcode==0x48 || packet.opcode==0x49;
        })==gpu::PM4Error::none;
    }
    // Apply the stored packets' effects in order, after the consumer.
    // Returns the EOP interrupts requested, or -1 on an unwritable address.
    int64_t retire(const std::vector<uint32_t>& words) {
        int64_t interrupts=0;
        using L=PS4GpuLabels;
        L::Source source=L::eop;
        auto store=[&](uint64_t address, uint64_t value, size_t bytes) {
            uint8_t wire[8]; ps4::put_le(wire,0,value,bytes);
            if (!memory_.write(address,wire,bytes)) return false;
            gpu_labels().record(address,value,uint8_t(bytes),source);
            return true;
        };
        // DATA_SEL: 1 = 32-bit data, 2 = 64-bit data, 3 = GPU clock counter.
        auto release=[&](uint64_t address, uint32_t data_sel, uint32_t int_sel, uint32_t lo, uint32_t hi) {
            if (data_sel==1 && !store(address,lo,4)) return false;
            if (data_sel==2 && !store(address,lo|uint64_t(hi)<<32,8)) return false;
            if (data_sel==3 && !store(address,uint64_t(std::chrono::steady_clock::now().time_since_epoch().count()),8)) return false;
            if (int_sel) ++interrupts;
            return true;
        };
        for (const auto& packet : retire_packets_) {
            const uint32_t* p=words.data()+packet.payloadWord;
            const size_t n=packet.payloadCount;
            bool ok=true;
            source=packet.opcode==0x49 ? L::release_mem : packet.opcode==0x48 ? L::eos : packet.opcode==0x37 ? L::write_data : L::eop;
            if (packet.opcode==0x47 && n>=5) // EVENT_WRITE_EOP
                ok=release(p[1]|uint64_t(p[2]&0xffff)<<32,p[2]>>29,(p[2]>>24)&3,p[3],p[4]);
            else if (packet.opcode==0x49 && n>=6) // RELEASE_MEM
                ok=release(p[2]|uint64_t(p[3]&0xffff)<<32,p[1]>>29,(p[1]>>24)&3,p[4],p[5]);
            else if (packet.opcode==0x48 && n>=4 && (p[2]>>29)==2) // EVENT_WRITE_EOS, store data
                ok=store(p[1]|uint64_t(p[2]&0xffff)<<32,p[3],4);
            else if (packet.opcode==0x37 && n>=3) { // WRITE_DATA, DST_SEL memory
                const uint32_t dst=(p[0]>>8)&0xf;
                if (dst==1 || dst==2 || dst==5)
                    for (size_t i=3;ok && i<n;++i) ok=store((p[1]|uint64_t(p[2])<<32)+4*(i-3),p[i],4);
            }
            else if (packet.opcode==0x40) { // COPY_DATA into memory (a label or counter)
                const int copied=gpu::PM4DrawCollector::copyData(p,n,
                    [this](uint64_t a, void* d, size_t b) { return memory_.read(a,d,b); },
                    [this](uint64_t a, const void* d, size_t b) { return memory_.write(a,d,b); });
                ok=copied>=0;
                if (copied>0 && n>=5) {
                    const uint64_t at=p[3]|uint64_t(p[4])<<32; const size_t bytes=(p[0]>>16)&1 ? 8 : 4;
                    uint8_t wire[8]{};
                    if (memory_.read(at,wire,bytes)) gpu_labels().record(at,ps4::get_le(wire,bytes),uint8_t(bytes),L::copy_data);
                }
            }
            else if (packet.opcode==0x39 && n>=2) { // MEM_SEMAPHORE: a 64-bit counter
                // SEM_SEL 6 signals (+1, or 1 with SIGNAL_TYPE write), 7 waits
                // (-1 once above 0; at 0 the GPU would wait for the CPU's
                // signal: work here retires at submission, so it goes on).
                const uint64_t at=(p[0]&~7U)|uint64_t(p[1]&0xff)<<32;
                const uint32_t select=p[1]>>29;
                uint8_t wire[8]{};
                if ((select==6 || select==7) && !memory_.read(at,wire,8)) return -1;
                const uint64_t count=ps4::get_le(wire,8);
                if (select==6) ok=store(at,(p[1]>>20)&1 ? 1 : count+1,8);
                else if (select==7 && count) ok=store(at,count-1,8);
            }
            if (!ok) return -1;
        }
        return interrupts;
    }
    // Under capture_lock_ (with lock_ held too when the capture starts or ends).
    void end_capture(const std::string& why) {
        if (!capture_) return;
        if (!why.empty()) capture_->note(why);
        const bool ok=capture_->ok();
        char text[160];
        std::snprintf(text,sizeof text,"%s%.1f Mio, %u images%s%s",ok ? "terminée : " : "échouée (écriture) : ",
                      double(capture_->bytes())/(1<<20),capture_flips_,why.empty() ? "" : ", ",why.c_str());
        capture_state_=text;
        capture_->close(); capture_.reset();
        capturing_=false;
        if (renderer_) { renderer_->onDraw=nullptr; renderer_->onDispatch=nullptr; }
    }
    PS4GuestMemory& memory_;
    gpu::GCNMemory guest_;
    std::mutex capture_lock_; // the renderer's worker threads read memory too
    std::atomic<bool> capturing_{false};
    std::unique_ptr<gpu::PM4CaptureWriter> capture_;
    std::unique_ptr<gpu::PM4ResourceScanner> capture_scanner_;
    std::string capture_path_, capture_state_;
    uint32_t capture_frames_=0, capture_flips_=0;
    bool capture_armed_=false;
    std::unique_ptr<gpu::PM4SoftwareRenderer> renderer_;
    std::mutex lock_;
    std::deque<Job> jobs_;
    std::vector<gpu::PM4Packet> retire_packets_; // Under lock_.
    std::vector<gpu::PM4Packet> reference_packets_; // Under lock_.
    uint64_t next_=1;
    uint32_t kind_=none;
    bool sealed_=false, failed_=false;
    std::atomic<uint64_t> submit_generation_{0}, submit_since_ns_{0}, submit_words_{0};
    std::atomic<uint32_t> submit_stage_{0}, submit_buffers_{0};
    std::atomic<uint64_t> compute_spans_run_{0}; // compute ring spans given to the host backend
    void* host_context_=nullptr;
    HostConsumer host_consumer_=nullptr;
};
}
