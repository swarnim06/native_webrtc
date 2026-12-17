#pragma once

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <unordered_map>

namespace rocc::webrtc::internal {

/**
 * @brief Coordinates handle destruction against factory/thread shutdown.
 *
 * Contract:
 * - Every release callback executes strictly outside `mutex` to avoid ABBA deadlocks
 *   when releasers block on libwebrtc threads.
 * - Both registered entries (marked `in_flight` until their callback finishes) and
 *   unregistered/post-shutdown callbacks (`unkeyed_in_flight`) keep
 *   `ReleaseAllBeforeThreadShutdown()` waiting until all callbacks finish.
 */
struct FactoryResourceRegistry {
    struct Entry {
        void (*release_fn)(void*){nullptr};
        bool in_flight{false};
    };

    std::mutex mutex;
    std::condition_variable cv;
    bool alive{true};
    size_t unkeyed_in_flight{0};
    std::unordered_map<void*, Entry> entries;

    void Register(void* key, void (*release_fn)(void*)) {
        if (!key || !release_fn) return;
        std::unique_lock<std::mutex> lock(mutex);
        if (!alive) {
            ++unkeyed_in_flight;
            lock.unlock();
            release_fn(key);
            lock.lock();
            --unkeyed_in_flight;
            cv.notify_all();
            return;
        }
        entries[key] = Entry{release_fn, false};
    }

    template <typename HandleT>
    void DestroyHandle(HandleT* handle, void (*release_fn)(void*)) {
        if (!handle) return;
        bool need_release = false;
        bool tracked_in_entries = false;
        {
            std::unique_lock<std::mutex> lock(mutex);
            while (true) {
                auto it = entries.find(handle);
                if (it == entries.end()) {
                    // Either never registered (alive == true) or already released by
                    // ReleaseAllBeforeThreadShutdown() (alive == false).
                    need_release = alive && (release_fn != nullptr);
                    if (need_release) {
                        ++unkeyed_in_flight;
                    }
                    break;
                }
                if (!it->second.in_flight) {
                    it->second.in_flight = true;
                    tracked_in_entries = true;
                    need_release = (release_fn != nullptr);
                    break;
                }
                cv.wait(lock);
            }
        }
        if (need_release) {
            release_fn(handle);
        }
        if (tracked_in_entries || need_release) {
            std::lock_guard<std::mutex> lock(mutex);
            if (tracked_in_entries) {
                entries.erase(handle);
            } else {
                --unkeyed_in_flight;
            }
            cv.notify_all();
        }
        delete handle;
    }

    void ReleaseAllBeforeThreadShutdown() {
        std::unique_lock<std::mutex> lock(mutex);
        alive = false;
        while (!entries.empty() || unkeyed_in_flight > 0) {
            auto it = entries.begin();
            while (it != entries.end() && it->second.in_flight) {
                ++it;
            }
            if (it == entries.end()) {
                cv.wait(lock);
                continue;
            }
            void* key = it->first;
            void (*fn)(void*) = it->second.release_fn;
            it->second.in_flight = true;
            lock.unlock();
            // Invoke releasers outside mutex to avoid ABBA deadlock when releasers
            // synchronize with libwebrtc threads that may concurrently register/destroy handles.
            if (fn) {
                fn(key);
            }
            lock.lock();
            entries.erase(key);
            cv.notify_all();
        }
    }
};

}  // namespace rocc::webrtc::internal
