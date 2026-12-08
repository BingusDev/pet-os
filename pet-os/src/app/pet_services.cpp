/*
 * SPDX-License-Identifier: MIT
 */

#include "pet_services.h"

#include "viewmodel/chips/bridge_client.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <system_error>
#include <thread>

namespace app {

struct ChatClient::Inbox {
    std::mutex mutex;
    std::deque<ChatResult> results;
    std::atomic<bool> busy{false};
};

ChatClient::ChatClient(model::PetConfig config)
    : config_(std::move(config)), inbox_(std::make_shared<Inbox>()) {}

bool ChatClient::busy() const {
    return inbox_->busy.load();
}

void ChatClient::send(const std::string& text) {
    if (inbox_->busy.exchange(true)) {
        return;
    }
    try {
        std::thread([inbox = inbox_, config = config_, text]() {
            // Same client, JSON parser and error texts as the chips (VOICE, TERMINAL).
            const auto answer = viewmodel::chips::bridge_ask(config, text);
            ChatResult result;
            result.ok = answer.ok;
            result.text = answer.ok ? answer.reply : answer.error;
            std::lock_guard<std::mutex> lock(inbox->mutex);
            inbox->results.push_back(std::move(result));
            inbox->busy = false;
        }).detach();
    } catch (const std::system_error&) {
        inbox_->busy = false;
    }
}

bool ChatClient::poll(ChatResult& out) {
    std::lock_guard<std::mutex> lock(inbox_->mutex);
    if (inbox_->results.empty()) {
        return false;
    }
    out = std::move(inbox_->results.front());
    inbox_->results.pop_front();
    return true;
}

struct NetScanner::Inbox {
    std::mutex mutex;
    std::deque<HostResult> results;
    int pending{0};
};

NetScanner::NetScanner(model::PetConfig config)
    : config_(std::move(config)), inbox_(std::make_shared<Inbox>()) {}

bool NetScanner::running() const {
    std::lock_guard<std::mutex> lock(inbox_->mutex);
    return inbox_->pending > 0 || !inbox_->results.empty();
}

void NetScanner::start() {
    if (config_.hosts.empty()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(inbox_->mutex);
        if (inbox_->pending > 0 || !inbox_->results.empty()) {
            return;
        }
        inbox_->pending = static_cast<int>(config_.hosts.size());
    }

    struct ScanBatch {
        std::vector<model::HostConfig> hosts;
        int timeout{0};
        std::atomic<size_t> next{0};
    };
    auto batch = std::make_shared<ScanBatch>();
    batch->hosts = config_.hosts;
    batch->timeout = config_.netscan_timeout_ms;

    constexpr size_t kMaxWorkers = 8;
    const size_t worker_count = std::min(batch->hosts.size(), kMaxWorkers);
    size_t spawned = 0;
    for (size_t w = 0; w < worker_count; ++w) {
        try {
            std::thread([inbox = inbox_, batch]() {
                for (;;) {
                    const size_t i = batch->next.fetch_add(1, std::memory_order_relaxed);
                    if (i >= batch->hosts.size()) break;
                    const auto& host = batch->hosts[i];
                    HostResult result;
                    result.index = i;
                    result.probe = host.probe == model::ProbeKind::Ps5
                                       ? platform::net::probe_ps5(host.address, batch->timeout)
                                       : platform::net::probe_tcp(host.address, host.port, batch->timeout);
                    std::lock_guard<std::mutex> lock(inbox->mutex);
                    inbox->results.push_back(std::move(result));
                    --inbox->pending;
                }
            }).detach();
            ++spawned;
        } catch (const std::system_error&) {
            break;
        }
    }
    if (spawned == 0) {
        std::lock_guard<std::mutex> lock(inbox_->mutex);
        inbox_->pending = 0;
    }
}

bool NetScanner::poll(HostResult& out) {
    std::lock_guard<std::mutex> lock(inbox_->mutex);
    if (inbox_->results.empty()) {
        return false;
    }
    out = std::move(inbox_->results.front());
    inbox_->results.pop_front();
    return true;
}

} // namespace app
