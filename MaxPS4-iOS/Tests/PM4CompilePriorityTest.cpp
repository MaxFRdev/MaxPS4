#include "../Native/PM4CompilePriority.hpp"
#include <cassert>
#include <cstdio>
#include <deque>

int main() {
    using maxps4::gpu::PM4CompilePriority;
    auto sharedVertex = std::make_shared<PM4CompilePriority>();
    auto loadingPixel = std::make_shared<PM4CompilePriority>();
    auto scenePixel = std::make_shared<PM4CompilePriority>();
    PM4CompilePriority loading, scene, competingLibrary;

    loading.requestAt(10);
    loading.waitFor(0, sharedVertex);
    loading.waitFor(1, loadingPixel);
    assert(sharedVertex->lastRequested() == 10 && loadingPixel->lastRequested() == 10);

    competingLibrary.requestAt(20);
    scene.requestAt(30);
    scene.waitFor(0, sharedVertex);
    scene.waitFor(1, scenePixel);
    assert(sharedVertex->lastRequested() == 30 && scenePixel->lastRequested() == 30);
    assert(sharedVertex->lastRequested() > competingLibrary.lastRequested());
    assert(loadingPixel->lastRequested() == 10);

    scene.requestAt(40);
    loading.requestAt(35);
    assert(sharedVertex->lastRequested() == 40 && scenePixel->lastRequested() == 40);
    assert(loadingPixel->lastRequested() == 35);

    const std::weak_ptr<PM4CompilePriority> finishedVertex = sharedVertex;
    sharedVertex.reset();
    assert(finishedVertex.expired());
    scene.requestAt(50);
    assert(scene.lastRequested() == 50 && scenePixel->lastRequested() == 50);
    struct Queued { std::shared_ptr<PM4CompilePriority> wanted; int id; };
    std::deque<Queued> queue{{nullptr, 0}};
    unsigned starts = 0;
    for (int id = 1; id <= 4; ++id) {
        auto recent = std::make_shared<PM4CompilePriority>();
        recent->requestAt(100 + id);
        queue.push_back({recent, id});
        const auto next = maxps4::gpu::pm4NextCompile(queue, starts);
        assert(next->id == (id < 4 ? id : 0));
        queue.erase(next);
    }
    assert(maxps4::gpu::pm4NextCompile(queue, starts)->id == 4);
    queue.push_back({queue.front().wanted, 5});
    assert(maxps4::gpu::pm4NextCompile(queue, starts)->id == 4);

    // The failed size builds can be retried even during a wave of new size
    // builds, and a full queue of optional upgrades cannot evict them.
    maxps4::gpu::PM4DefaultCompileQueue defaults;
    int last = -1;
    defaults.deferFallback([&] { last = -2; });
    for (int id = 0; id < 666; ++id) defaults.deferUpgrade([&, id] { last = id; });
    defaults.deferFallback([&] { last = -3; });
    assert(defaults.fallbacks() == 2 && defaults.upgrades() == 512 && defaults.dropped() == 154);
    defaults.take(false)();
    assert(last == -2);
    defaults.take(true)();
    assert(last == -3 && defaults.fallbacks() == 0);
    assert(!defaults.take(false));
    defaults.take(true)();
    assert(last == 154);
    for (int id = 155; id < 666; ++id) {
        defaults.take(true)();
        assert(last == id);
    }
    assert(!defaults.take(true));

    std::puts("PASS PM4 compile priority: shared stages, queue fairness, and fallbacks survive upgrade saturation");
}
