#include "../Native/maxps4_ps4_gnm_queue.h"
#include "../Native/maxps4_ps4_gnm.h"
#include "GuestELFFixture.h"
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <unistd.h>
using namespace maxps4;
namespace {
void benchmark(bool withSync) {
    GuestELF image;
    auto file = guest_test::elf(40, 2, true);
    guest_test::put(file, 0x20000, 160, 8);
    assert(image.load(file.data(), file.size(), 6) == 0);
    PS4GuestMemory memory(image);
    constexpr uint64_t addresses = 0x10000, sizes = 0x10080, label = 0x10100, stream = 0x11000;
    auto put = [&](uint64_t at, uint64_t value, size_t bytes) {
        uint8_t wire[8]{};
        ps4::put_le(wire, 0, value, bytes);
        assert(memory.write(at, wire, bytes));
    };
    for (const unsigned packets : {64u, 1000u}) for (const unsigned buffers : {1u, 4u}) {
        const unsigned syncWords = withSync ? 6 : 0;
        const unsigned bytes = (packets * 3 + syncWords) * 4;
        std::vector<uint8_t> commands(bytes);
        for (unsigned i = 0; i < packets; ++i) {
            ps4::put_le(commands.data(), i * 12, 0xc0012d00, 4);
            ps4::put_le(commands.data(), i * 12 + 4, i + 3, 4);
            ps4::put_le(commands.data(), i * 12 + 8, 2, 4);
        }
        if (withSync) {
            const uint32_t eop[] = {0xc0044700, 0x504, uint32_t(label), (1u << 29) | (2u << 24), 0x1234, 0};
            for (unsigned i = 0; i < syncWords; ++i) ps4::put_le(commands.data(), packets * 12 + i * 4, eop[i], 4);
        }
        for (unsigned i = 0; i < buffers; ++i) {
            const uint64_t at = stream + i * bytes;
            assert(memory.write(at, commands.data(), commands.size()));
            put(addresses + 8 * i, at, 8);
            put(sizes + 4 * i, bytes, 4);
        }
        struct Host { size_t words; uint32_t lastCount; unsigned syncWords, calls = 0; };
        Host host{size_t(bytes / 4) * buffers, packets + 2, syncWords};
        PS4GnmQueue queue(memory);
        assert(queue.host_consumer(&host, +[](void* context, const uint32_t* words, size_t count) -> int32_t {
            auto& host = *static_cast<Host*>(context);
            assert(count == host.words && words[0] == 0xc0012d00 && words[count - 2 - host.syncWords] == host.lastCount);
            ++host.calls;
            return 0;
        }) == 0 && queue.backend(PS4GnmQueue::host) == 0);
        const unsigned repeats = packets == 64 ? 16000 : 2500;
        const auto start = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < repeats; ++i) {
            uint32_t interrupts = 0;
            assert(queue.submit(buffers, addresses, sizes, 0, 0, &interrupts) == 0);
            assert(interrupts == (withSync ? buffers : 0));
        }
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start).count() / repeats;
        assert(host.calls == repeats);
        uint8_t written[4]{};
        assert(memory.read(label, written, sizeof written) && ps4::get_le(written, sizeof written) == (withSync ? 0x1234 : 0));
        std::printf("GNM %s: %u buffers %u draws/buffer %.3f us/submission\n",
                    withSync ? "benchmark-sync" : "benchmark", buffers, packets, us);
    }
}
// A whole frame of a big scene: Sleeping Dogs' city submits one command buffer
// of 74065 words and about 13500 packets. Refusing it left the game waiting
// for the label at its end.
void large_submission() {
    GuestELF image;
    auto file = guest_test::elf(40, 2, true);
    guest_test::put(file, 0x80000, 160, 8);
    assert(image.load(file.data(), file.size(), 6) == 0);
    PS4GuestMemory memory(image);
    constexpr uint64_t addresses = 0x10000, sizes = 0x10080, label = 0x10100, stream = 0x11000;
    std::vector<uint32_t> words;
    for (unsigned i = 0; i < 15000; ++i) words.insert(words.end(), {0xc0031000, i, 0, 0, 0}); // NOPs
    words.insert(words.end(), {0xc0044700, 0x504, uint32_t(label), (1u << 29) | (2u << 24), 0x1234, 0});
    uint8_t wire[8]{};
    ps4::put_le(wire, 0, stream, 8); assert(memory.write(addresses, wire, 8));
    ps4::put_le(wire, 0, words.size() * 4, 4); assert(memory.write(sizes, wire, 4));
    assert(memory.write(stream, words.data(), words.size() * 4));
    struct Host { size_t words = 0; } host;
    PS4GnmQueue queue(memory);
    assert(queue.host_consumer(&host, +[](void* context, const uint32_t*, size_t count) -> int32_t {
        static_cast<Host*>(context)->words = count; return 0;
    }) == 0);
    for (const uint32_t kind : {PS4GnmQueue::null, PS4GnmQueue::host}) {
        ps4::put_le(wire, 0, 0, 4); assert(memory.write(label, wire, 4));
        uint32_t interrupts = 0;
        assert(queue.backend(kind) == 0 && queue.submit(1, addresses, sizes, 0, 0, &interrupts) == 0 && interrupts == 1);
        assert(memory.read(label, wire, 4) && ps4::get_le(wire, 4) == 0x1234);
    }
    assert(host.words == words.size() && words.size() > 74065);
    std::puts("PASS GNM large submission: 75006 words, 15001 packets, label written");
}
}

int main(int argc, char** argv) {
    const bool withSync = argc > 1 && std::strcmp(argv[1], "--benchmark-sync") == 0;
    if (withSync || (argc > 1 && std::strcmp(argv[1], "--benchmark") == 0)) {
        benchmark(withSync);
        return 0;
    }
    large_submission();
    GuestELF image; auto file=guest_test::elf(40,2,true);
    guest_test::put(file,4096,160,8); assert(image.load(file.data(),file.size(),6)==0);
    PS4GuestMemory memory(image); PS4Gnm writer(memory); PS4GnmQueue queue(memory), other(memory);
    constexpr uint64_t base=0x10000, addresses=base+0x100, sizes=base+0x180;
    auto put=[&](uint64_t at,uint64_t value,size_t bytes) {
        uint8_t wire[8]{}; ps4::put_le(wire,0,value,bytes); assert(memory.write(at,wire,bytes));
    };
    auto submit=[&] { return queue.submit(1,addresses,sizes,0,0); };
    put(addresses,base,8); put(sizes,28,4); assert(writer.draw_auto(base,7,3,0)==0);
    assert(!queue.allowed() && submit()==PS4GnmQueue::error(0x10ff));
    assert(queue.done()==PS4GnmQueue::error(0x10ff));
    assert(queue.backend(true)==0 && queue.allowed()==1 && !other.allowed());
    assert(queue.submit(0,addresses,sizes,0,0)==PS4GnmQueue::error(0x1000));
    assert(queue.submit(17,addresses,sizes,0,0)==PS4GnmQueue::error(0x1000));
    assert(queue.submit(1,UINT64_MAX,sizes,0,0)==PS4GnmQueue::error(0x1000));
    assert(queue.submit(1,addresses,sizes,addresses,sizes)==PS4GnmQueue::error(0x3fff));
    for(auto size:{0U,3U,uint32_t(PS4GnmQueue::word_limit)*4+4}) {
        put(sizes,size,4); assert(submit()==PS4GnmQueue::error(0x1000));
    }
    put(sizes,28,4);
    put(base,0xc03f2d00,4); assert(submit()==PS4GnmQueue::error(0x3013));
    assert(writer.draw_auto(base,7,3,0)==0);
    assert(writer.vgt(base+0x40,3,63,0,0)==0);
    put(addresses,base+0x40,8); put(sizes,12,4); assert(submit()==PS4GnmQueue::error(0x3fff));
    put(addresses,base,8); put(sizes,28,4); assert(submit()==0);
    maxps4_gnm_submission info{}; assert(queue.snapshot(info,nullptr,0)==0 && info.word_count==7 && info.draw_count==1);
    const uint64_t first=info.ticket;
    uint32_t words[8]{}; words[0]=0x12345678;
    assert(queue.snapshot(info,words,6)==-EINVAL && info.ticket==0 && words[0]==0x12345678);
    put(base+4,99,4); assert(queue.snapshot(info,words,8)==0 && words[1]==3); // owned immutable copy
    assert(queue.complete(first+1,true)==-EINVAL && queue.allowed()==1);
    assert(writer.draw_auto(base,7,3,0)==0);
    for(int i=0;i<3;++i) assert(submit()==0);
    assert(!queue.allowed() && submit()==PS4GnmQueue::error(0x1001));
    assert(queue.done()==0 && !queue.allowed());
    assert(queue.complete(first,true)==0 && !queue.allowed()); // sealed until ALL queued work is done
    assert(queue.complete(first,true)==-EINVAL);
    for(int i=0;i<3;++i) { assert(queue.snapshot(info,words,8)==0); assert(queue.complete(info.ticket,true)==0); }
    assert(queue.allowed()==1 && queue.snapshot(info,nullptr,0)==-EAGAIN);
    // Two DCBs, one submission. Validate all before publication.
    put(addresses+8,base,8); put(sizes+4,28,4);
    put(addresses+8,UINT64_MAX-3,8);
    assert(queue.submit(2,addresses,sizes,0,0)==PS4GnmQueue::error(0x1000));
    assert(queue.snapshot(info,nullptr,0)==-EAGAIN);
    // Contiguous bytes would make valid PM4 if concatenated, but each DCB
    // must frame on its own before any work can be published.
    put(sizes,4,4); put(addresses+8,base+4,8); put(sizes+4,24,4);
    assert(queue.submit(2,addresses,sizes,0,0)==PS4GnmQueue::error(0x3013));
    assert(queue.snapshot(info,nullptr,0)==-EAGAIN);
    put(sizes,28,4); put(sizes+4,28,4);
    put(addresses+8,base,8);
    assert(queue.submit(2,addresses,sizes,0,0)==0);
    assert(queue.snapshot(info,nullptr,0)==0 && info.draw_count==2 && info.word_count==14);
    const auto old=info.ticket; assert(queue.backend(false)==0 && queue.complete(old,true)==-EINVAL);
    assert(queue.backend(true)==0 && submit()==0);
    assert(queue.snapshot(info,nullptr,0)==0 && info.ticket>old);
    assert(submit()==0);
    assert(queue.complete(info.ticket,false)==0 && !queue.allowed());
    assert(queue.snapshot(info,nullptr,0)==-EAGAIN);
    assert(submit()==PS4GnmQueue::error(0x10ff));
    assert(queue.backend(true)==0 && submit()==0);
    assert(queue.snapshot(info,nullptr,0)==0); const auto beforeReset=info.ticket;
    queue.reset(); assert(!queue.allowed() && queue.complete(beforeReset,true)==-EINVAL);
    assert(queue.backend(true)==0);
    // Host snapshots/completions can progress independently of guest dispatch.
    std::thread consumer([&] {
        for(int i=0;i<100;++i) {
            maxps4_gnm_submission next{}; uint32_t copied[7]{};
            while(queue.snapshot(next,copied,7)==-EAGAIN) std::this_thread::yield();
            assert(next.ticket>beforeReset && copied[1]==3);
            assert(queue.complete(next.ticket,true)==0);
        }
    });
    for(int i=0;i<100;++i) {
        int64_t result;
        do { result=submit(); if(result) { assert(result==PS4GnmQueue::error(0x1001)); std::this_thread::yield(); } } while(result);
    }
    consumer.join(); assert(queue.snapshot(info,nullptr,0)==-EAGAIN);
    std::puts("PASS GNM bounded owned queue: validation, immutable multi-DCB copies, FIFO, sealing, failure, reset and concurrency");
    // Null backend: a draw, EVENT_WRITE_EOP (32-bit label, interrupt), RELEASE_MEM
    // (64-bit label, no interrupt), WRITE_DATA to memory, EOS and COPY_DATA
    // (an immediate, then the WRITE_DATA label just retired); CCB ignored.
    constexpr uint64_t labels=base+0x200;
    assert(queue.backend(7)==-EINVAL && queue.backend(PS4GnmQueue::null)==0 && queue.null_backend());
    assert(writer.draw_auto(base,7,3,0)==0);
    const uint32_t sync[]={
        0xc0044700,0x504,uint32_t(labels),(1U<<29)|(2U<<24),0x1234,0,
        0xc0054900,0x504,2U<<29,uint32_t(labels+8),0,0x89abcdef,0x01234567,
        0xc0033700,5U<<8,uint32_t(labels+16),0,0x55,
        0xc0034800,0x504,uint32_t(labels+24),2U<<29,0x77,
        0xc0044000,5U|5U<<8,0xfeed,0,uint32_t(labels+40),0,
        0xc0044000,1U|5U<<8,uint32_t(labels+16),0,uint32_t(labels+48),0,
        // MEM_SEMAPHORE: signal labels+56 twice, wait on it once, then wait
        // on labels+64 at 0 (a wait the CPU never signalled), then write 1
        // to labels+72 (SIGNAL_TYPE write).
        0xc0013900,uint32_t(labels+56),6U<<29,
        0xc0013900,uint32_t(labels+56),6U<<29,
        0xc0013900,uint32_t(labels+56),7U<<29,
        0xc0013900,uint32_t(labels+64),7U<<29,
        0xc0013900,uint32_t(labels+72),(6U<<29)|(1U<<20)};
    for(size_t i=0;i<sizeof(sync)/4;++i) put(base+28+4*i,sync[i],4);
    put(labels+56,0,8); put(labels+64,0,8); put(labels+72,5,8);
    put(sizes,28+sizeof(sync),4);
    uint32_t interrupts=9;
    assert(queue.submit(1,addresses,sizes,addresses,sizes,&interrupts)==0 && interrupts==1);
    auto get=[&](uint64_t at,size_t bytes) { uint8_t wire[8]{}; assert(memory.read(at,wire,bytes)); return ps4::get_le(wire,bytes); };
    assert(get(labels,4)==0x1234 && get(labels+8,8)==0x0123456789abcdefULL && get(labels+16,4)==0x55 && get(labels+24,4)==0x77);
    assert(get(labels+40,4)==0xfeed && get(labels+48,4)==0x55);
    assert(get(labels+56,8)==1 && get(labels+64,8)==0 && get(labels+72,8)==1);
    // Each retired label is recorded for the stop report, with its source.
    {
        maxps4::PS4GpuLabels::Entry e;
        auto& recorded=maxps4::gpu_labels();
        assert(recorded.find(labels,4,e) && e.value==0x1234 && e.source==maxps4::PS4GpuLabels::eop);
        assert(recorded.find(labels+8,8,e) && e.value==0x0123456789abcdefULL && e.source==maxps4::PS4GpuLabels::release_mem);
        assert(recorded.find(labels+16,4,e) && e.source==maxps4::PS4GpuLabels::write_data);
        assert(recorded.find(labels+24,4,e) && e.value==0x77 && e.source==maxps4::PS4GpuLabels::eos);
        assert(recorded.find(labels+48,4,e) && e.value==0x55 && e.source==maxps4::PS4GpuLabels::copy_data);
    }
    assert(queue.snapshot(info,nullptr,0)==-EAGAIN && queue.allowed()==1 && queue.done()==0 && queue.allowed()==1);
    // A flip needs the trailing 64-dword prepareFlip NOP; it reports its label.
    PS4GnmQueue::PreparedFlip flip;
    assert(queue.submit(1,addresses,sizes,0,0,&interrupts,&flip)==PS4GnmQueue::error(0x1000));
    constexpr uint64_t flipped=base+0x400; // a copy with room for the 256-byte tail
    assert(writer.draw_auto(flipped,7,3,0)==0);
    for(size_t i=0;i<sizeof(sync)/4;++i) put(flipped+28+4*i,sync[i],4);
    put(addresses,flipped,8);
    const uint64_t tail=flipped+28+sizeof(sync);
    put(tail,0xc03e1000,4); put(tail+4,0x68750778,4); put(tail+8,uint32_t(labels+32),4); put(tail+12,0,4); put(tail+16,0x99,4);
    for(uint64_t at=tail+20;at<tail+256;at+=4) put(at,0,4);
    put(sizes,28+sizeof(sync)+256,4);
    assert(queue.submit(1,addresses,sizes,0,0,&interrupts,&flip)==0 && interrupts==1);
    assert(flip.label && !flip.interrupt && flip.address==labels+32 && flip.value==0x99);
    put(tail+4,0x68750781,4); put(tail+12,0xffff0000,4);
    assert(queue.submit(1,addresses,sizes,0,0,&interrupts,&flip)==0 && flip.label && flip.interrupt && flip.address==labels+32);
    put(tail+4,0x68750777,4);
    assert(queue.submit(1,addresses,sizes,0,0,&interrupts,&flip)==0 && !flip.label && !flip.interrupt);
    put(tail+4,0x12345678,4);
    assert(queue.submit(1,addresses,sizes,0,0,&interrupts,&flip)==PS4GnmQueue::error(0x1000));
    put(addresses,base,8); put(sizes,28+sizeof(sync),4);
    put(base+28+8,UINT64_MAX-3,4); put(base+28+12,(1U<<29)|0xffff,4);
    assert(queue.submit(1,addresses,sizes,0,0,&interrupts)==PS4GnmQueue::error(0x1000));
    // Software backend: same retirement, and the draw reaches the renderer
    // (skipped here: no colour target is bound).
    put(addresses,base,8); put(sizes,28+sizeof(sync),4); put(base+28+8,uint32_t(labels),4); put(base+28+12,(1U<<29)|(2U<<24),4);
    assert(queue.backend(4)==-EINVAL && queue.backend(PS4GnmQueue::software)==0 && queue.null_backend());
    assert(queue.software_stats().draws==0);
    assert(queue.submit(1,addresses,sizes,0,0,&interrupts)==0 && interrupts==1);
    const auto stats=queue.software_stats();
    assert(stats.draws==1 && stats.skipped==1 && stats.failed==0 && stats.error.empty());
    // A capture of the software backend (boot probe): armed, it starts at the
    // next displayed frame, records the collector state, each submission and
    // each flip, and ends after the frames asked for.
    {
        const std::string path="/tmp/maxps4-gnm-queue-capture-"+std::to_string(getpid())+".mxcap";
        assert(queue.capture_start("",1)==-EINVAL && queue.capture_start(path,0)==-EINVAL);
        assert(queue.capture_flip(0x500000,16,8).empty()); // nothing armed
        assert(queue.capture_start(path,1)==0);
        assert(queue.capture_flip(0x500000,16,8)=="en cours");
        assert(queue.submit(1,addresses,sizes,0,0,&interrupts)==0 && interrupts==1);
        assert(queue.capture_flip(0x500000,16,8).rfind("terminée : ",0)==0);
        assert(queue.submit(1,addresses,sizes,0,0,&interrupts)==0); // after the end: not recorded
        const auto capture=gpu::PM4Capture::load(path);
        assert(capture.error.empty());
        std::vector<uint32_t> kinds;
        for(const auto& r:capture.records) if(r.kind!=3 && r.kind!=6) kinds.push_back(r.kind);
        assert((kinds==std::vector<uint32_t>{1,4,2,4}));
        assert(capture.records[1].b==0x500000 && capture.records[1].a==(16U|8U<<16));
        std::remove(path.c_str());
        std::puts("PASS GNM software backend capture: state, submissions and flips between two displayed frames");
    }
    assert(queue.backend(PS4GnmQueue::diagnostic)==0 && !queue.null_backend() && queue.software_stats().draws==0);
    // Host completion precedes synchronization retirement, and a failed GPU
    // submission must not publish labels/events or accept further work.
    struct HostState { PS4GuestMemory* memory; uint64_t label; unsigned calls=0; bool fail=false; } host{&memory,labels};
    auto consume=+[](void* context,const uint32_t* words,size_t count)->int32_t {
        auto& h=*static_cast<HostState*>(context);
        assert(words && count>7 && words[0]==0xc0012d00);
        uint8_t wire[8]{}; assert(h.memory->read(h.label,wire,sizeof wire));
        assert(ps4::get_le(wire,8)==0); // EOP has not retired yet.
        ++h.calls; return h.fail ? -EIO : 0;
    };
    assert(queue.host_consumer(&host,consume)==0 && queue.backend(PS4GnmQueue::host)==0);
    assert(queue.null_backend() && queue.host_consumer(nullptr,nullptr)==-EBUSY);
    put(labels,0,8);
    uint8_t label_bytes[8]{};
    assert(queue.submit(1,addresses,sizes,0,0,&interrupts)==0 && interrupts==1 && host.calls==1);
    assert(memory.read(labels,label_bytes,sizeof label_bytes) && ps4::get_le(label_bytes,8)!=0);
    // An asynchronous compute ring span reaches the consumer too, before its labels.
    put(labels,0,8);
    assert(queue.compute(base,28+sizeof(sync))==1 && host.calls==2 && queue.compute_spans_run()==1);
    assert(memory.read(labels,label_bytes,sizeof label_bytes) && ps4::get_le(label_bytes,8)!=0);
    // A compute span with a truncated packet must not call or retire work.
    put(labels,0,8);
    assert(queue.compute(base,24+sizeof(sync))==0 && host.calls==2 && queue.compute_spans_run()==1);
    assert(get(labels,8)==0);
    put(labels,0,8); host.fail=true;
    assert(queue.submit(1,addresses,sizes,0,0,&interrupts)==PS4GnmQueue::error(0x10ff));
    assert(interrupts==0 && host.calls==3 && queue.allowed()==0);
    assert(memory.read(labels,label_bytes,sizeof label_bytes) && ps4::get_le(label_bytes,8)==0);
    assert(queue.submit(1,addresses,sizes,0,0)==PS4GnmQueue::error(0x10ff) && host.calls==3);
    assert(queue.backend(PS4GnmQueue::none)==0 && queue.backend(PS4GnmQueue::host)==-EINVAL);
    assert(queue.host_consumer(&host,consume)==0 && queue.backend(PS4GnmQueue::host)==0);
    queue.reset(); assert(queue.backend(PS4GnmQueue::host)==-EINVAL);
    std::puts("PASS GNM host backend: synchronous consumer, GPU-before-label ordering, failure latch, detach and reset");
    std::puts("PASS GNM null backend: label writes, EOP interrupt count, no ticket, CCB ignored, prepareFlip label/interrupt, bad address refused");
}
