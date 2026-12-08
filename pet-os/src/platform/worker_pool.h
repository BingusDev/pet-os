/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cstddef>
#include <functional>

namespace platform::worker_pool {

// Runs `task` on a shared bounded worker pool instead of spawning an unbounded
// detached thread per request. Safe to call from any thread; starts lazily.
void submit(std::function<void()> task);

// Drops unstarted queued tasks, wakes idle workers, and joins running workers.
// Safe to call multiple times; a later submit() restarts the pool cleanly.
void shutdown();

// Number of worker threads in the pool (fixed bound).
size_t worker_count();

} // namespace platform::worker_pool
