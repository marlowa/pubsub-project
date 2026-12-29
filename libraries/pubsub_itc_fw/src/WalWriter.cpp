// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <pubsub_itc_fw/WalWriter.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <fmt/format.h>

#include <pubsub_itc_fw/CpuPinning.hpp>

#include <pubsub_itc_fw/Crc32c.hpp>
#include <pubsub_itc_fw/ExclusiveUse.hpp>
#include <pubsub_itc_fw/FileSystemUtils.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>

namespace pubsub_itc_fw {

namespace {

// On-disk entry header -- internal to WalWriter/WalReader; not exposed to applications.
// Wire layout (host byte order; Slice 7 will add endian conversion):
//   magic(4) | payload_size(4) | record_id(8) | filler(8)  =  24 bytes
struct WalEntryHeader {
    uint32_t magic;
    uint32_t payload_size;
    int64_t record_id;
    uint64_t filler; // reserved, always zero
};
static_assert(sizeof(WalEntryHeader) == 24, "WalEntryHeader must be 24 bytes");

} // un-named namespace

WalWriter::~WalWriter() {
    stop_helper();
    release_all_slots();
    close_segment();
}

void WalWriter::close() {
    stop_helper();
    release_all_slots();
    close_segment();
    exclusive_use_.reset();
}

void WalWriter::set_segments_kept_ready(size_t count) {
    if (count < 1) {
        throw PreconditionAssertion("WalWriter: segments_kept_ready must be at least 1", __FILE__, __LINE__);
    }
    segments_kept_ready_ = count;
}

// Path helper

std::string WalWriter::segment_path(uint64_t seg_num) const {
    return fmt::format("{}/wal_{:06}.log", directory_, seg_num);
}

std::string WalWriter::temporary_path(uint64_t seg_num, const char* ending) const {
    return fmt::format("{}/{}wal_{:06}.{}", directory_, temporary_prefix, seg_num, ending);
}

void WalWriter::warn(const std::string& message) const {
    if (warn_) {
        warn_(message);
    }
}

void WalWriter::open(const std::string& directory, size_t segment_size, WalPosition start) {
    if (segment_size < min_entry_bytes * 2) {
        throw PreconditionAssertion("WalWriter: segment_size too small", __FILE__, __LINE__);
    }

    directory_ = directory;
    segment_size_ = segment_size;

    const std::string mkdir_error = FileSystemUtils::make_directories(directory_);
    if (!mkdir_error.empty()) {
        throw PubSubItcException("WalWriter: " + mkdir_error);
    }
    // Before anything in the directory is changed. Let go of first, because a writer may be opened again without being closed.
    exclusive_use_.reset();
    exclusive_use_ = std::make_unique<ExclusiveUse>(directory_);

    // Before anything maps a segment: a temporary file is a fill cut short, and a short segment can
    // only have been left by a writer that filled segments under their final names. Mapped in full, a
    // short segment makes an append past its end fail with SIGBUS.
    remove_temporary_files();
    complete_short_segments(start.segment);

    current_segment_ = start.segment;
    write_offset_ = start.offset;

    // Nothing can prepare the first segment, so that one is always made or opened by the writer.
    ++segments_filled_inline_;
    adopt(create_and_map(current_segment_, writer_temporary_ending));

    slots_ = std::make_unique<Slot[]>(segments_kept_ready_);
    writing_.store(current_segment_, std::memory_order_release);
    oldest_segment_not_synced_ = std::min(oldest_segment_not_synced_, current_segment_);
    prepared_through_.store(current_segment_, std::memory_order_release);
    helper_failed_.store(false, std::memory_order_release);
    if (preparation_enabled_) {
        start_helper();
    }
}

// create_and_map() -- the whole mechanism for one segment, with no thread in it.
//
// Called by the writer for the first segment and whenever the helper had none ready, and by the
// helper for every other segment. A file under the final name is always complete, because a new
// segment is filled under a temporary name and only then linked to its final name; link() fails if
// the name already exists, so if the writer and the helper both make the same segment, the first
// to link wins and the other opens that file.

WalWriter::OpenedSegment WalWriter::create_and_map(uint64_t seg_num, const char* temporary_ending) {
    const std::string path = segment_path(seg_num);
    OpenedSegment opened;
    opened.seg_num = seg_num;

    opened.fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC, 0644);
    if (opened.fd >= 0) {
        opened.mmap_ptr = map_segment(opened.fd, path);
        return opened;
    }
    if (errno != ENOENT) {
        throw PubSubItcException("WalWriter: open(" + path + "): " + std::strerror(errno));
    }

    const std::string temporary = temporary_path(seg_num, temporary_ending);
    ::unlink(temporary.c_str());
    const int fd = ::open(temporary.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) {
        throw PubSubItcException("WalWriter: open(" + temporary + "): " + std::strerror(errno));
    }
    fill_new_segment(fd, temporary);
    uint8_t* const mapped = map_segment(fd, temporary);
    // Only here, while the file is still under its temporary name, can no other thread have it mapped, so only here is
    // writing to its pages safe. Under its final name the other thread may already be appending to it.
    make_every_page_writable(mapped);

    if (::link(temporary.c_str(), path.c_str()) == 0) {
        ::unlink(temporary.c_str());
        opened.fd = fd;
        opened.mmap_ptr = mapped;
        return opened;
    }
    const int link_error = errno;
    ::munmap(mapped, segment_size_);
    ::close(fd);
    ::unlink(temporary.c_str());
    if (link_error != EEXIST) {
        throw PubSubItcException("WalWriter: link(" + temporary + ", " + path + "): " + std::strerror(link_error));
    }

    // The other thread linked its copy first, and that one is complete.
    opened.fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC, 0644);
    if (opened.fd < 0) {
        throw PubSubItcException("WalWriter: open(" + path + "): " + std::strerror(errno));
    }
    opened.mmap_ptr = map_segment(opened.fd, path);
    return opened;
}

uint8_t* WalWriter::map_segment(int fd, const std::string& path) const {
    void* ptr = ::mmap(nullptr, segment_size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        const std::string reason = std::strerror(errno);
        ::close(fd);
        throw PubSubItcException("WalWriter: mmap(" + path + "): " + reason);
    }
    return static_cast<uint8_t*>(ptr);
}

void WalWriter::make_every_page_writable(uint8_t* mapped) const {
    // The first write to each page of a mapping faults, and ext4 handles that fault by updating the file's modification
    // time. That update is written to the filesystem's journal even when the filesystem is mounted with lazytime, so the
    // writing thread waits whenever a journal commit is under way, and on a filesystem where other programs call fsync
    // a commit is under way many times a second. Measured with the kernel's stacks recorded, those waits were all the
    // sequencer's order path spent asleep, up to 44 ms at a time (docs/operations/latency_findings.md).
    //
    // Writing once to every page here takes the faults, and so the waits, on the thread making the segment. The order
    // path then writes to pages already writable and takes no fault. The thread making the segment and the one appending
    // to it are in the same process, so they share the mapping and what it has made writable.
    //
    // The file is new and holds only zeros, so writing a zero changes nothing in it. Each write goes through a volatile
    // pointer so that the compiler cannot drop it as having no effect.
    const auto page_size = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
    volatile uint8_t* const pages = mapped;
    for (size_t offset = 0; offset < segment_size_; offset += page_size) {
        pages[offset] = 0;
    }
}

void WalWriter::release(OpenedSegment& segment) { // NOLINT(readability-make-member-function-const) -- unmaps and closes a segment this writer owns
    if (segment.mmap_ptr != nullptr) {
        ::munmap(segment.mmap_ptr, segment_size_);
    }
    if (segment.fd >= 0) {
        ::close(segment.fd);
    }
    segment = OpenedSegment{};
}

void WalWriter::adopt(const OpenedSegment& segment) {
    close_segment();
    fd_ = segment.fd;
    mmap_ptr_ = segment.mmap_ptr;
    current_segment_ = segment.seg_num;
}

void WalWriter::remove_temporary_files() {
    DIR* dir = ::opendir(directory_.c_str());
    if (dir == nullptr) {
        return;
    }
    std::vector<std::string> temporary;
    while (const dirent* entry = ::readdir(dir)) {
        const std::string name(entry->d_name);
        if (name.rfind(std::string(temporary_prefix) + "wal_", 0) == 0) {
            temporary.push_back(name);
        }
    }
    ::closedir(dir);
    for (const std::string& name : temporary) {
        ::unlink((directory_ + "/" + name).c_str());
    }
}

void WalWriter::complete_short_segments(uint64_t from) {
    DIR* dir = ::opendir(directory_.c_str());
    if (dir == nullptr) {
        return;
    }
    std::vector<uint64_t> segments;
    while (const dirent* entry = ::readdir(dir)) {
        const std::optional<uint64_t> number = segment_number_from_file_name(entry->d_name);
        if (number.has_value() && *number >= from) {
            segments.push_back(*number);
        }
    }
    ::closedir(dir);
    for (const uint64_t segment : segments) {
        const std::string path = segment_path(segment);
        struct stat info {};
        if (::stat(path.c_str(), &info) != 0 || static_cast<size_t>(info.st_size) >= segment_size_) {
            continue;
        }
        const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            throw PubSubItcException("WalWriter: open(" + path + "): " + std::strerror(errno));
        }
        std::vector<uint8_t> zeros(fill_chunk_bytes, 0);
        auto offset = static_cast<size_t>(info.st_size);
        while (offset < segment_size_) {
            const size_t chunk = std::min(segment_size_ - offset, zeros.size());
            const ssize_t written = ::pwrite(fd, zeros.data(), chunk, static_cast<off_t>(offset));
            if (written <= 0) {
                const std::string reason = std::strerror(errno);
                ::close(fd);
                throw PubSubItcException(fmt::format("WalWriter: completing {}: {}", path, reason));
            }
            offset += static_cast<size_t>(written);
        }
        ::close(fd);
        warn(fmt::format("WalWriter: {} was {} bytes, shorter than the segment size of {}: a process died while filling it. Completed with zeros, "
                         "keeping what it held",
                         path, info.st_size, segment_size_));
    }
}

void WalWriter::fill_new_segment(int fd, const std::string& path) { // NOLINT(readability-make-member-function-const) -- writes to a segment this writer owns
    // Write the segment out in full rather than setting its size with ftruncate.
    //
    // ftruncate leaves the file SPARSE: the size is set and not one block is allocated. Every
    // page then gets its block on first write -- and since appending is a memcpy into a
    // mapping, that allocation happens inside a page fault on the thread doing the appending.
    // Allocating changes filesystem metadata, metadata changes need the journal, and a thread
    // waiting for a journal transaction to commit is in uninterruptible sleep: it cannot be
    // interrupted or preempted, and it is not on any run queue. Measured on the sequencer,
    // whose reactor thread appends every order the venue takes, those waits reached 557 ms.
    // See docs/bug_list.md BUG-0070.
    //
    // Writing the bytes allocates each block AND marks it written, so a later mapped write
    // touches no metadata at all. Measured over a 4 MiB segment, the first write to a page
    // goes from a p99 of about 40 microseconds to about 2.
    //
    // fallocate() is the obvious alternative and is NOT sufficient: on ext4 it reserves
    // extents in the UNWRITTEN state, and the first write to one must convert it to written,
    // which is itself a metadata change and journalled. Measured the same way, fallocate
    // improved the median and left the tail: a p99 of 42, 17 and 12 microseconds over three
    // rounds against 2, 4 and 1 for a segment written out in full. The tail is the whole
    // problem, so the median is not the thing to optimise.
    //
    // The cost is one sequential write per segment, which the page cache absorbs, against a
    // segment that then serves thousands of appends.
    std::vector<uint8_t> zeros(fill_chunk_bytes, 0);
    size_t remaining = segment_size_;
    while (remaining > 0) {
        const size_t chunk = std::min(remaining, zeros.size());
        const ssize_t written = ::write(fd, zeros.data(), chunk);
        if (written <= 0) {
            const std::string reason = std::strerror(errno);
            ::close(fd);
            throw PubSubItcException(fmt::format("WalWriter: writing {}: {}", path, reason));
        }
        remaining -= static_cast<size_t>(written);
    }
    if (::lseek(fd, 0, SEEK_SET) == static_cast<off_t>(-1)) {
        const std::string reason = std::strerror(errno);
        ::close(fd);
        throw PubSubItcException("WalWriter: lseek(" + path + "): " + reason);
    }
}

// The helper. It keeps up to segments_kept_ready segments ready ahead of the one being written, each in
// the slot for its number, and sleeps on an eventfd when it has nothing to do. The writer wakes it at
// each roll.

void WalWriter::start_helper() {
    helper_wake_fd_ = ::eventfd(0, EFD_CLOEXEC);
    if (helper_wake_fd_ < 0) {
        // Not fatal. Without a helper every segment is made by the writer, which is slower at
        // each roll but correct, and segments_filled_inline() will show it.
        preparation_enabled_ = false;
        return;
    }
    stopping_.store(false, std::memory_order_release);
    // A helper started again by open() after close() while syncing is on syncs at once, from the oldest segment not yet
    // known to be on disk.
    if (sync_interval_milliseconds_.load(std::memory_order_acquire) > 0) {
        sync_from_oldest_not_synced_next_.store(true, std::memory_order_release);
    }
    helper_.start([this]() { helper_loop(); });
    helper_running_ = true;
}

void WalWriter::stop_helper() {
    if (!helper_running_) {
        if (helper_wake_fd_ >= 0) {
            ::close(helper_wake_fd_);
            helper_wake_fd_ = -1;
        }
        return;
    }

    stopping_.store(true, std::memory_order_release);
    wake_helper();

    // A generous timeout: the helper can be inside a write of one segment, and on a filesystem
    // that is committing a transaction that write is uninterruptible. Better to wait than to
    // detach a thread that is still writing into a file this object is about to unmap.
    (void)helper_.join_with_timeout(std::chrono::seconds{30});
    helper_running_ = false;

    ::close(helper_wake_fd_);
    helper_wake_fd_ = -1;
}

// wake_helper() -- one eventfd write.
//
// A failure here cannot be reported from where it happens and must not throw: the writer calls
// this at roll-over, on the order path. The consequence of a lost wake is that the helper sleeps
// until the next one and the writer may make a segment itself, which segments_filled_inline()
// counts and the warning function reports.

void WalWriter::wake_helper() { // NOLINT(readability-make-member-function-const) -- wakes the helper thread through its event descriptor
    const uint64_t one = 1;
    if (::write(helper_wake_fd_, &one, sizeof(one)) != static_cast<ssize_t>(sizeof(one))) {
        // A lost wake: see above. Nothing to do here.
        return;
    }
}

void WalWriter::helper_loop() {
    // Two things this thread must do for itself, before any work, because nothing else can do
    // them for it.
    //
    // It names itself. Linux gives a new thread the name of the thread that created it, so
    // without this the helper appears in every diagnostic as a second thread with the same name
    // as the component's application thread.
    //
    // It puts itself where it belongs. A new thread also inherits the processor mask of its
    // creator, and the log is opened by the application thread, by then pinned to a processor
    // reserved for the order path. Where no processors were named, it is left where it lands.
    pthread_setname_np(pthread_self(), "WalSegmentPrep");
    if (!helper_cores_.empty() && !apply_thread_affinity_mask(0, helper_cores_)) {
        // Not fatal, and not worth stopping a log for. The helper still works; it is merely in
        // the wrong place, which is what it was before anyone asked it to move.
        helper_placement_failed_ = true;
    }

    const uint64_t kept = segments_kept_ready_;
    // While syncing is on, when the next sync is due; nothing while it is off.
    std::optional<std::chrono::steady_clock::time_point> next_sync_at;
    while (!stopping_.load(std::memory_order_acquire)) {
        const int64_t sync_interval = sync_interval_milliseconds_.load(std::memory_order_acquire);
        if (sync_interval <= 0) {
            next_sync_at.reset();
        } else {
            const auto now = std::chrono::steady_clock::now();
            if (sync_from_oldest_not_synced_next_.exchange(false, std::memory_order_acq_rel) || !next_sync_at.has_value() || now >= *next_sync_at) {
                oldest_segment_not_synced_ = sync_segments_from(oldest_segment_not_synced_);
                next_sync_at = now + std::chrono::milliseconds{sync_interval};
            }
        }
        const uint64_t writing = writing_.load(std::memory_order_acquire);
        const uint64_t next = std::max(prepared_through_.load(std::memory_order_relaxed), writing) + 1;
        Slot& slot = slots_[next % kept];
        // Nothing to do while enough are ready, or while the slot still holds a segment the writer
        // has not yet freed; the writer wakes this thread at its next roll, and while syncing is on it
        // wakes itself for the next sync.
        if (next > writing + kept || slot.full.load(std::memory_order_acquire)) {
            if (!wait_for_wake(next_sync_at)) {
                return;
            }
            continue;
        }
        OpenedSegment made;
        helper_chose_.store(next, std::memory_order_release);
        if (helper_delay_for_tests_.count() > 0) {
            std::this_thread::sleep_for(helper_delay_for_tests_);
        }
        try {
            made = create_and_map(next, helper_temporary_ending);
        } catch (const std::exception& e) {
            // Never let an exception cross a thread boundary. The writer finds no segment ready,
            // makes it itself, says why, and throws there if it cannot.
            if (!helper_failed_.load(std::memory_order_acquire)) {
                helper_failure_ = e.what();
                helper_failed_.store(true, std::memory_order_release);
            }
            // Waits for the writer's next roll, or the next sync, before trying again; a failed wait is the same as a wake.
            static_cast<void>(wait_for_wake(next_sync_at));
            continue;
        }
        // Published even if the writer has passed it meanwhile: a slot the writer has passed is freed
        // by the writer at its next roll, and only the writer frees a full slot.
        slot.segment = made;
        slot.full.store(true, std::memory_order_release);
        prepared_through_.store(next, std::memory_order_release);
    }
}

bool WalWriter::wait_for_wake(std::optional<std::chrono::steady_clock::time_point> next_sync_at) {
    // poll() takes -1 for no limit.
    int timeout_milliseconds = -1;
    if (next_sync_at.has_value()) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(*next_sync_at - std::chrono::steady_clock::now()).count();
        timeout_milliseconds = static_cast<int>(std::clamp<int64_t>(left, 0, 60'000));
    }
    pollfd wake{helper_wake_fd_, POLLIN, 0};
    const int ready = ::poll(&wake, 1, timeout_milliseconds);
    if (ready < 0) {
        return errno == EINTR;
    }
    if (ready == 0) {
        return true; // the next sync is due
    }
    uint64_t drained = 0;
    const ssize_t got = ::read(helper_wake_fd_, &drained, sizeof(drained));
    return got == static_cast<ssize_t>(sizeof(drained)) || errno == EINTR || errno == EAGAIN;
}

void WalWriter::note_sync(std::chrono::steady_clock::duration took, const std::string& failure) {
    if (!failure.empty()) {
        if (!sync_failed_.load(std::memory_order_acquire)) {
            sync_failure_ = failure;
            sync_failed_.store(true, std::memory_order_release);
        }
        return;
    }
    const int64_t microseconds = std::chrono::duration_cast<std::chrono::microseconds>(took).count();
    int64_t slowest = slowest_sync_microseconds_.load(std::memory_order_relaxed);
    while (microseconds > slowest && !slowest_sync_microseconds_.compare_exchange_weak(slowest, microseconds, std::memory_order_relaxed)) {}
    syncs_finished_.fetch_add(1, std::memory_order_release);
}

uint64_t WalWriter::sync_segments_from(uint64_t from) {
    const auto began = std::chrono::steady_clock::now();
    const uint64_t writing = writing_.load(std::memory_order_acquire);
    std::string failure;
    for (uint64_t segment = std::min(from, writing); segment <= writing && failure.empty(); ++segment) {
        // Opened by its name rather than through the writer's descriptor, which the writer closes when it moves on to the
        // next segment: the two threads share nothing for this. Syncing any descriptor of a file writes out its pages
        // written through a shared mapping.
        const std::string path = segment_path(segment);
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            // A segment deleted since, such as by cutting the WAL back, needs no sync.
            if (errno != ENOENT) {
                failure = "opening " + path + " to sync it: " + std::strerror(errno);
            }
            continue;
        }
        if (::fdatasync(fd) != 0) {
            failure = "syncing " + path + ": " + std::strerror(errno);
        }
        ::close(fd);
    }
    if (failure.empty() && writing > from) {
        // A segment begun since the last sync has a name in the directory that only a sync of the directory keeps.
        const int directory = ::open(directory_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory < 0 || ::fsync(directory) != 0) {
            failure = "syncing the directory " + directory_ + ": " + std::strerror(errno);
        }
        if (directory >= 0) {
            ::close(directory);
        }
    }
    note_sync(std::chrono::steady_clock::now() - began, failure);
    return failure.empty() ? writing : from;
}

bool WalWriter::sync_to_disk_every(std::chrono::milliseconds interval) {
    if (interval.count() <= 0) {
        throw PreconditionAssertion("WalWriter: the interval for syncing the WAL to disk must be above zero", __FILE__, __LINE__);
    }
    if (!helper_running_) {
        return false;
    }
    const int64_t was = sync_interval_milliseconds_.load(std::memory_order_acquire);
    // Set before the interval, so that a helper that sees the interval set sees this too, and syncs at once.
    if (was == 0) {
        sync_from_oldest_not_synced_next_.store(true, std::memory_order_release);
    }
    sync_interval_milliseconds_.store(interval.count(), std::memory_order_release);
    // Woken so that syncing turned on begins now, and a changed interval takes effect now.
    if (interval.count() != was) {
        wake_helper();
    }
    return true;
}

void WalWriter::stop_syncing_to_disk() {
    const int64_t was = sync_interval_milliseconds_.exchange(0, std::memory_order_acq_rel);
    // Woken so that it stops waiting for a sync that is no longer wanted.
    if (was != 0 && helper_running_) {
        wake_helper();
    }
}

WalWriter::SyncReport WalWriter::sync_report() {
    SyncReport report;
    report.syncs = syncs_finished_.load(std::memory_order_acquire);
    report.slowest = std::chrono::microseconds{slowest_sync_microseconds_.exchange(0, std::memory_order_relaxed)};
    if (sync_failed_.load(std::memory_order_acquire)) {
        report.failure = sync_failure_;
        sync_failed_.store(false, std::memory_order_release);
    }
    return report;
}

void WalWriter::release_passed_slots(uint64_t through) {
    for (size_t index = 0; index < segments_kept_ready_; ++index) {
        Slot& slot = slots_[index];
        if (slot.full.load(std::memory_order_acquire) && slot.segment.seg_num <= through) {
            release(slot.segment);
            slot.full.store(false, std::memory_order_release);
        }
    }
}

void WalWriter::release_all_slots() {
    if (slots_ == nullptr) {
        return;
    }
    for (size_t index = 0; index < segments_kept_ready_; ++index) {
        Slot& slot = slots_[index];
        if (slot.full.load(std::memory_order_acquire)) {
            release(slot.segment);
            slot.full.store(false, std::memory_order_release);
        }
    }
}

bool WalWriter::wait_until_prepared(std::chrono::milliseconds timeout) {
    return wait_until_prepared_through(writing_.load(std::memory_order_acquire) + segments_kept_ready_, timeout);
}

bool WalWriter::wait_until_helper_chooses(uint64_t segment, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (helper_chose_.load(std::memory_order_acquire) != segment) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return true;
}

bool WalWriter::wait_until_prepared_through(uint64_t segment, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (prepared_through_.load(std::memory_order_acquire) >= segment) {
            return true;
        }
        if (helper_failed_.load(std::memory_order_acquire)) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    return prepared_through_.load(std::memory_order_acquire) >= segment;
}

void WalWriter::close_segment() {
    if (mmap_ptr_ != nullptr) {
        ::munmap(mmap_ptr_, segment_size_);
        mmap_ptr_ = nullptr;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

// ensure_capacity() -- roll to next segment if needed

void WalWriter::ensure_capacity(size_t bytes_needed) {
    if (bytes_needed > segment_size_) {
        throw PubSubItcException(fmt::format("WalWriter: an entry of {} bytes is larger than a WAL segment, {} bytes; the configured segment size is "
                                             "too small for the records written",
                                             bytes_needed, segment_size_));
    }
    if (write_offset_ + bytes_needed <= segment_size_) {
        return;
    }

    const uint64_t next = current_segment_ + 1;
    Slot* slot = slots_ == nullptr ? nullptr : &slots_[next % segments_kept_ready_];
    if (helper_running_ && slot != nullptr && slot->full.load(std::memory_order_acquire) && slot->segment.seg_num == next) {
        // The common path, and the point of the whole arrangement: no open, no fill, no mmap on
        // this thread, so nothing here can wait on the filesystem.
        adopt(slot->segment);
        slot->segment = OpenedSegment{};
        slot->full.store(false, std::memory_order_release);
    } else {
        // None ready. Make it here rather than wait for the helper, and never append into a segment
        // whose blocks do not exist -- that is the defect this exists to prevent. This is the one
        // wait for the disk an order-handling thread may make (principle F4), so it is said.
        const auto began = std::chrono::steady_clock::now();
        adopt(create_and_map(next, writer_temporary_ending));
        ++segments_filled_inline_;
        if (helper_running_) {
            const auto took = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - began).count();
            const bool failed = helper_failed_.load(std::memory_order_acquire);
            warn(fmt::format("WalWriter: segment {} in {} was made by the writing thread, taking {} us, because none of the {} segment(s) kept ready "
                             "was ready{}",
                             next, directory_, took, segments_kept_ready_, failed ? " -- the helper failed: " + helper_failure_ : ""));
        }
    }

    // Any ready segment the writer has now passed, including one the helper finished just after the
    // writer made it here, is freed, so that its slot can take another.
    if (slots_ != nullptr) {
        release_passed_slots(next);
    }
    write_offset_ = 0;
    writing_.store(next, std::memory_order_release);
    if (helper_running_) {
        wake_helper();
    }
}

// append() -- the commit act

void WalWriter::append(int64_t record_id, const void* payload, size_t size) {
    append(record_id, payload, size, nullptr, 0);
}

void WalWriter::append(int64_t record_id, const void* first_piece, size_t first_size, const void* second_piece, size_t second_size) {
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    writer_thread_.check();
#endif
    const size_t payload_size = first_size + second_size;
    const size_t total = sizeof(WalEntryHeader) + payload_size + sizeof(uint32_t);
    ensure_capacity(total);

    WalEntryHeader header{};
    header.magic = entry_magic;
    header.payload_size = static_cast<uint32_t>(payload_size);
    header.record_id = record_id;
    header.filler = 0;

    uint8_t* dest = mmap_ptr_ + write_offset_;

    std::memcpy(dest, &header, sizeof(WalEntryHeader));
    std::memcpy(dest + sizeof(WalEntryHeader), first_piece, first_size);

    Crc32c crc;
    crc.feed(&header, sizeof(WalEntryHeader));
    crc.feed(first_piece, first_size);
    // memcpy must not be given a null pointer even for no bytes, and the one-piece form passes one.
    if (second_size > 0) {
        std::memcpy(dest + sizeof(WalEntryHeader) + first_size, second_piece, second_size);
        crc.feed(second_piece, second_size);
    }
    const uint32_t checksum = crc.finalize();

    std::memcpy(dest + sizeof(WalEntryHeader) + payload_size, &checksum, sizeof(uint32_t));

    write_offset_ += total;
}

} // namespaces
