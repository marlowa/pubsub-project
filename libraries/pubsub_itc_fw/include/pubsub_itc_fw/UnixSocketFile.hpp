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
 * @brief Lets two programs on the same machine find each other and connect, by means of a file whose path both of them know.
 *
 * **What it is for.** Two programs that want to share memory must first have a connection of a special kind, called a Unix domain
 * socket. It works like a TCP connection, but only between programs on one machine, and it can do something TCP cannot: one program
 * can use it to hand the other an open file or a piece of memory. SharedMemoryAgreement uses the connection for exactly that.
 *
 * A TCP program is found by its address and port number. A Unix domain socket is found by the path of a file instead. The file holds
 * no data. It is only the name by which the listening program can be found.
 *
 * **How it is used.** One program calls listen() with the path, which creates the file, and then calls accept() whenever descriptor()
 * is readable. The other program calls connect() with the same path. Each then has one end of the connection.
 *
 * **Who may connect.** Whoever can reach the file could connect to the program, and whoever can write in its directory could put a
 * file of their own there and be taken for the program. So the file must be in a directory that only the directory's owner and group
 * can reach. Both listen() and connect() refuse any other directory, and say so in the reason they return.
 *
 * **When the file is removed.** The file is removed when this object is destroyed. A program that is killed has no chance to do that,
 * so its file stays behind, and Linux does not let another program listen at a path where a file exists. listen() therefore looks for
 * such a file, and tries to connect to it. If Linux refuses the connection, no program is listening, and the file is removed and a new
 * one is made. If a program is listening, its file is left alone, and listen() returns a reason instead.
 *
 * **Only one program at a time may call listen() for a path.** If two did so at the same moment, both could find the same file left
 * behind, and the second could remove the file the first had just made. The first would then wait for connections that could never
 * arrive. This class cannot prevent that. The caller must, by holding an ExclusiveUse before it calls listen().
 *
 * **How long the path may be.** Linux limits the path of a Unix domain socket to 107 characters, although an ordinary file may have a
 * path of 4,095. An installation in a deep directory could easily exceed that. This class works round the limit, so the directory may
 * have a path of any length that Linux allows for a file. Only the name of the file itself is limited, to about 80 characters. The
 * comments in open_place(), in UnixSocketFile.cpp, explain how it is done.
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
