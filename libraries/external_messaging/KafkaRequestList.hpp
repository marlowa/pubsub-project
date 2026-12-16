#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <atomic>
#include <memory>
#include <vector>

#include <external_messaging/KafkaRequest.hpp>

namespace external_messaging {

/**
 * @brief Passes requests from the thread that publishes to the KafkaReportThread, without a lock.
 *
 * An inter-thread message would not do, because a program makes its producer just before the reactor has finished starting, and no
 * thread can be sent one until it has.
 */
class KafkaRequestList {
  public:
    ~KafkaRequestList() {
        take_all().clear();
    }

    KafkaRequestList() = default;
    KafkaRequestList(const KafkaRequestList&) = delete;
    KafkaRequestList& operator=(const KafkaRequestList&) = delete;

    /**
     * @param[in] request The request.
     */
    void add(std::unique_ptr<KafkaRequest> request) {
        KafkaRequest* added = request.release();
        added->older = newest_.load(std::memory_order_relaxed);
        while (!newest_.compare_exchange_weak(added->older, added, std::memory_order_release, std::memory_order_relaxed)) {}
    }

    /// Takes every request, the oldest first.
    [[nodiscard]] std::vector<std::unique_ptr<KafkaRequest>> take_all() {
        std::vector<std::unique_ptr<KafkaRequest>> requests;
        for (KafkaRequest* request = newest_.exchange(nullptr, std::memory_order_acquire); request != nullptr; request = requests.back()->older) {
            requests.emplace_back(request);
        }
        std::reverse(requests.begin(), requests.end());
        return requests;
    }

  private:
    std::atomic<KafkaRequest*> newest_{nullptr};
};

} // namespaces
