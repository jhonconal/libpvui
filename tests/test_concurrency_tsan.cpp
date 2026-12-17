#include "pvu/pvu.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

int main()
{
    pvu::Session session("ConcurrentStress", 10);

    std::atomic<int> cb_calls{0};
    std::atomic<bool> stop_readers{false};

    /* Listener triggers control calls inside callback to verify lock-free dispatch (no deadlock) */
    session.on_event([&](pvu_event_type_t type, uint64_t, const pvu_snapshot_t& snap) {
        int n = ++cb_calls;
        if (type == PVU_EVENT_PROGRESS && (n % 5 == 0)) {
            session.set_rate_limit(0.0);
        }
        pvu::Snapshot copy(&snap);
        assert(copy.get() != nullptr);
    });

    constexpr int kWorkers = 8;
    constexpr int kIters   = 2000;
    constexpr uint64_t kDelta = 64;

    std::vector<pvu::Item> items;
    items.reserve(kWorkers);
    for (int i = 0; i < kWorkers; ++i) {
        items.push_back(session.add_item("worker-" + std::to_string(i),
                                         static_cast<uint64_t>(kIters) * kDelta));
    }

    std::vector<std::thread> readers;
    for (int r = 0; r < 2; ++r) {
        readers.emplace_back([&]() {
            while (!stop_readers.load(std::memory_order_acquire)) {
                pvu::Snapshot s = session.take_snapshot();
                assert(s.get() != nullptr);
                assert(s->item_count == static_cast<size_t>(kWorkers));
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }

    std::vector<std::thread> workers;
    for (int w = 0; w < kWorkers; ++w) {
        workers.emplace_back([&, w]() {
            for (int i = 0; i < kIters; ++i) {
                items[static_cast<size_t>(w)].advance(kDelta);
                if (i % 500 == 0) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            items[static_cast<size_t>(w)].finish();
        });
    }

    for (auto& t : workers) {
        t.join();
    }
    stop_readers.store(true, std::memory_order_release);
    for (auto& t : readers) {
        t.join();
    }

    session.finish();

    pvu::Snapshot final_snap = session.take_snapshot();
    assert(final_snap.aggregate().current ==
           static_cast<uint64_t>(kWorkers) * static_cast<uint64_t>(kIters) * kDelta);
    assert(final_snap.aggregate().percentage == 100.0);
    assert(cb_calls.load() > 0);

    std::printf("test_concurrency_tsan: ALL PASSED (callbacks=%d)\n", cb_calls.load());
    return 0;
}
