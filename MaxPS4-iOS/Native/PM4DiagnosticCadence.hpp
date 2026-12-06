#pragma once
#include <chrono>

namespace maxps4::gpu {
// A time-based diagnostic budget: the number of PM4 submissions per frame
// varies widely. Call under the bridge mutex, using the monotonic clock.
class PM4DiagnosticCadence {
public:
    using Clock = std::chrono::steady_clock;
    bool take(Clock::time_point now) {
        if (now < next_) return false;
        next_ = now + std::chrono::seconds(1);
        return true;
    }
private:
    Clock::time_point next_ = Clock::time_point::min();
};
} // namespace maxps4::gpu
