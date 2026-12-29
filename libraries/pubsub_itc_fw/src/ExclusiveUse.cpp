// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cerrno>
#include <string>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <pubsub_itc_fw/ExclusiveUse.hpp>
#include <pubsub_itc_fw/FileInUseException.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/StringUtils.hpp>

namespace pubsub_itc_fw {

ExclusiveUse::~ExclusiveUse() {
    // Closing the only descriptor of this open file releases the lock.
    ::close(file_descriptor_);
}

ExclusiveUse::ExclusiveUse(const std::string& path) {
    // Read-only first, because a directory can be opened in no other way. O_NONBLOCK changes nothing for a file or a directory; without it, a
    // path that turned out to name a pipe would keep the program waiting here for something to write to the pipe.
    file_descriptor_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (file_descriptor_ < 0 && errno == ENOENT) {
        file_descriptor_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    }
    if (file_descriptor_ < 0) {
        throw PubSubItcException("cannot open '" + path + "': " + StringUtils::get_errno_string());
    }
    if (::flock(file_descriptor_, LOCK_EX | LOCK_NB) != 0) {
        const bool held = errno == EWOULDBLOCK;
        const std::string reason = StringUtils::get_errno_string();
        ::close(file_descriptor_);
        if (held) {
            throw FileInUseException("'" + path + "' is in use by another program: this program is probably running already");
        }
        throw PubSubItcException("cannot lock '" + path + "': " + reason);
    }
}

} // namespaces
