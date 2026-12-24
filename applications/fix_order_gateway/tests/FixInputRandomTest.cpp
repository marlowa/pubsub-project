// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file FixInputRandomTest.cpp
 * @brief Damaged and random FIX given to the parts of the FIX gateway that read what a member sends.
 *
 * The FIX gateway reads a member's bytes with FixParser, which frames each message, checks its checksum and validates
 * it against the dictionary. For a NewOrderSingle the gateway then checks each repeating group's count against its
 * limit (first_group_over_limit), reads the groups into an arena (extract_new_order_single_groups), checks every field
 * against its limit and encodes the order to send on. This test drives that same sequence with FIX that a careless or
 * hostile member could send (docs/venue/messages_that_cannot_be_decoded.md, and BUG-0327 in docs/bug_list.md).
 *
 * Orders are built at random, with groups of random sizes, and then damaged in two ways. Damage to the bytes as sent
 * almost always breaks the checksum, so most such messages stop at the parser; damage to the body that is then framed
 * again with a correct BodyLength and CheckSum reaches the validator and the code after it. The damage includes group
 * counts that do not match the entries, counts of zero, negative and far too large, fields removed and repeated,
 * separators and equals signs moved, and bytes that were never FIX at all. Nothing may throw; the parser must never
 * say it consumed more bytes than it was given; and every string the gateway took from a message is read back, so that
 * a view pointing outside the member's bytes is found by the address sanitizer when the test runs under it.
 *
 * The seed is fixed, so that a failure can be repeated exactly. Set FIX_RANDOM_INPUT_CASES to change how many damaged
 * messages are tried (20,000 by default), and FIX_RANDOM_INPUT_SEED to try another seed.
 */

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <fix_codec/FixMessageReader.hpp>
#include <fix_codec/FixReject.hpp>
#include <fix_orders.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>

#include "FixGroupExtractor.hpp"
#include "FixMessage.hpp"
#include "FixParser.hpp"
#include "OrderFieldChecks.hpp"
#include "OrderFieldLimits.hpp"

namespace fix_order_gateway::tests {

namespace {

namespace app = pubsub_itc_fw_app;

// The seed and the number of damaged messages, unless the environment says otherwise.
constexpr int64_t default_seed = 20'261'210;
constexpr int64_t default_cases = 20'000;

// The gateway's group arena starts at this size and doubles, as the gateway's does, up to its ceiling
// (FixOrderGatewayThread::initial_group_arena_size and max_group_arena_size).
constexpr size_t initial_group_arena_size = 4096;
constexpr size_t max_group_arena_size = size_t{1} << 20;

constexpr char separator = '\x01';

int64_t setting_from_environment(const char* name, int64_t default_value) {
    const char* text = std::getenv(name); // NOLINT(concurrency-mt-unsafe) -- read once, before any thread is started
    if (text == nullptr) {
        return default_value;
    }
    return std::strtoll(text, nullptr, 10);
}

class RandomFix {
  public:
    explicit RandomFix(uint64_t seed) : generator_(seed) {}

    size_t number_up_to(size_t largest) {
        return std::uniform_int_distribution<size_t>(0, largest)(generator_);
    }

    bool chance(int one_in) {
        return number_up_to(static_cast<size_t>(one_in) - 1) == 0;
    }

    // A field value of printable characters, which FIX allows, of up to @p longest characters.
    std::string value(size_t longest = 12) {
        std::string text(number_up_to(longest) + 1, ' ');
        for (auto& character : text) {
            character = static_cast<char>('!' + number_up_to('~' - '!'));
        }
        return text;
    }

    // One of the values that, written where a group's count is, tests how carefully the count is read.
    std::string awkward_count() {
        static const std::array<std::string_view, 10> counts = {"0", "-1", "1", "2", "17", "2147483647", "2147483648", "4294967295", "99999999999999999999",
                                                                ""};
        return std::string(counts[number_up_to(counts.size() - 1)]);
    }

    uint64_t whole_number() {
        return generator_();
    }

  private:
    std::mt19937_64 generator_;
};

std::string field(int tag, const std::string& value) {
    return std::to_string(tag) + "=" + value + separator;
}

// A NewOrderSingle body, from MsgType to the last field before CheckSum, with groups of random sizes.
std::string random_order_body(RandomFix& random) {
    std::string body = field(35, "D") + field(49, "MEMBER") + field(56, "GATEWAY") + field(34, std::to_string(random.number_up_to(1000) + 1)) +
                       field(52, "20261210-12:00:00.000") + field(11, random.value()) + field(55, random.value(8)) + field(54, random.chance(2) ? "1" : "2") +
                       field(60, "20261210-12:00:00.000") + field(38, std::to_string(random.number_up_to(1000))) + field(40, "2") +
                       field(44, std::to_string(random.number_up_to(500)));
    const size_t parties = random.number_up_to(4);
    if (parties > 0) {
        body += field(fix_group_tag::no_party_ids, std::to_string(parties));
        for (size_t party = 0; party < parties; ++party) {
            body += field(fix_group_tag::party_id, random.value()) + field(fix_group_tag::party_id_source, "D") + field(fix_group_tag::party_role, "3");
            const size_t sub_ids = random.number_up_to(3);
            if (sub_ids > 0) {
                body += field(fix_group_tag::no_party_sub_ids, std::to_string(sub_ids));
                for (size_t sub = 0; sub < sub_ids; ++sub) {
                    body += field(fix_group_tag::party_sub_id, random.value()) + field(803, "1");
                }
            }
        }
    }
    const size_t underlyings = random.number_up_to(4);
    if (underlyings > 0) {
        body += field(fix_group_tag::no_underlyings, std::to_string(underlyings));
        for (size_t underlying = 0; underlying < underlyings; ++underlying) {
            body += field(fix_group_tag::underlying_symbol, random.value(8));
        }
    }
    return body;
}

// Puts the BeginString and BodyLength in front of @p body and a correct CheckSum after it.
std::string framed(const std::string& body) {
    std::string message = "8=FIXT.1.1" + std::string(1, separator) + "9=" + std::to_string(body.size()) + separator + body;
    unsigned sum = 0;
    for (const char character : message) {
        sum += static_cast<unsigned char>(character);
    }
    const unsigned checksum = sum % 256;
    message += "10=" + std::string(checksum < 100 ? "0" : "") + std::string(checksum < 10 ? "0" : "") + std::to_string(checksum) + separator;
    return message;
}

// The fields of @p body, each with its separator.
std::vector<std::string> fields_of(const std::string& body) {
    std::vector<std::string> fields;
    size_t start = 0;
    while (start < body.size()) {
        size_t end = body.find(separator, start);
        end = (end == std::string::npos) ? body.size() : end + 1;
        fields.push_back(body.substr(start, end - start));
        start = end;
    }
    return fields;
}

std::string joined(const std::vector<std::string>& fields) {
    std::string body;
    for (const auto& part : fields) {
        body += part;
    }
    return body;
}

// The body of @p body damaged in one of the ways a member could damage it; the caller frames it again.
std::string damaged_body(const std::string& body, RandomFix& random) {
    std::vector<std::string> fields = fields_of(body);
    if (fields.empty()) {
        return body;
    }
    const size_t chosen = random.number_up_to(fields.size() - 1);
    switch (random.number_up_to(6)) {
        case 0: { // a group's count, or any field's value, replaced by an awkward count
            std::vector<size_t> counts;
            for (size_t index = 0; index < fields.size(); ++index) {
                const std::string_view tag = std::string_view(fields[index]).substr(0, fields[index].find('='));
                if (tag == "453" || tag == "802" || tag == "711") {
                    counts.push_back(index);
                }
            }
            const size_t target = counts.empty() ? chosen : counts[random.number_up_to(counts.size() - 1)];
            fields[target] = fields[target].substr(0, fields[target].find('=') + 1) + random.awkward_count() + separator;
            break;
        }
        case 1: // a field removed
            fields.erase(fields.begin() + static_cast<std::ptrdiff_t>(chosen));
            break;
        case 2: // a field repeated
            fields.insert(fields.begin() + static_cast<std::ptrdiff_t>(chosen), fields[chosen]);
            break;
        case 3: // a field moved
            std::swap(fields[chosen], fields[random.number_up_to(fields.size() - 1)]);
            break;
        case 4: { // one byte changed, possibly to a separator or an equals sign
            std::string& target = fields[chosen];
            const std::array<char, 4> awkward = {separator, '=', '\0', static_cast<char>(0xff)};
            target[random.number_up_to(target.size() - 1)] =
                random.chance(2) ? awkward[random.number_up_to(awkward.size() - 1)] : static_cast<char>(random.whole_number());
            break;
        }
        case 5: // a field of any tag inserted
            fields.insert(fields.begin() + static_cast<std::ptrdiff_t>(chosen), field(static_cast<int>(random.number_up_to(10'000)), random.value()));
            break;
        default: // cut short
            fields.resize(chosen);
            break;
    }
    return joined(fields);
}

std::string damaged_bytes(const std::string& message, RandomFix& random) {
    std::string bytes = message;
    switch (random.number_up_to(3)) {
        case 0: // cut short
            bytes.resize(random.number_up_to(bytes.size()));
            break;
        case 1: // one byte changed
            bytes[random.number_up_to(bytes.size() - 1)] = static_cast<char>(random.whole_number());
            break;
        case 2: // bytes that were never FIX
            bytes.assign(random.number_up_to(300), '\0');
            for (auto& byte : bytes) {
                byte = static_cast<char>(random.whole_number());
            }
            break;
        default: // a second message after the first, the second cut short
            bytes += message.substr(0, random.number_up_to(message.size()));
            break;
    }
    return bytes;
}

fix_common::OrderFieldLimits limits() {
    fix_common::OrderFieldLimits result;
    result.max_security_id_length = 32;
    result.max_security_id_source_length = 4;
    result.max_account_length = 32;
    result.max_ex_destination_length = 32;
    result.max_exec_inst_length = 32;
    result.max_text_length = 128;
    result.max_party_id_length = 32;
    result.max_party_sub_id_length = 32;
    result.max_underlying_security_id_length = 32;
    result.max_party_entries = 16;
    result.max_party_sub_id_entries = 8;
    result.max_underlying_entries = 16;
    return result;
}

// What the gateway does with a NewOrderSingle that passed the parser: check the group counts, read the groups, check
// every field, and encode the order. Returns the total length of every string read from the groups, so that each is
// read.
size_t handle_as_the_gateway_does(const fix_codec::FixMessageReader& reader, std::vector<uint8_t>& group_arena_buffer) {
    app::NewOrderSingle order;
    order.cl_ord_id = "ORDER";
    order.symbol = "BHP";
    order.order_qty = "100";
    fix_common::FieldOverLimit over_limit = first_group_over_limit(reader, limits());
    if (over_limit.exists()) {
        return 0;
    }
    for (;;) {
        pubsub_itc_fw::BumpAllocator group_arena(group_arena_buffer.data(), group_arena_buffer.size());
        order.no_underlyings = {};
        order.no_party_i_ds = {};
        extract_new_order_single_groups(reader, group_arena, order);
        if (group_arena.bytes_used() <= group_arena_buffer.size() || group_arena_buffer.size() >= max_group_arena_size) {
            break;
        }
        group_arena_buffer.resize(std::max(group_arena.bytes_used(), group_arena_buffer.size() * 2));
    }
    size_t characters_read = 0;
    for (const auto& party : order.no_party_i_ds) {
        characters_read += party.party_id.size();
        for (const auto& sub : party.no_party_sub_i_ds) {
            characters_read += sub.party_sub_id.size();
        }
    }
    for (const auto& underlying : order.no_underlyings) {
        characters_read += underlying.underlying_symbol.size() + underlying.underlying_security_id.size() + underlying.underlying_qty.size();
    }
    // Read every byte too, not only the lengths, so that a view outside the message is touched.
    for (const auto& party : order.no_party_i_ds) {
        for (const char character : party.party_id) {
            characters_read += static_cast<unsigned char>(character) == 0 ? 1U : 0U;
        }
    }
    over_limit = fix_common::first_new_order_field_over_limit(order, limits());
    if (!over_limit.exists()) {
        size_t bytes_written = 0;
        size_t bytes_needed = 0;
        static_cast<void>(app::encode(order, nullptr, 0, bytes_written, bytes_needed));
        std::vector<uint8_t> encoded(bytes_needed);
        EXPECT_TRUE(app::encode(order, encoded.data(), encoded.size(), bytes_written, bytes_needed));
    }
    return characters_read;
}

// Feeds @p input to a parser as the gateway does: each call is given what is left after the bytes the last call
// consumed, until a call consumes nothing. Returns how many messages reached the gateway's handling.
int feed_as_the_gateway_does(const std::string& input, pubsub_itc_fw::tests_common::LoggerWithSink& logger, std::vector<uint8_t>& group_arena_buffer) {
    int handled = 0;
    fix_session::FixParser parser(
        logger.logger,
        [&handled, &group_arena_buffer](const fix_session::ParsedFixMessage& message, const fix_codec::FixMessageReader& reader) {
            if (message.msg_type() == "D") {
                static_cast<void>(handle_as_the_gateway_does(reader, group_arena_buffer));
                ++handled;
            }
        },
        [](const fix_session::ParsedFixMessage&, const fix_codec::FixReject&) {});
    // A copy exactly the input's size, so that a read past its end is outside the allocation.
    const std::vector<uint8_t> bytes(input.begin(), input.end());
    size_t offset = 0;
    while (offset < bytes.size()) {
        const size_t consumed = parser.feed(bytes.data() + offset, bytes.size() - offset);
        EXPECT_LE(consumed, bytes.size() - offset) << "the parser consumed more bytes than it was given";
        if (consumed == 0 || consumed > bytes.size() - offset) {
            break;
        }
        offset += consumed;
    }
    return handled;
}

} // un-named namespace

TEST(FixInputRandomTest, RandomOrdersFramedCorrectlyReachTheGatewaysHandling) {
    // The damaged messages are only worth something if undamaged ones get through the parser and the validator:
    // otherwise every case would stop at the first check and the code after it would never be reached.
    RandomFix random(static_cast<uint64_t>(setting_from_environment("FIX_RANDOM_INPUT_SEED", default_seed)));
    pubsub_itc_fw::tests_common::LoggerWithSink logger;
    std::vector<uint8_t> group_arena_buffer(initial_group_arena_size);
    for (int round = 0; round < 200; ++round) {
        const std::string message = framed(random_order_body(random));
        ASSERT_EQ(feed_as_the_gateway_does(message, logger, group_arena_buffer), 1) << "round " << round << ": " << message;
    }
}

TEST(FixInputRandomTest, DamagedFixNeverMakesTheGatewaysReadingMisbehave) {
    const int64_t cases = setting_from_environment("FIX_RANDOM_INPUT_CASES", default_cases);
    RandomFix random(static_cast<uint64_t>(setting_from_environment("FIX_RANDOM_INPUT_SEED", default_seed)));
    pubsub_itc_fw::tests_common::LoggerWithSink logger;
    std::vector<uint8_t> group_arena_buffer(initial_group_arena_size);
    int64_t reached_handling = 0;
    for (int64_t case_number = 0; case_number < cases; ++case_number) {
        std::string body = random_order_body(random);
        for (size_t changes = random.number_up_to(2) + 1; changes > 0; --changes) {
            body = damaged_body(body, random);
        }
        // Most cases are framed again, so that they get past the checksum; the rest are damaged as sent.
        const std::string input = random.chance(4) ? damaged_bytes(framed(random_order_body(random)), random) : framed(body);
        try {
            reached_handling += feed_as_the_gateway_does(input, logger, group_arena_buffer);
        } catch (const std::exception& error) {
            FAIL() << "case " << case_number << " threw " << error.what() << " on input: " << input;
        }
        if (::testing::Test::HasFailure()) {
            FAIL() << "stopped at case " << case_number << " so that the first failure can be repeated; input: " << input;
        }
    }
    // Damage that leaves a message valid is common enough that many reach the gateway's handling, which is what makes
    // the test reach past the parser.
    EXPECT_GT(reached_handling, cases / 10) << "too few damaged messages got past the parser to test what comes after it";
}

} // namespaces
