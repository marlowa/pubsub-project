// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <avro/GenericDatum.hh>
#include <avro/Types.hh>
#include <gtest/gtest.h>

#include <external_messaging/AvroBinaryWriter.hpp>
#include <external_messaging/tests_common/AvroLibraryDecoder.hpp>

#include <every_avro_type.hpp>

namespace {

using external_messaging::AvroLibraryDecoder;

// Text that holds a zero byte and a byte that is not valid UTF-8, to show that a bytes field carries anything.
constexpr std::string_view raw_bytes("\x00\xff\x7f", 3);

every_avro_type::Inner inner_of(int32_t number) {
    every_avro_type::Inner inner;
    inner.number = number;
    inner.colour = every_avro_type::Colour::Green;
    return inner;
}

std::string text_of(const std::vector<uint8_t>& bytes) {
    return {bytes.begin(), bytes.end()};
}

std::vector<uint8_t> encoded(const every_avro_type::EveryAvroType& message) {
    std::vector<uint8_t> bytes;
    external_messaging::AvroBinaryWriter writer(bytes);
    append_avro(writer, message);
    return bytes;
}

template <typename ValueType> ValueType value_of(const avro::GenericRecord& record, const std::string& field_name) {
    return record.field(field_name).value<ValueType>();
}

std::vector<avro::GenericDatum> elements_of(const avro::GenericRecord& record, const std::string& field_name) {
    return record.field(field_name).value<avro::GenericArray>().value();
}

class GeneratedAvroEncoderTest : public ::testing::Test {
  protected:
    AvroLibraryDecoder decoder_{EVERY_AVRO_TYPE_SCHEMA};
};

TEST_F(GeneratedAvroEncoderTest, RequiredFieldsOfEveryTypeAreDecodedAsWritten) {
    every_avro_type::EveryAvroType message;
    message.tiny = std::numeric_limits<int8_t>::min();
    message.small = std::numeric_limits<int16_t>::max();
    message.medium = std::numeric_limits<int32_t>::min();
    message.large = std::numeric_limits<int64_t>::min();
    message.flag = true;
    message.time_ns = std::numeric_limits<int64_t>::max();
    message.words = "some words";
    message.raw = raw_bytes;
    message.colour = every_avro_type::Colour::Red;
    message.inner = inner_of(7);

    const std::vector<uint8_t> bytes = encoded(message);
    const avro::GenericRecord record = decoder_.decode(bytes);
    EXPECT_EQ(value_of<int32_t>(record, "tiny"), std::numeric_limits<int8_t>::min());
    EXPECT_EQ(value_of<int32_t>(record, "small"), std::numeric_limits<int16_t>::max());
    EXPECT_EQ(value_of<int32_t>(record, "medium"), std::numeric_limits<int32_t>::min());
    EXPECT_EQ(value_of<int64_t>(record, "large"), std::numeric_limits<int64_t>::min());
    EXPECT_TRUE(value_of<bool>(record, "flag"));
    EXPECT_EQ(value_of<int64_t>(record, "time_ns"), std::numeric_limits<int64_t>::max());
    EXPECT_EQ(value_of<std::string>(record, "words"), "some words");
    EXPECT_EQ(text_of(value_of<std::vector<uint8_t>>(record, "raw")), raw_bytes);
    EXPECT_EQ(value_of<avro::GenericEnum>(record, "colour").symbol(), "Red");
    const avro::GenericRecord inner = value_of<avro::GenericRecord>(record, "inner");
    EXPECT_EQ(value_of<int32_t>(inner, "number"), 7);
    EXPECT_EQ(value_of<avro::GenericEnum>(inner, "colour").symbol(), "Green");
    EXPECT_EQ(decoder_.encode_again(bytes), bytes);
}

TEST_F(GeneratedAvroEncoderTest, AbsentOptionalFieldsAreNullAndEmptyListsAreEmpty) {
    const std::vector<uint8_t> bytes = encoded(every_avro_type::EveryAvroType{});
    const avro::GenericRecord record = decoder_.decode(bytes);
    for (const char* field_name : {"maybe_tiny", "maybe_small", "maybe_medium", "maybe_large", "maybe_flag", "maybe_time_ns", "maybe_words", "maybe_raw",
                                   "maybe_colour", "maybe_inner", "maybe_list"}) {
        EXPECT_EQ(record.field(field_name).type(), avro::AVRO_NULL) << field_name;
    }
    for (const char* field_name : {"numbers", "flags", "colours", "inners", "lists_of_words"}) {
        EXPECT_TRUE(elements_of(record, field_name).empty()) << field_name;
    }
    EXPECT_EQ(decoder_.encode_again(bytes), bytes);
}

TEST_F(GeneratedAvroEncoderTest, PresentOptionalFieldsOfEveryTypeAreDecodedAsWritten) {
    every_avro_type::EveryAvroType message;
    message.maybe_tiny = int8_t{1};
    message.maybe_small = int16_t{2};
    message.maybe_medium = 3;
    message.maybe_large = 4;
    message.maybe_flag = true;
    message.maybe_time_ns = 5;
    message.maybe_words = "perhaps";
    message.maybe_raw = raw_bytes;
    message.maybe_colour = every_avro_type::Colour::Green;
    message.maybe_inner = inner_of(6);
    message.maybe_list = std::vector<std::string_view>{"only"};

    const std::vector<uint8_t> bytes = encoded(message);
    const avro::GenericRecord record = decoder_.decode(bytes);
    EXPECT_EQ(value_of<int32_t>(record, "maybe_tiny"), 1);
    EXPECT_EQ(value_of<int32_t>(record, "maybe_small"), 2);
    EXPECT_EQ(value_of<int32_t>(record, "maybe_medium"), 3);
    EXPECT_EQ(value_of<int64_t>(record, "maybe_large"), 4);
    EXPECT_TRUE(value_of<bool>(record, "maybe_flag"));
    EXPECT_EQ(value_of<int64_t>(record, "maybe_time_ns"), 5);
    EXPECT_EQ(value_of<std::string>(record, "maybe_words"), "perhaps");
    EXPECT_EQ(text_of(value_of<std::vector<uint8_t>>(record, "maybe_raw")), raw_bytes);
    EXPECT_EQ(value_of<avro::GenericEnum>(record, "maybe_colour").symbol(), "Green");
    EXPECT_EQ(value_of<int32_t>(value_of<avro::GenericRecord>(record, "maybe_inner"), "number"), 6);
    const std::vector<avro::GenericDatum> only_element = elements_of(record, "maybe_list");
    ASSERT_EQ(only_element.size(), 1U);
    EXPECT_EQ(only_element[0].value<std::string>(), "only");
    EXPECT_EQ(decoder_.encode_again(bytes), bytes);
}

// An optional list that is present and empty is different from one that is absent.
TEST_F(GeneratedAvroEncoderTest, APresentEmptyOptionalListIsAnEmptyArray) {
    every_avro_type::EveryAvroType message;
    message.maybe_list.emplace();
    const std::vector<uint8_t> bytes = encoded(message);
    const avro::GenericRecord record = decoder_.decode(bytes);
    ASSERT_EQ(record.field("maybe_list").type(), avro::AVRO_ARRAY);
    EXPECT_TRUE(elements_of(record, "maybe_list").empty());
    EXPECT_EQ(decoder_.encode_again(bytes), bytes);
}

TEST_F(GeneratedAvroEncoderTest, ListsOfEveryKindAreDecodedInOrder) {
    every_avro_type::EveryAvroType message;
    message.numbers = {-1, 0, 1};
    message.flags = {true, false};
    message.colours = {every_avro_type::Colour::Green, every_avro_type::Colour::Red};
    message.inners = {inner_of(10), inner_of(20)};
    message.lists_of_words = {{"a", "b"}, {}, {"c"}};

    const std::vector<uint8_t> bytes = encoded(message);
    const avro::GenericRecord record = decoder_.decode(bytes);

    const std::vector<avro::GenericDatum> numbers = elements_of(record, "numbers");
    ASSERT_EQ(numbers.size(), 3U);
    EXPECT_EQ(numbers[0].value<int64_t>(), -1);
    EXPECT_EQ(numbers[1].value<int64_t>(), 0);
    EXPECT_EQ(numbers[2].value<int64_t>(), 1);

    const std::vector<avro::GenericDatum> flags = elements_of(record, "flags");
    ASSERT_EQ(flags.size(), 2U);
    EXPECT_TRUE(flags[0].value<bool>());
    EXPECT_FALSE(flags[1].value<bool>());

    const std::vector<avro::GenericDatum> colours = elements_of(record, "colours");
    ASSERT_EQ(colours.size(), 2U);
    EXPECT_EQ(colours[0].value<avro::GenericEnum>().symbol(), "Green");
    EXPECT_EQ(colours[1].value<avro::GenericEnum>().symbol(), "Red");

    const std::vector<avro::GenericDatum> inners = elements_of(record, "inners");
    ASSERT_EQ(inners.size(), 2U);
    EXPECT_EQ(value_of<int32_t>(inners[0].value<avro::GenericRecord>(), "number"), 10);
    EXPECT_EQ(value_of<int32_t>(inners[1].value<avro::GenericRecord>(), "number"), 20);

    std::vector<std::vector<std::string>> lists_of_words;
    for (const avro::GenericDatum& list : elements_of(record, "lists_of_words")) {
        std::vector<std::string>& words = lists_of_words.emplace_back();
        for (const avro::GenericDatum& word : list.value<avro::GenericArray>().value()) {
            words.push_back(word.value<std::string>());
        }
    }
    EXPECT_EQ(lists_of_words, (std::vector<std::vector<std::string>>{{"a", "b"}, {}, {"c"}}));
    EXPECT_EQ(decoder_.encode_again(bytes), bytes);
}

} // namespaces
