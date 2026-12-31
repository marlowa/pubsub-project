// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "NumberedReports.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <pubsub_itc_fw/PreconditionAssertion.hpp>

#include "HeldEngineReport.hpp"

namespace matching_engine {

NumberedReports::NumberedReports(int64_t most_reports, int64_t most_bytes)
    : reports_(static_cast<size_t>(most_reports)), bytes_(static_cast<size_t>(most_bytes)) {}

void NumberedReports::overwrite_oldest() {
    last_overwritten_ = position_of(at(begin_));
    ++begin_;
}

int64_t NumberedReports::add(const HeldEngineReport& report) {
    if (report.size > bytes_.size()) {
        throw pubsub_itc_fw::PreconditionAssertion("NumberedReports: a report is larger than the whole store", __FILE__, __LINE__);
    }
    if (end_ - begin_ == static_cast<int64_t>(reports_.size())) {
        overwrite_oldest();
    }
    if (bytes_.size() - next_offset_ < report.size) {
        // Going back to the beginning. Any report still kept between here and the end is older than those at the beginning.
        while (begin_ != end_ && offset_of(at(begin_)) >= next_offset_) {
            overwrite_oldest();
        }
        next_offset_ = 0;
    }
    // The oldest report is the first one met going on from here, so once it is out of the way the rest are too.
    while (begin_ != end_ && offset_of(at(begin_)) >= next_offset_ && offset_of(at(begin_)) < next_offset_ + report.size) {
        overwrite_oldest();
    }
    HeldEngineReport& kept = reports_[index_of(end_)];
    kept = report;
    kept.bytes = bytes_.data() + next_offset_;
    std::memcpy(bytes_.data() + next_offset_, report.bytes, report.size);
    next_offset_ += report.size;
    return end_++;
}

int64_t NumberedReports::first_after(const Position& position) const {
    int64_t low = begin_;
    int64_t high = end_;
    while (low < high) {
        const int64_t middle = low + (high - low) / 2;
        if (position_of(at(middle)).is_after(position)) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    return low;
}

void NumberedReports::clear() {
    begin_ = end_;
    next_offset_ = 0;
    last_overwritten_.reset();
}

} // namespaces
