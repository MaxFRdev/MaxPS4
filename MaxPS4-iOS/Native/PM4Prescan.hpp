// Resource scans of a run of draws on other threads, ahead of their encoding.
//
// The submission thread spent ~40 % of its time in PM4ResourceScanner (8 us
// of 17 a draw in Sleeping Dogs), one draw after another. The bridge holds
// a submission's draws back in runs (none across a compute dispatch or a
// guest write), hands each run here, then encodes it in order: a draw the
// workers scanned is taken as a remembered scan (PM4ResourceScanner::adopt),
// which recall checks against its code and every byte it read, so a scan
// made before an earlier draw was encoded stands only if nothing it read
// changed. A draw no worker has started is claimed and scanned as before.
#pragma once

#include "PM4ResourceScan.hpp"
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace maxps4::gpu {
class PM4Prescan {
public:
    using Read = std::function<bool(std::uint64_t, void*, std::size_t)>;
    // Per draw: whether its pipeline runs the pixel program, and the pixel
    // program's table loads (PM4ResourceScanner::tableLoads), as encode sets them.
    struct Job { bool pixel = true; const std::vector<std::uint64_t>* table = nullptr; };

    // `read` is called from the workers: it must be safe on any thread.
    PM4Prescan(Read read, unsigned workers, bool captureImages) : read_(std::move(read)) {
        for (unsigned k = 0; k < workers; ++k) {
            auto worker = std::make_unique<Worker>();
            worker->memory = GCNMemory{[this](std::uint64_t a, void* d, std::size_t n) { return read_(a, d, n); },
                                       [](std::uint64_t, const void*, std::size_t) { return true; }}; // lanes' stores dropped
            worker->scanner = std::make_unique<PM4ResourceScanner>(worker->memory, captureImages);
            worker->scanner->useRecall = false; // its scans go to the renderer's scanner
            workers_.push_back(std::move(worker));
        }
        for (auto& worker : workers_) worker->thread = std::thread([this, w = worker.get()] { run(*w); });
    }
    ~PM4Prescan() {
        finish();
        { std::lock_guard<std::mutex> lock(mutex_); stop_ = true; }
        wake_.notify_all();
        for (auto& worker : workers_) worker->thread.join();
    }
    PM4Prescan(const PM4Prescan&) = delete;
    PM4Prescan& operator=(const PM4Prescan&) = delete;

    // Starts scanning draws[0, count): they must stay in place until finish().
    void start(const PM4Draw* draws, std::vector<Job> jobs, bool exports) {
        finish();
        std::lock_guard<std::mutex> lock(mutex_);
        draws_ = draws; jobs_ = std::move(jobs); exports_ = exports;
        count_ = jobs_.size();
        slots_.reset(new Slot[count_]);
        next_.store(0, std::memory_order_relaxed);
        live_ = true;
        ++generation_;
        wake_.notify_all();
    }
    // The scan of draws[k] if a worker made it; false otherwise, the draw then
    // the caller's to scan. One a worker is still making is not waited for
    // (a worker preempted mid-scan held the submission thread for
    // milliseconds in the replay): the worker drops it when done.
    bool take(std::size_t k, PM4ResourceScanner::Prepared& out) {
        if (k >= count_) return false;
        Slot& slot = slots_[k];
        int state = slot.state.load(std::memory_order_acquire);
        while (state != done) {
            if (state == taken) return false;
            if (slot.state.compare_exchange_weak(state, taken, std::memory_order_acq_rel)) return false;
        }
        out = std::move(slot.prepared);
        slot.state.store(taken, std::memory_order_relaxed);
        return true;
    }
    // Waits until no worker reads the draws any more.
    void finish() {
        std::unique_lock<std::mutex> lock(mutex_);
        if (!live_) return;
        live_ = false;
        next_.store(count_, std::memory_order_relaxed);
        idle_.wait(lock, [&] { return active_ == 0; });
    }
    const PM4Draw* draws() const { return live_ ? draws_ : nullptr; }
    std::size_t count() const { return live_ ? count_ : 0; }
    std::atomic<unsigned> scanned{0}, dropped{0};

private:
    enum : int { free = 0, scanning = 1, done = 2, taken = 3 };
    struct Slot { std::atomic<int> state{free}; PM4ResourceScanner::Prepared prepared; };
    struct Worker { GCNMemory memory; std::unique_ptr<PM4ResourceScanner> scanner; std::thread thread; };
    void run(Worker& w) {
        std::uint64_t seen = 0;
        for (;;) {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait(lock, [&] { return stop_ || (live_ && generation_ != seen); });
            if (stop_) return;
            seen = generation_;
            ++active_;
            const PM4Draw* draws = draws_;
            const std::size_t count = count_;
            lock.unlock();
            for (;;) {
                const std::size_t k = next_.fetch_add(1, std::memory_order_relaxed);
                if (k >= count) break;
                Slot& slot = slots_[k];
                int state = free;
                if (!slot.state.compare_exchange_strong(state, scanning, std::memory_order_acq_rel)) continue;
                w.scanner->tableLoads = jobs_[k].table;
                w.scanner->vertexExportsWanted = exports_;
                w.scanner->prepare(draws[k], jobs_[k].pixel, slot.prepared);
                w.scanner->tableLoads = nullptr;
                state = scanning;
                if (slot.state.compare_exchange_strong(state, done, std::memory_order_acq_rel)) scanned.fetch_add(1, std::memory_order_relaxed);
                else { slot.prepared = {}; ++dropped; } // taken meanwhile: the caller scanned it
            }
            lock.lock();
            if (--active_ == 0) idle_.notify_all();
        }
    }
    Read read_;
    std::vector<std::unique_ptr<Worker>> workers_;
    std::mutex mutex_;
    std::condition_variable wake_, idle_;
    bool stop_ = false, live_ = false, exports_ = false;
    std::uint64_t generation_ = 0;
    unsigned active_ = 0;
    const PM4Draw* draws_ = nullptr;
    std::vector<Job> jobs_;
    std::size_t count_ = 0;
    std::unique_ptr<Slot[]> slots_;
    std::atomic<std::size_t> next_{0};
};
} // namespace maxps4::gpu
