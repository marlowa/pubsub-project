#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <pthread.h>
#include <sched.h>

namespace external_messaging {

/**
 * @brief While it lives, the calling thread may run where another thread may, and nowhere else.
 *
 * A thread starts with the CPU affinity of the one that starts it. librdkafka starts threads of its own, which must not share the
 * core that CPU pinning gives to the thread that publishes.
 */
class BorrowedAffinity {
  public:
    ~BorrowedAffinity() {
        if (borrowed_) {
            pthread_setaffinity_np(pthread_self(), sizeof(own_), &own_);
        }
    }

    /**
     * @param[in] lender The other thread.
     */
    explicit BorrowedAffinity(pthread_t lender) {
        cpu_set_t borrowed;
        CPU_ZERO(&own_);
        CPU_ZERO(&borrowed);
        borrowed_ = pthread_getaffinity_np(pthread_self(), sizeof(own_), &own_) == 0 && pthread_getaffinity_np(lender, sizeof(borrowed), &borrowed) == 0 &&
                    pthread_setaffinity_np(pthread_self(), sizeof(borrowed), &borrowed) == 0;
    }

    BorrowedAffinity(const BorrowedAffinity&) = delete;
    BorrowedAffinity& operator=(const BorrowedAffinity&) = delete;

  private:
    cpu_set_t own_{};
    bool borrowed_{false};
};

} // namespaces
