#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <pubsub_itc_fw/PubSubItcException.hpp>

namespace pubsub_itc_fw {

/**
 * @brief Thrown by ExclusiveUse when another program holds the file, which is probably a running copy of this one.
 *
 * It is told apart from the other reasons a file cannot be opened because nothing is wrong with the file. A caller that replaces a
 * damaged file with a new one must not do so here: it would take the file away from the program that is using it.
 */
class FileInUseException : public PubSubItcException {
  public:
    using PubSubItcException::PubSubItcException;
};

} // namespaces
