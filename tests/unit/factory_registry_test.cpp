#include <gtest/gtest.h>

#include "adapters/libwebrtc/factory_resource_registry.h"

#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

namespace {

using rocc::webrtc::internal::FactoryResourceRegistry;

struct DummyHandle {
    std::atomic<int>* release_calls{nullptr};
    std::promise<void>* entered_promise{nullptr};
    std::shared_future<void>* allow_finish{nullptr};
    std::atomic<bool> reentrant_child_done{false};
    FactoryResourceRegistry* registry{nullptr};
};

void BlockingReleaseFn(void* raw) {
    auto* h = static_cast<DummyHandle*>(raw);
    if (h->release_calls) {
        h->release_calls->fetch_add(1, std::memory_order_acq_rel);
    }
    if (h->entered_promise) {
        h->entered_promise->set_value();
    }
    if (h->allow_finish) {
        h->allow_finish->wait();
    }
}

void SimpleReleaseFn(void* raw) {
    auto* h = static_cast<DummyHandle*>(raw);
    if (h->release_calls) {
        h->release_calls->fetch_add(1, std::memory_order_acq_rel);
    }
}

TEST(FactoryRegistryTest, DestroyHandleMidReleaseBlocksReleaseAllUntilCallbackFinishes) {
    FactoryResourceRegistry reg;
    std::atomic<int> release_calls{0};
    std::promise<void> entered_p;
    auto entered_f = entered_p.get_future();
    std::promise<void> release_gate_p;
    std::shared_future<void> release_gate_f = release_gate_p.get_future().share();

    auto* h = new DummyHandle{&release_calls, &entered_p, &release_gate_f};
    reg.Register(h, &BlockingReleaseFn);

    std::atomic<bool> shutdown_finished{false};
    std::thread destroyer([&]() {
        reg.DestroyHandle(h, &BlockingReleaseFn);
    });

    ASSERT_EQ(entered_f.wait_for(std::chrono::seconds(2)), std::future_status::ready);

    std::thread shutdown_thread([&]() {
        reg.ReleaseAllBeforeThreadShutdown();
        shutdown_finished.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    EXPECT_FALSE(shutdown_finished.load(std::memory_order_acquire));

    release_gate_p.set_value();
    destroyer.join();
    shutdown_thread.join();

    EXPECT_TRUE(shutdown_finished.load(std::memory_order_acquire));
    EXPECT_EQ(release_calls.load(std::memory_order_acquire), 1);
}

TEST(FactoryRegistryTest, LateRegisterDuringShutdownBlocksReleaseAllUntilCallbackCompletes) {
    FactoryResourceRegistry reg;
    std::atomic<int> parent_calls{0};
    std::atomic<int> late_calls{0};
    std::promise<void> parent_entered_p;
    auto parent_entered_f = parent_entered_p.get_future();
    std::promise<void> parent_gate_p;
    auto parent_gate_f = parent_gate_p.get_future().share();

    auto* parent = new DummyHandle{&parent_calls, &parent_entered_p, &parent_gate_f};
    reg.Register(parent, &BlockingReleaseFn);

    std::atomic<bool> shutdown_finished{false};
    std::thread shutdown_thread([&]() {
        reg.ReleaseAllBeforeThreadShutdown();
        shutdown_finished.store(true, std::memory_order_release);
    });

    ASSERT_EQ(parent_entered_f.wait_for(std::chrono::seconds(2)), std::future_status::ready);

    std::promise<void> late_entered_p;
    auto late_entered_f = late_entered_p.get_future();
    std::promise<void> late_gate_p;
    auto late_gate_f = late_gate_p.get_future().share();
    auto* late = new DummyHandle{&late_calls, &late_entered_p, &late_gate_f};

    // alive is already false; Register invokes BlockingReleaseFn immediately outside the mutex
    // and must keep ReleaseAllBeforeThreadShutdown() waiting until late finishes.
    std::thread late_reg_thread([&]() {
        reg.Register(late, &BlockingReleaseFn);
    });

    ASSERT_EQ(late_entered_f.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    parent_gate_p.set_value();

    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    EXPECT_FALSE(shutdown_finished.load(std::memory_order_acquire));

    late_gate_p.set_value();
    late_reg_thread.join();
    shutdown_thread.join();

    EXPECT_TRUE(shutdown_finished.load(std::memory_order_acquire));
    EXPECT_EQ(parent_calls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(late_calls.load(std::memory_order_acquire), 1);
    delete parent;
    delete late;
}

TEST(FactoryRegistryTest, ConcurrentRegisterDestroyAndShutdownStressNoDoubleReleaseOrDeadlock) {
    for (int iter = 0; iter < 15; ++iter) {
        FactoryResourceRegistry reg;
        constexpr int kHandles = 24;
        std::vector<std::atomic<int>> per_handle_calls(kHandles);
        std::vector<std::atomic<bool>> published(kHandles);
        std::vector<DummyHandle*> handles(kHandles, nullptr);
        for (int i = 0; i < kHandles; ++i) {
            per_handle_calls[i].store(0, std::memory_order_relaxed);
            published[i].store(false, std::memory_order_relaxed);
            handles[i] = new DummyHandle{&per_handle_calls[i], nullptr, nullptr};
        }

        std::atomic<bool> go{false};
        std::thread registrar([&]() {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            for (int i = 0; i < kHandles; ++i) {
                reg.Register(handles[i], &SimpleReleaseFn);
                published[i].store(true, std::memory_order_release);
                std::this_thread::yield();
            }
        });

        std::thread destroyer([&]() {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            for (int i = 0; i < kHandles; ++i) {
                while (!published[i].load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                reg.DestroyHandle(handles[i], &SimpleReleaseFn);
            }
        });

        std::thread shutdown_thread([&]() {
            while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
            std::this_thread::yield();
            reg.ReleaseAllBeforeThreadShutdown();
        });

        go.store(true, std::memory_order_release);
        registrar.join();
        destroyer.join();
        shutdown_thread.join();

        for (int i = 0; i < kHandles; ++i) {
            EXPECT_EQ(per_handle_calls[i].load(std::memory_order_acquire), 1)
                << "handle=" << i << " iter=" << iter;
        }
    }
}

}  // namespace
