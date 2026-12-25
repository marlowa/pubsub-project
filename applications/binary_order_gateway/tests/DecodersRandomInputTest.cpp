// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file DecodersRandomInputTest.cpp
 * @brief Damaged and random bytes given to the decoders of every message a member can send on the binary protocol.
 *
 * A member's binary order is decoded by the binary gateway, and the gateway then forwards the member's own bytes, inside
 * a WalRecord envelope, to the sequencers; both matching engines decode the same bytes again from the WAL. So the bytes
 * a member chooses reach three decoders in three components, and a decoder that misbehaves on them can stop all three
 * (docs/venue/messages_that_cannot_be_decoded.md, and BUG-0327 in docs/bug_list.md).
 *
 * Each message type is given valid encodings of messages filled at random, and then those encodings damaged in the
 * ways a careless or hostile sender would damage them: cut short at every length, single bytes changed, four-byte
 * lengths overwritten with values from zero to the largest, several changes at once, extra bytes on the end, and bytes
 * that were never an encoding at all. Each is decoded into a decode arena of three sizes, each buffer exactly as large
 * as its size, so that the address sanitizer reports any read or write past an end. A decode must not throw; when it
 * reports success it must say it consumed no more bytes than it was given, and every field it produced is read back
 * (to_string and first_invalid_field), so that a field pointing outside the input is found too.
 *
 * Run in the ordinary build this finds exceptions and decodes that claim more bytes than they had. Run in the address
 * sanitizer build (scripts/build.py --asan) it also finds reads and writes outside the input and the arena.
 *
 * The seed is fixed, so that a failure can be repeated exactly. Set DECODER_RANDOM_INPUT_CASES to change how many
 * damaged inputs each message type is given (50,000 by default), and DECODER_RANDOM_INPUT_SEED to try another seed.
 */

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/BumpAllocator.hpp>

#include <binary_session.hpp>
#include <fix_orders.hpp>
#include <leader_follower.hpp>

namespace binary_order_gateway::tests {

namespace {

namespace app = pubsub_itc_fw_app;

using Bytes = std::vector<uint8_t>;

// The seed and the number of damaged inputs for each message type, unless the environment says otherwise.
constexpr int64_t default_seed = 20'261'210;
constexpr int64_t default_cases = 50'000;

int64_t setting_from_environment(const char* name, int64_t default_value) {
    const char* text = std::getenv(name); // NOLINT(concurrency-mt-unsafe) -- read once, before any thread is started
    if (text == nullptr) {
        return default_value;
    }
    return std::strtoll(text, nullptr, 10);
}

// Draws the parts of a message at random. The strings it returns are kept in it, because the messages hold views of
// them until they are encoded.
class RandomParts {
  public:
    explicit RandomParts(uint64_t seed) : generator_(seed) {}

    std::mt19937_64& generator() {
        return generator_;
    }

    size_t number_up_to(size_t largest) {
        return std::uniform_int_distribution<size_t>(0, largest)(generator_);
    }

    bool chance(int one_in) {
        return number_up_to(static_cast<size_t>(one_in) - 1) == 0;
    }

    uint8_t byte() {
        return static_cast<uint8_t>(number_up_to(255));
    }

    int64_t whole_number() {
        return static_cast<int64_t>(generator_());
    }

    // A string of up to 40 characters, any byte value, kept until clear() is called.
    std::string_view text() {
        std::string value(number_up_to(40), '\0');
        for (auto& character : value) {
            character = static_cast<char>(byte());
        }
        kept_strings_.push_back(std::make_unique<std::string>(std::move(value)));
        return *kept_strings_.back();
    }

    template <typename Enumeration> Enumeration enumeration() {
        return static_cast<Enumeration>(byte());
    }

    // Space for group entries, kept until clear() is called.
    template <typename Entry> Entry* entries(size_t count) {
        auto storage = std::make_shared<std::vector<Entry>>(count);
        kept_entries_.push_back(storage);
        return storage->data();
    }

    void clear() {
        kept_strings_.clear();
        kept_entries_.clear();
    }

  private:
    std::mt19937_64 generator_;
    std::vector<std::unique_ptr<std::string>> kept_strings_;
    std::vector<std::shared_ptr<void>> kept_entries_;
};

template <typename Message> Bytes encoded(const Message& message) {
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    static_cast<void>(app::encode(message, nullptr, 0, bytes_written, bytes_needed));
    Bytes bytes(bytes_needed);
    if (!app::encode(message, bytes.data(), bytes.size(), bytes_written, bytes_needed)) {
        ADD_FAILURE() << "a message filled at random did not encode";
        return {};
    }
    bytes.resize(bytes_written);
    return bytes;
}

Bytes random_new_order_single(RandomParts& parts) {
    app::NewOrderSingle order;
    order.cl_ord_id = parts.text();
    order.side = parts.enumeration<app::Side>();
    order.symbol = parts.text();
    order.ord_type = parts.enumeration<app::OrdType>();
    order.transact_time = parts.whole_number();
    order.order_qty = parts.text();
    order.has_security_id = parts.chance(2);
    order.security_id = parts.text();
    order.has_security_id_source = parts.chance(2);
    order.security_id_source = parts.text();
    order.has_price = parts.chance(2);
    order.price = parts.text();
    order.has_stop_px = parts.chance(2);
    order.stop_px = parts.text();
    order.has_time_in_force = parts.chance(2);
    order.time_in_force = parts.enumeration<app::TimeInForce>();
    order.has_account = parts.chance(2);
    order.account = parts.text();
    order.has_ex_destination = parts.chance(2);
    order.ex_destination = parts.text();
    order.has_exec_inst = parts.chance(2);
    order.exec_inst = parts.text();
    order.has_min_qty = parts.chance(2);
    order.min_qty = parts.text();
    order.has_max_floor = parts.chance(2);
    order.max_floor = parts.text();
    order.has_expire_time = parts.chance(2);
    order.expire_time = parts.whole_number();
    order.has_text = parts.chance(2);
    order.text = parts.text();

    const size_t party_count = parts.number_up_to(4);
    auto* party_entries = parts.entries<app::PartyIDs>(party_count);
    for (size_t index = 0; index < party_count; ++index) {
        auto& party = party_entries[index];
        party.has_party_id = parts.chance(2);
        party.party_id = parts.text();
        party.has_party_id_source = parts.chance(2);
        party.party_id_source = parts.enumeration<app::PartyIDSource>();
        party.has_party_role = parts.chance(2);
        party.party_role = parts.enumeration<app::PartyRole>();
        const size_t sub_count = parts.number_up_to(3);
        auto* sub_entries = parts.entries<app::PartySubIDs>(sub_count);
        for (size_t sub_index = 0; sub_index < sub_count; ++sub_index) {
            sub_entries[sub_index].has_party_sub_id = parts.chance(2);
            sub_entries[sub_index].party_sub_id = parts.text();
            sub_entries[sub_index].has_party_sub_id_type = parts.chance(2);
            sub_entries[sub_index].party_sub_id_type = parts.enumeration<app::PartySubIDType>();
        }
        party.no_party_sub_i_ds = app::ListView<app::PartySubIDs>{sub_entries, sub_count};
    }
    order.no_party_i_ds = app::ListView<app::PartyIDs>{party_entries, party_count};

    const size_t underlying_count = parts.number_up_to(4);
    auto* underlying_entries = parts.entries<app::Underlyings>(underlying_count);
    for (size_t index = 0; index < underlying_count; ++index) {
        auto& underlying = underlying_entries[index];
        underlying.has_underlying_symbol = parts.chance(2);
        underlying.underlying_symbol = parts.text();
        underlying.has_underlying_security_id = parts.chance(2);
        underlying.underlying_security_id = parts.text();
        underlying.has_underlying_qty = parts.chance(2);
        underlying.underlying_qty = parts.text();
    }
    order.no_underlyings = app::ListView<app::Underlyings>{underlying_entries, underlying_count};
    return encoded(order);
}

Bytes random_order_cancel_request(RandomParts& parts) {
    app::OrderCancelRequest cancel;
    cancel.orig_cl_ord_id = parts.text();
    cancel.cl_ord_id = parts.text();
    cancel.side = parts.enumeration<app::Side>();
    cancel.symbol = parts.text();
    cancel.transact_time = parts.whole_number();
    cancel.has_order_qty = parts.chance(2);
    cancel.order_qty = parts.text();
    cancel.has_account = parts.chance(2);
    cancel.account = parts.text();
    cancel.has_text = parts.chance(2);
    cancel.text = parts.text();
    return encoded(cancel);
}

Bytes random_logon(RandomParts& parts) {
    app::Logon logon;
    logon.comp_id = parts.text();
    logon.password = parts.text();
    logon.target_comp_id = parts.text();
    return encoded(logon);
}

Bytes random_trading_session_status_request(RandomParts& parts) {
    app::TradingSessionStatusRequest request;
    request.request_id = parts.text();
    return encoded(request);
}

Bytes random_logout(RandomParts& parts) {
    app::Logout logout;
    logout.text = parts.text();
    return encoded(logout);
}

// The envelope the binary gateway puts a member's order in, with the order's bytes inside it.
Bytes random_wal_record(RandomParts& parts) {
    const Bytes inner = parts.chance(2) ? random_new_order_single(parts) : random_order_cancel_request(parts);
    app::WalRecord record;
    record.seq_no = parts.whole_number();
    record.pdu_id = static_cast<int16_t>(parts.whole_number());
    record.payload = app::BytesView{inner.data(), inner.size()};
    record.wall_time_ns = parts.whole_number();
    record.has_gateway_session_connection_id = parts.chance(2);
    record.gateway_session_connection_id = static_cast<int32_t>(parts.whole_number());
    record.has_sender_comp_id = parts.chance(2);
    record.sender_comp_id = parts.text();
    record.has_origin_gateway_id = parts.chance(2);
    record.origin_gateway_id = static_cast<int16_t>(parts.whole_number());
    record.has_gateway_ingress_ns = parts.chance(2);
    record.gateway_ingress_ns = parts.whole_number();
    record.poss_resend = parts.chance(2);
    record.has_cl_ord_id = parts.chance(2);
    record.cl_ord_id = parts.text();
    return encoded(record);
}

// Four-byte values that, written where a length or a count is, make a decoder's arithmetic go wrong if it is not
// careful: none, one, the size of the input, one more, and the largest values of a signed and an unsigned count.
std::array<uint32_t, 6> interesting_lengths(size_t input_size) {
    return {0U, 1U, static_cast<uint32_t>(input_size), static_cast<uint32_t>(input_size + 1), 0x7fffffffU, 0xffffffffU};
}

// One damaged copy of @p valid, chosen at random from the ways a sender can damage an encoding.
Bytes damaged(const Bytes& valid, RandomParts& parts) {
    Bytes bytes = valid;
    switch (parts.number_up_to(5)) {
        case 0: // cut short
            bytes.resize(parts.number_up_to(valid.size()));
            break;
        case 1: // one byte changed
            if (!bytes.empty()) {
                bytes[parts.number_up_to(bytes.size() - 1)] = parts.byte();
            }
            break;
        case 2: // a length or a count overwritten
            if (bytes.size() >= 4) {
                const auto values = interesting_lengths(bytes.size());
                const uint32_t value = parts.chance(2) ? values[parts.number_up_to(values.size() - 1)] : static_cast<uint32_t>(parts.whole_number());
                const size_t offset = parts.number_up_to(bytes.size() - 4);
                for (size_t index = 0; index < 4; ++index) {
                    bytes[offset + index] = static_cast<uint8_t>(value >> (8 * index));
                }
            }
            break;
        case 3: // several changes at once
            for (size_t change = parts.number_up_to(6) + 2; change > 0 && !bytes.empty(); --change) {
                bytes[parts.number_up_to(bytes.size() - 1)] = parts.byte();
            }
            break;
        case 4: // extra bytes on the end
            for (size_t extra = parts.number_up_to(32) + 1; extra > 0; --extra) {
                bytes.push_back(parts.byte());
            }
            break;
        default: // bytes that were never an encoding
            bytes.resize(parts.number_up_to(256));
            for (auto& byte : bytes) {
                byte = parts.byte();
            }
            break;
    }
    return bytes;
}

// Decode arenas of three sizes, each in a buffer exactly its size: too small for anything with a list, small, and the
// size every component uses (ApplicationThreadConfiguration::inbound_decode_arena_size).
class Arenas {
  public:
    Arenas() {
        for (const size_t size : {size_t{16}, size_t{256}, size_t{2 * 1024 * 1024}}) {
            // A vector made with a size allocates exactly that many bytes, so the end of the arena is the end of the allocation.
            buffers_.emplace_back(size);
        }
    }

    [[nodiscard]] size_t count() const {
        return buffers_.size();
    }

    pubsub_itc_fw::BumpAllocator arena(size_t index) {
        return pubsub_itc_fw::BumpAllocator(buffers_[index].data(), buffers_[index].size());
    }

    [[nodiscard]] size_t size(size_t index) const {
        return buffers_[index].size();
    }

  private:
    std::vector<Bytes> buffers_;
};

// Decodes @p input as a View in each arena, from a copy exactly the input's size, and checks what the decoder says.
template <typename View> void decode_and_check(const Bytes& input, Arenas& arenas, const char* message_name, int64_t case_number) {
    // A copy exactly the input's size, so that a read one byte past the end is outside the allocation. (The caller's
    // vector may have spare capacity after its end, which would hide such a read.)
    const Bytes exact_copy(input.begin(), input.end());

    for (size_t arena_index = 0; arena_index < arenas.count(); ++arena_index) {
        auto arena = arenas.arena(arena_index);
        View view{};
        size_t bytes_consumed = 0;
        size_t arena_bytes_needed = 0;
        bool decoded = false;
        try {
            decoded = app::decode(view, exact_copy.data(), exact_copy.size(), bytes_consumed, arena, arena_bytes_needed);
        } catch (const std::exception& error) {
            ADD_FAILURE() << message_name << " case " << case_number << ", arena of " << arenas.size(arena_index) << " bytes: decode threw " << error.what();
            return;
        }
        if (!decoded) {
            continue;
        }
        EXPECT_LE(bytes_consumed, input.size()) << message_name << " case " << case_number << " consumed more bytes than it was given";
        EXPECT_LE(arena.bytes_used(), arenas.size(arena_index)) << message_name << " case " << case_number << " used more arena than it had";
        // Reads every field the decoder produced. Under the address sanitizer, a field pointing outside the input or the
        // arena is reported here.
        const std::string text = app::to_string(view);
        EXPECT_FALSE(text.empty());
        static_cast<void>(app::first_invalid_field(view));
    }
}

struct MessageUnderTest {
    const char* name;
    std::function<Bytes(RandomParts&)> random_valid;
    std::function<void(const Bytes&, Arenas&, int64_t)> decode;
};

template <typename View> std::function<void(const Bytes&, Arenas&, int64_t)> decoder_for(const char* name) {
    return [name](const Bytes& input, Arenas& arenas, int64_t case_number) { decode_and_check<View>(input, arenas, name, case_number); };
}

std::vector<MessageUnderTest> messages_a_member_can_send() {
    return {
        {"NewOrderSingle", random_new_order_single, decoder_for<app::NewOrderSingleView>("NewOrderSingle")},
        {"OrderCancelRequest", random_order_cancel_request, decoder_for<app::OrderCancelRequestView>("OrderCancelRequest")},
        {"Logon", random_logon, decoder_for<app::LogonView>("Logon")},
        {"TradingSessionStatusRequest", random_trading_session_status_request,
         decoder_for<app::TradingSessionStatusRequestView>("TradingSessionStatusRequest")},
        {"Logout", random_logout, decoder_for<app::LogoutView>("Logout")},
        {"WalRecord", random_wal_record, decoder_for<app::WalRecordView>("WalRecord")},
    };
}

} // un-named namespace

TEST(DecodersRandomInputTest, ValidEncodingsOfRandomMessagesDecode) {
    // The damaged inputs are only worth something if the undamaged ones decode: otherwise every case would stop at the
    // first field and the rest of each decoder would never be reached.
    RandomParts parts(static_cast<uint64_t>(setting_from_environment("DECODER_RANDOM_INPUT_SEED", default_seed)));
    Arenas arenas;
    for (int round = 0; round < 200; ++round) {
        const Bytes order = random_new_order_single(parts);
        auto arena = arenas.arena(arenas.count() - 1);
        app::NewOrderSingleView view{};
        size_t bytes_consumed = 0;
        size_t arena_bytes_needed = 0;
        ASSERT_TRUE(app::decode(view, order.data(), order.size(), bytes_consumed, arena, arena_bytes_needed)) << "round " << round;
        EXPECT_EQ(bytes_consumed, order.size());
        parts.clear();
    }
}

TEST(DecodersRandomInputTest, DamagedInputNeverMakesADecoderMisbehave) {
    const int64_t cases = setting_from_environment("DECODER_RANDOM_INPUT_CASES", default_cases);
    RandomParts parts(static_cast<uint64_t>(setting_from_environment("DECODER_RANDOM_INPUT_SEED", default_seed)));
    Arenas arenas;
    const auto messages = messages_a_member_can_send();

    for (const auto& message : messages) {
        Bytes valid = message.random_valid(parts);
        for (int64_t case_number = 0; case_number < cases; ++case_number) {
            // A fresh valid message now and then, so that the damage falls on messages of many shapes.
            if (case_number % 50 == 0) {
                parts.clear();
                valid = message.random_valid(parts);
            }
            const Bytes input = damaged(valid, parts);
            message.decode(input, arenas, case_number);
            // The same bytes given to the decoder of another message, as when a pdu_id is damaged and a message is read
            // as the wrong type.
            messages[static_cast<size_t>(case_number) % messages.size()].decode(input, arenas, case_number);
            if (::testing::Test::HasFailure()) {
                FAIL() << message.name << ": stopped at case " << case_number << " so that the first failure can be repeated";
            }
        }
        parts.clear();
    }
}

TEST(DecodersRandomInputTest, EveryLengthOfAValidMessageCutShortIsRefusedOrDecodedWithinItsBytes) {
    RandomParts parts(static_cast<uint64_t>(setting_from_environment("DECODER_RANDOM_INPUT_SEED", default_seed)));
    Arenas arenas;
    for (const auto& message : messages_a_member_can_send()) {
        for (int round = 0; round < 20; ++round) {
            const Bytes valid = message.random_valid(parts);
            for (size_t length = 0; length < valid.size(); ++length) {
                message.decode(Bytes(valid.begin(), valid.begin() + static_cast<std::ptrdiff_t>(length)), arenas, static_cast<int64_t>(length));
            }
            parts.clear();
        }
    }
}

TEST(DecodersRandomInputTest, AListCountFarLargerThanTheMessageIsReadQuickly) {
    // An order that ends with its list of underlyings, and a count for that list of 4,294,967,295. Every field of an
    // underlying is optional, and an optional field missing because the input has ended reads as absent, so each entry
    // reads from no bytes. The decoder must stop once that is so, not read billions of empty entries.
    app::NewOrderSingle order;
    order.cl_ord_id = "HOSTILE-1";
    order.side = app::Side::Buy;
    order.symbol = "AAPL";
    order.ord_type = app::OrdType::Limit;
    order.order_qty = "100";
    Bytes bytes = encoded(order);
    ASSERT_GE(bytes.size(), 4U);
    // The order is encoded with no underlyings, so its last four bytes are that list's count.
    for (size_t index = bytes.size() - 4; index < bytes.size(); ++index) {
        bytes[index] = 0xff;
    }

    Arenas arenas;
    const auto started = std::chrono::steady_clock::now();
    decode_and_check<app::NewOrderSingleView>(bytes, arenas, "NewOrderSingle", 0);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(), 100) << "the decoders read the empty entries one by one";
}

} // namespaces
