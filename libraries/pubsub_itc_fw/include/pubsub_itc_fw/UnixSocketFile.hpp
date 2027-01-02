#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <memory>
#include <string>
#include <tuple>

#include <sys/types.h>

#include <pubsub_itc_fw/FileDescriptor.hpp>

namespace pubsub_itc_fw {

/** @ingroup messaging_subsystem */

/**
 * @brief The file by which another program on the same machine finds this one, and the Unix domain socket that listens there
 *        (docs/framework/shared_memory_between_programs.md, "Agreeing to use the memory").
 *
 * The file must be in a directory that only its owner and its group can reach, so that no other user of the machine can connect, or put
 * a file of their own in its place. The file is removed when this is destroyed. A program that is killed leaves it behind, and the next
 * to listen there replaces it, if nobody is listening. Two programs must not do that for one path at the same moment, which the caller
 * sees to, with ExclusiveUse.
 *
 * **The length of the path.** Linux limits the path of a Unix domain socket to 107 characters, where an ordinary file may have 4,095. A
 * caller of this class need not think of it: the directory may have a path of any length, and only the name of the file is limited, to about
 * 80 characters. open_place, in the source file, says how. It opens the directory first and names the file from there, which also means that
 * the directory that was checked is the one that is used.
 */
class UnixSocketFile {
  public:
    ~UnixSocketFile();
    UnixSocketFile(const UnixSocketFile&) = delete;
    UnixSocketFile& operator=(const UnixSocketFile&) = delete;

    /**
     * @brief Makes the file and listens.
     * @param[in] path Where the file is to be. Its directory must exist.
     * @return What listens, or nullptr and the reason.
     */
    [[nodiscard]] static std::tuple<std::unique_ptr<UnixSocketFile>, std::string> listen(const std::string& path);

    /**
     * @brief Takes one connection that another program has made. Never waits.
     * @return The connected socket, which does not wait either, and no reason. If there was none to take, a closed descriptor and no
     *         reason. If one could not be taken, a closed descriptor and the reason.
     */
    [[nodiscard]] std::tuple<FileDescriptor, std::string> accept() const;

    /**
     * @brief Connects to the program that listens at a path. Never waits: on one machine a connection is made at once or not at all.
     * @return The connected socket, which does not wait either, or a closed descriptor and the reason.
     */
    [[nodiscard]] static std::tuple<FileDescriptor, std::string> connect(const std::string& path);

    /// Readable when there is a connection to accept.
    [[nodiscard]] int descriptor() const {
        return listener_.get();
    }

  private:
    UnixSocketFile(std::string path, FileDescriptor directory, std::string name, FileDescriptor listener, dev_t device, ino_t inode);

    std::string path_;
    FileDescriptor directory_;
    std::string name_;
    FileDescriptor listener_;
    /// Which file this made, so that it does not remove one that another program has put there since.
    dev_t device_;
    ino_t inode_;
};

} // namespaces
