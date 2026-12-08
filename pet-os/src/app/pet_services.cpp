/*
 * SPDX-License-Identifier: MIT
 */

#include "pet_services.h"

#include "platform/worker_pool.h"
#include "viewmodel/chips/bridge_client.h"

#include <atomic>
#include <deque>
#include <mutex>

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
    struct BusyGuard {
        std::shared_ptr<Inbox> inbox;
        ~BusyGuard() { inbox->busy = false; }
    };
    auto guard = std::make_shared<BusyGuard>(BusyGuard{inbox_});
    platform::worker_pool::submit([guard = std::move(guard), config = config_, text]() {
        // Same client, JSON parser and error texts as the chips (VOICE, TERMINAL).
        const auto answer = viewmodel::chips::bridge_ask(config, text);
        ChatResult result;
        result.ok = answer.ok;
        result.text = answer.ok ? answer.reply : answer.error;
        std::lock_guard<std::mutex> lock(guard->inbox->mutex);
        guard->inbox->results.push_back(std::move(result));
    });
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

    const int timeout = config_.netscan_timeout_ms;
    for (size_t i = 0; i < config_.hosts.size(); ++i) {
        const auto host = config_.hosts[i];
        struct PendingGuard {
            std::shared_ptr<Inbox> inbox;
            bool finished{false};
            ~PendingGuard() {
                if (!finished) {
                    std::lock_guard<std::mutex> lock(inbox->mutex);
                    --inbox->pending;
                }
            }
        };
        auto guard = std::make_shared<PendingGuard>(PendingGuard{inbox_, false});
        platform::worker_pool::submit([guard = std::move(guard), host, i, timeout]() {
            HostResult result;
            result.index = i;
            result.probe = host.probe == model::ProbeKind::Ps5
                               ? platform::net::probe_ps5(host.address, timeout)
                               : platform::net::probe_tcp(host.address, host.port, timeout);
            std::lock_guard<std::mutex> lock(guard->inbox->mutex);
            guard->inbox->results.push_back(std::move(result));
            --guard->inbox->pending;
            guard->finished = true;
        });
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
