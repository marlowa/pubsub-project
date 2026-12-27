#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include <fmt/format.h>

#include <pubsub_itc_fw/SimpleSpan.hpp>

namespace fix_common {

/**
 * @file OrderTextChecks.hpp
 * @brief The check that every text field of a member's order or cancel is valid UTF-8.
 *
 * The venue publishes each order's events outside the venue in Apache Avro's format, which requires all text to be UTF-8
 * (docs/pubsub/oar_external_stream.md). A consumer may be unable to decode an event whose text is not, so a gateway refuses the
 * order or cancel instead of passing it on. Plain ASCII text is always valid UTF-8.
 */

/// A field whose text is not valid UTF-8: its name in FIX and in the binary protocol. Empty names mean there is none.
struct FieldNotUtf8 {
    std::string_view fix_name;
    std::string_view binary_name;

    [[nodiscard]] bool exists() const {
        return !fix_name.empty();
    }
};

/**
 * @brief Whether @p text is valid UTF-8, as RFC 3629 defines it.
 *
 * Refuses a character cut short, one written in more bytes than it needs, a surrogate (U+D800 to U+DFFF) and anything above
 * U+10FFFF. Empty text is valid. Text that is all ASCII, as almost all is, is checked eight bytes at a time.
 *
 * @param[in] text The text.
 * @return True if it is valid.
 */
[[nodiscard]] inline bool is_valid_utf8(std::string_view text) {
    constexpr uint64_t high_bit_of_each_byte = 0x8080'8080'8080'8080;
    const auto byte_at = [text](size_t index) { return static_cast<uint8_t>(text[index]); };
    size_t position = 0;
    while (position < text.size()) {
        if (text.size() - position >= sizeof(uint64_t)) {
            uint64_t eight_bytes = 0;
            std::memcpy(&eight_bytes, text.data() + position, sizeof(eight_bytes));
            if ((eight_bytes & high_bit_of_each_byte) == 0) {
                position += sizeof(eight_bytes);
                continue;
            }
        }
        const uint8_t first = byte_at(position);
        if (first < 0x80) {
            ++position;
            continue;
        }
        // The first byte says how many bytes follow. For some first bytes, the range allowed for the second is narrower than
        // for the rest: that is what excludes surrogates, characters above U+10FFFF and characters written too long.
        size_t bytes_after_first = 0;
        uint8_t lowest_second = 0x80;
        uint8_t highest_second = 0xBF;
        if (first >= 0xC2 && first <= 0xDF) {
            bytes_after_first = 1;
        } else if (first >= 0xE0 && first <= 0xEF) {
            bytes_after_first = 2;
            if (first == 0xE0) {
                lowest_second = 0xA0;
            } else if (first == 0xED) {
                highest_second = 0x9F;
            }
        } else if (first >= 0xF0 && first <= 0xF4) {
            bytes_after_first = 3;
            if (first == 0xF0) {
                lowest_second = 0x90;
            } else if (first == 0xF4) {
                highest_second = 0x8F;
            }
        } else {
            return false;
        }
        if (text.size() - position <= bytes_after_first) {
            return false;
        }
        const uint8_t second = byte_at(position + 1);
        if (second < lowest_second || second > highest_second) {
            return false;
        }
        for (size_t offset = 2; offset <= bytes_after_first; ++offset) {
            if ((byte_at(position + offset) & 0xC0) != 0x80) {
                return false;
            }
        }
        position += bytes_after_first + 1;
    }
    return true;
}

/**
 * @brief Finds the first text field of a new order, its groups' included, that is not valid UTF-8.
 *
 * A template, so that it checks the order the FIX gateway builds (NewOrderSingle) and the one the binary gateway decodes
 * (NewOrderSingleView) by one set of rules. Called after the checks of the fields' lengths, so the work is bounded. It leaves out
 * the quantities and prices, which each gateway has already checked are decimal numbers.
 *
 * @param[in] order The order.
 * @return The field, or an empty FieldNotUtf8.
 */
template <typename Order> [[nodiscard]] FieldNotUtf8 first_new_order_field_not_utf8(const Order& order) {
    if (!is_valid_utf8(order.cl_ord_id)) {
        return {"ClOrdID", "cl_ord_id"};
    }
    if (!is_valid_utf8(order.symbol)) {
        return {"Symbol", "symbol"};
    }
    if (!is_valid_utf8(order.security_id)) {
        return {"SecurityID", "security_id"};
    }
    if (!is_valid_utf8(order.security_id_source)) {
        return {"SecurityIDSource", "security_id_source"};
    }
    if (!is_valid_utf8(order.account)) {
        return {"Account", "account"};
    }
    if (!is_valid_utf8(order.ex_destination)) {
        return {"ExDestination", "ex_destination"};
    }
    if (!is_valid_utf8(order.exec_inst)) {
        return {"ExecInst", "exec_inst"};
    }
    if (!is_valid_utf8(order.text)) {
        return {"Text", "text"};
    }
    for (const auto& party : order.no_party_i_ds) {
        if (!is_valid_utf8(party.party_id)) {
            return {"PartyID", "party_id"};
        }
        for (const auto& sub : party.no_party_sub_i_ds) {
            if (!is_valid_utf8(sub.party_sub_id)) {
                return {"PartySubID", "party_sub_id"};
            }
        }
    }
    for (const auto& underlying : order.no_underlyings) {
        if (!is_valid_utf8(underlying.underlying_symbol)) {
            return {"UnderlyingSymbol", "underlying_symbol"};
        }
        if (!is_valid_utf8(underlying.underlying_security_id)) {
            return {"UnderlyingSecurityID", "underlying_security_id"};
        }
    }
    return {};
}

/**
 * @brief Finds the first text field of a request to cancel that is not valid UTF-8, leaving out OrderQty, as for a new order.
 *
 * @param[in] request The request.
 * @return The field, or an empty FieldNotUtf8.
 */
template <typename Cancel> [[nodiscard]] FieldNotUtf8 first_cancel_field_not_utf8(const Cancel& request) {
    if (!is_valid_utf8(request.cl_ord_id)) {
        return {"ClOrdID", "cl_ord_id"};
    }
    if (!is_valid_utf8(request.orig_cl_ord_id)) {
        return {"OrigClOrdID", "orig_cl_ord_id"};
    }
    if (!is_valid_utf8(request.symbol)) {
        return {"Symbol", "symbol"};
    }
    if (!is_valid_utf8(request.account)) {
        return {"Account", "account"};
    }
    if (!is_valid_utf8(request.text)) {
        return {"Text", "text"};
    }
    return {};
}

/**
 * @brief Writes the reason a member is given for a field that is not valid UTF-8, such as "Text is not valid UTF-8".
 *
 * @param[in]  name     The field's name in the member's protocol.
 * @param[out] buffer   Where the reason is written, cut short if it does not fit in the buffer's size.
 * @return The reason, a view of @p buffer.
 */
[[nodiscard]] inline std::string_view describe_field_not_utf8(std::string_view name, pubsub_itc_fw::SimpleSpan<char> buffer) {
    const auto written = fmt::format_to_n(buffer.data(), buffer.size(), "{} is not valid UTF-8", name);
    return std::string_view(buffer.data(), written.size < buffer.size() ? written.size : buffer.size());
}

} // namespaces
