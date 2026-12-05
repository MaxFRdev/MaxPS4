#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>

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
} // namespace maxps4::gpu
