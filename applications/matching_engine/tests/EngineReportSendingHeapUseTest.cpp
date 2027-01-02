// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <matching_engine_test_events.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <venue_messages.hpp>

#include "EngineReportSending.hpp"
#include "GatewayIds.hpp"
#include "HeldEngineReport.hpp"
#include "NumberedReports.hpp"
#include "SessionIdentity.hpp"

/*
 * Checks that holding reports, sending them when a connection is made, and discarding them never uses the heap: the
 * store is allocated when EngineReportSending is made (docs/bug_list.md, BUG-0273; principle F5).
 *
 * The global operator new is replaced, for this whole test program, by one that counts the allocations made on the
 * calling thread while counting is switched on, and otherwise behaves as the standard one does. The first test makes an
 * allocation on purpose and requires it to be counted, so that a counter that had stopped counting cannot let the other
 * pass while measuring nothing.
 */

namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables) -- the replaced operator new, which has no object to hold it, counts here
thread_local bool counting_allocations = false;
thread_local int64_t allocations_counted = 0;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

void* allocate(size_t bytes, size_t alignment) {
    if (counting_allocations) {
        ++allocations_counted;
    }
    if (bytes == 0) {
        bytes = 1;
    }
    void* memory = nullptr;
    if (alignment <= alignof(std::max_align_t)) {
        memory = std::malloc(bytes);
    } else {
        // aligned_alloc requires the size to be a multiple of the alignment.
        memory = std::aligned_alloc(alignment, (bytes + alignment - 1) / alignment * alignment);
    }
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    return memory;
}

/// Counts the allocations made on this thread for as long as it exists.
class AllocationCounter {
  public:
    ~AllocationCounter() {
        counting_allocations = false;
    }

    AllocationCounter() {
        allocations_counted = 0;
        counting_allocations = true;
    }

    AllocationCounter(const AllocationCounter& other) = delete;
    AllocationCounter& operator=(const AllocationCounter& other) = delete;

    // The count belongs to the time this counter has existed, so it is asked of the counter.
    [[nodiscard]] int64_t count() const { // NOLINT(readability-convert-member-functions-to-static)
        return allocations_counted;
    }
};

} // namespaces

void* operator new(size_t bytes) {
    return allocate(bytes, alignof(std::max_align_t));
}

void* operator new[](size_t bytes) {
    return allocate(bytes, alignof(std::max_align_t));
}

void* operator new(size_t bytes, std::align_val_t alignment) {
    return allocate(bytes, static_cast<size_t>(alignment));
}

void* operator new[](size_t bytes, std::align_val_t alignment) {
    return allocate(bytes, static_cast<size_t>(alignment));
}

// The forms that return null instead of throwing are replaced too, so that every allocation in the program comes from the
// allocate() above and is released by std::free below. Left alone, such an allocation would come from whatever the
// runtime provides, AddressSanitizer's allocator in that build, and be released here by std::free, which
// AddressSanitizer reports as memory released by a function that does not match the one that allocated it. They never
// return null: GCC accepts an operator new that returns null only if it is declared not to throw, which this project's
// rules forbid, so running out of memory throws std::bad_alloc from allocate() and ends the test program, which is all
// a test could do then.
// Clang requires these four to be declared noexcept, as the standard declares them, and reports their absence as an
// error; the project's rules forbid noexcept, so that one warning is turned off for these four definitions only.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-exception-spec"
#endif
void* operator new(size_t bytes, const std::nothrow_t& /*tag*/) {
    return allocate(bytes, alignof(std::max_align_t));
}

void* operator new[](size_t bytes, const std::nothrow_t& /*tag*/) {
    return allocate(bytes, alignof(std::max_align_t));
}

void* operator new(size_t bytes, std::align_val_t alignment, const std::nothrow_t& /*tag*/) {
    return allocate(bytes, static_cast<size_t>(alignment));
}

void* operator new[](size_t bytes, std::align_val_t alignment, const std::nothrow_t& /*tag*/) {
    return allocate(bytes, static_cast<size_t>(alignment));
}

#if defined(__clang__)
#pragma clang diagnostic pop
#endif

// The four no-throw deletes release memory as the ordinary ones below do, by calling them.
void operator delete(void* memory, const std::nothrow_t& /*tag*/) {
    ::operator delete(memory);
}

void operator delete[](void* memory, const std::nothrow_t& /*tag*/) {
    ::operator delete[](memory);
}

void operator delete(void* memory, std::align_val_t alignment, const std::nothrow_t& /*tag*/) {
    ::operator delete(memory, alignment);
}

void operator delete[](void* memory, std::align_val_t alignment, const std::nothrow_t& /*tag*/) {
    ::operator delete[](memory, alignment);
}

void operator delete(void* memory) {
    std::free(memory);
}

void operator delete[](void* memory) {
    std::free(memory);
}

void operator delete(void* memory, size_t /*size*/) {
    std::free(memory);
}

void operator delete[](void* memory, size_t /*size*/) {
    std::free(memory);
}

void operator delete(void* memory, std::align_val_t /*alignment*/) {
    std::free(memory);
}

void operator delete[](void* memory, std::align_val_t /*alignment*/) {
    std::free(memory);
}

void operator delete(void* memory, size_t /*size*/, std::align_val_t /*alignment*/) {
    std::free(memory);
}

void operator delete[](void* memory, size_t /*size*/, std::align_val_t /*alignment*/) {
    std::free(memory);
}

namespace matching_engine::tests {

namespace {

// Does nothing, so that the only allocations counted are EngineReportSending's own.
struct SilentLinks : public EngineReportSendingLinksInterface {
    void send_report(const pubsub_itc_fw::ConnectionID& /*connection*/, int64_t /*seq_no*/, const pubsub_itc_fw_app::WalRecord& /*envelope*/) override {}
    void reports_lost(ReportsSequencer /*sequencer*/, const NumberedReports::Position& /*received*/, const NumberedReports::Position& /*lost*/) override {}
    void reports_held(int64_t /*count*/) override {}
    void reports_released(pubsub_itc_fw_app::ReleaseReason /*reason*/, int64_t /*count*/) override {}
    void reports_discarded(int64_t /*count*/) override {}
};

} // namespaces

TEST(EngineReportSendingHeapUseTest, TheCounterCountsAnAllocationMadeOnPurpose) {
    const AllocationCounter counter;
    std::vector<int> values;
    values.reserve(100);
    values.push_back(1);
    EXPECT_GE(counter.count(), 1) << "the replacement operator new is not counting, so no other test here measures anything";
}

TEST(EngineReportSendingHeapUseTest, HoldingSendingAndDiscardingReportsNeverUsesTheHeap) {
    SilentLinks links;
    pubsub_itc_fw::QuillLogger logger{pubsub_itc_fw::FwLogLevel::Error, nullptr};
    EngineReportSending sending(true, links, logger, 64 * 1024 * 1024, 16 * 1024 * 1024);
    const fix_common::SessionIdentity session = fix_common::SessionIdentity::make("MEMBER", gateway_ids::fix_order_gateway);
    const std::string bytes(200, 'r');
    // The first report held is said once, which is logging, not holding; it is held before counting begins.
    const EngineReportSending::Report first{reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), 1, 1, &session, false, false, 0};
    static_cast<void>(sending.send(first, 7, false));

    const AllocationCounter counter;
    for (int round = 0; round < 3; ++round) {
        for (int64_t seq_no = 2; seq_no < 10'000; ++seq_no) {
            const EngineReportSending::Report report{reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), seq_no, seq_no, &session, false, false, 0};
            static_cast<void>(sending.send(report, 7, true));
        }
        HeldEngineReport kept;
        kept.bytes = reinterpret_cast<const uint8_t*>(bytes.data());
        kept.size = bytes.size();
        kept.seq_no = 10'000;
        kept.session = session;
        sending.hold(kept);
        sending.release_now_serving(7);
        sending.connection_established(EngineReportSending::Sequencer::primary, pubsub_itc_fw::ConnectionID{11});
        sending.received_through(EngineReportSending::Sequencer::primary, NumberedReports::Position{});
        sending.connection_lost(EngineReportSending::Sequencer::primary);
        static_cast<void>(sending.send(first, 7, true));
        sending.discard("the test discards them");
    }
    EXPECT_EQ(counter.count(), 0) << "holding, handing over or discarding reports allocated from the heap";
}

} // namespaces
