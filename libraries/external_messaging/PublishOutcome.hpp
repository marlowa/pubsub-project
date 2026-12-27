#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace external_messaging {

/// What became of a call to publish a message. What OAR does about each is in docs/pubsub/oar_external_stream.md, section 13.5.
enum class PublishOutcome : uint8_t {
    Accepted,      ///< The producer has taken the message. Whether it is stored is reported later.
    QueueFull,     ///< The producer holds its limit of unconfirmed messages. The same message can be given again later.
    TooLarge,      ///< The message is larger than the topic accepts. Trying again cannot help.
    UnknownTopic,  ///< The external messaging system says that the topic does not exist.
    ProducerBroken ///< The producer can publish nothing more until it is started again.
};

} // namespaces
