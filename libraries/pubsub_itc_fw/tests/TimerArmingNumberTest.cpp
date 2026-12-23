// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/TimerArmingNumber.hpp>

namespace pubsub_itc_fw::tests {

// A timer never yet started holds the default number, zero, so no number a start is given may be zero, or a ring of
// that start would match a timer that had never been started.
TEST(TimerArmingNumberTest, TheNextNumberIsNeverZero) {
    EXPECT_FALSE(TimerArmingNumber{}.is_valid());
    EXPECT_EQ(next_arming_number(TimerArmingNumber{}), TimerArmingNumber(1));
    EXPECT_EQ(next_arming_number(TimerArmingNumber(41)), TimerArmingNumber(42));

    const TimerArmingNumber largest(std::numeric_limits<uint32_t>::max());
    EXPECT_EQ(next_arming_number(largest), TimerArmingNumber(1)) << "the number after the largest was not one";
}

} // namespaces
