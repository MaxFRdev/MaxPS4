#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <utility>

namespace maxps4::gpu {
// Read and updated under the compiler queue mutex. A deferred draw promotes
// its pipeline and each library the pipeline is still waiting for.
class PM4CompilePriority {
public:
    std::int64_t lastRequested() const { return lastRequested_; }

    void requestAt(std::int64_t when) {
        lastRequested_ = std::max(lastRequested_, when);
        for (const auto& stage : stages_) {
            if (const auto library = stage.lock()) library->promote(lastRequested_);
        }
    }

    void waitFor(unsigned stage, const std::shared_ptr<PM4CompilePriority>& library) {
        stages_[stage] = library;
        library->promote(lastRequested_);
    }

private:
    void promote(std::int64_t when) { lastRequested_ = std::max(lastRequested_, when); }
    std::int64_t lastRequested_ = 0;
    std::array<std::weak_ptr<PM4CompilePriority>, 2> stages_;
};
// Keep recency priority without starving old jobs. Ties keep enqueue order.
template<class Queue>
auto pm4NextCompile(Queue& queue, unsigned& priorityStarts) {
    constexpr unsigned fifoInterval = 4;
    if (++priorityStarts == fifoInterval) {
        priorityStarts = 0;
        return queue.begin();
    }
    return std::max_element(queue.begin(), queue.end(), [](const auto& a, const auto& b) {
        return (a.wanted ? a.wanted->lastRequested() : 0) <
               (b.wanted ? b.wanted->lastRequested() : 0);
    });
}

// Default-optimisation jobs run one at a time. A fallback is the first
// usable build of its pipeline, so it can start while size builds are pending.
// Upgrades already have a working build; bound how many can retain sources.
// All access is under the compiler queue mutex.
class PM4DefaultCompileQueue {
public:
    using Job = std::function<void()>;
    static constexpr std::size_t upgradeLimit = 512;

    void deferFallback(Job job) { fallbacks_.push_back(std::move(job)); }
    void deferUpgrade(Job job) {
        upgrades_.push_back(std::move(job));
        if (upgrades_.size() > upgradeLimit) { upgrades_.pop_front(); ++dropped_; }
    }
    Job take(bool upgradesAllowed) {
        auto& queue = fallbacks_.empty() && upgradesAllowed ? upgrades_ : fallbacks_;
        if (queue.empty()) return {};
        Job job = std::move(queue.front());
        queue.pop_front();
        return job;
    }
    std::size_t fallbacks() const { return fallbacks_.size(); }
    std::size_t upgrades() const { return upgrades_.size(); }
    unsigned dropped() const { return dropped_; }

private:
    std::deque<Job> fallbacks_, upgrades_;
    unsigned dropped_ = 0;
};
} // namespace maxps4::gpu
