#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string>

namespace pubsub_itc_fw {

/**
 * @brief Holds a file or a directory for this program alone, against any other program that asks for it in the same way.
 *
 * A program started a second time by mistake has the same configuration as the copy that is running, and so the same files. It would
 * empty the running copy's log, and write in its WAL and its open orders. Whatever writes one of those files holds it with an object of
 * this class for as long as it is open, and takes it before changing anything, so a second copy is refused and changes nothing.
 *
 * It is an advisory lock taken with flock(). The operating system releases it when the program ends, however it ends, so nothing is left
 * behind for the next start to trip over. A program that only reads the file does not ask, and is not held up.
 *
 * This is for a file held for as long as a program runs. FileLock is for one held for a moment, and waits its turn; this never waits.
 */
class ExclusiveUse {
  public:
    ~ExclusiveUse();

    /**
     * @brief Takes the file or directory at @p path. A file that does not exist is created, empty.
     *
     * Throws FileInUseException if another holder has it, and PubSubItcException if it cannot be opened.
     */
    explicit ExclusiveUse(const std::string& path);

    ExclusiveUse(const ExclusiveUse&) = delete;
    ExclusiveUse& operator=(const ExclusiveUse&) = delete;

  private:
    int file_descriptor_{-1};
};

} // namespaces
