/*
 * SPDX-License-Identifier: MIT
 */

#include "platform/worker_pool.h"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace platform::worker_pool {

namespace {

constexpr size_t kWorkerCount = 8;

struct Pool {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::function<void()>> queue;
    std::vector<std::thread> workers;
    bool stopping{false};

    ~Pool() { stop(); }

    void ensure_started_locked() {
        if (!workers.empty()) return;
        stopping = false;
        workers.reserve(kWorkerCount);
        for (size_t i = 0; i < kWorkerCount; ++i) {
            workers.emplace_back([this]() { run_loop(); });
        }
    }

    void run_loop() {
        for (;;) {
            std::function<void()> task;
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait(lock, [this]() { return stopping || !queue.empty(); });
                if (stopping) return;
                task = std::move(queue.front());
                queue.pop_front();
            }
            if (!task) continue;
            try {
                task();
            } catch (...) {
            }
        }
    }

    void enqueue(std::function<void()> task) {
        if (!task) return;
        {
            std::lock_guard<std::mutex> lock(mutex);
            ensure_started_locked();
            queue.push_back(std::move(task));
        }
        cv.notify_one();
    }

    void stop() {
        std::vector<std::thread> to_join;
        std::deque<std::function<void()>> dropped;
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            dropped.swap(queue);
            to_join.swap(workers);
        }
        cv.notify_all();
        // Destroy dropped tasks outside the lock so their destructors never deadlock on mutex.
        dropped.clear();
        for (auto& t : to_join) {
            if (t.joinable()) t.join();
        }
    }
};

Pool& pool() {
    static Pool instance;
    return instance;
}

} // namespace

void submit(std::function<void()> task) {
    pool().enqueue(std::move(task));
}

void shutdown() {
    pool().stop();
}

size_t worker_count() {
    return kWorkerCount;
}

} // namespace platform::worker_pool
