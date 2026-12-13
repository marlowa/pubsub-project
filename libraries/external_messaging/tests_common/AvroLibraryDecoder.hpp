#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <avro/Compiler.hh>
#include <avro/Decoder.hh>
#include <avro/Encoder.hh>
#include <avro/Generic.hh>
#include <avro/GenericDatum.hh>
#include <avro/Specific.hh>
#include <avro/Stream.hh>
#include <avro/ValidSchema.hh>

namespace external_messaging {

/**
 * @brief Decodes messages with Apache Avro's own C++ library and a generated schema, for tests of the generated encoder.
 *
 * It depends on nothing of the venue's except the bytes and the schema file, as a consumer outside the venue does.
 */
class AvroLibraryDecoder {
  public:
    /**
     * @param[in] schema_path The generated .avsc file. An exception is thrown if it is not a valid Avro schema.
     */
    explicit AvroLibraryDecoder(const std::string& schema_path) : schema_(avro::compileJsonSchemaFromFile(schema_path.c_str())) {}

    /**
     * @param[in] bytes One encoded message. An exception is thrown if it does not match the schema.
     * @return The message's fields.
     */
    [[nodiscard]] avro::GenericRecord decode(const std::vector<uint8_t>& bytes) const {
        return decode_datum(bytes).value<avro::GenericRecord>();
    }

    /**
     * @brief Decodes a message and encodes the result again with Avro's own encoder.
     *
     * Where the two encodings are the same, the message held nothing after its last field and nothing that Avro would
     * have written another way.
     *
     * @param[in] bytes One encoded message.
     * @return What Avro's encoder writes for the same message.
     */
    [[nodiscard]] std::vector<uint8_t> encode_again(const std::vector<uint8_t>& bytes) const {
        const avro::GenericDatum datum = decode_datum(bytes);
        const std::unique_ptr<avro::OutputStream> output = avro::memoryOutputStream();
        const avro::EncoderPtr encoder = avro::validatingEncoder(schema_, avro::binaryEncoder());
        encoder->init(*output);
        avro::encode(*encoder, datum);
        encoder->flush();
        const std::shared_ptr<std::vector<uint8_t>> encoded = avro::snapshot(*output);
        return *encoded;
    }

    /**
     * @brief The value of an optional field, or nothing when the field holds null.
     *
     * @tparam ValueType The type Avro's library holds the value in, such as std::string or int32_t.
     * @param[in] record The record that holds the field.
     * @param[in] field_name The field's name in the schema.
     */
    template <typename ValueType>
    [[nodiscard]] static std::optional<ValueType> optional_value(const avro::GenericRecord& record, const std::string& field_name) {
        const avro::GenericDatum& datum = record.field(field_name);
        if (datum.type() == avro::AVRO_NULL) {
            return std::nullopt;
        }
        return datum.value<ValueType>();
    }

  private:
    [[nodiscard]] avro::GenericDatum decode_datum(const std::vector<uint8_t>& bytes) const {
        const std::unique_ptr<avro::InputStream> input = avro::memoryInputStream(bytes.data(), bytes.size());
        const avro::DecoderPtr decoder = avro::validatingDecoder(schema_, avro::binaryDecoder());
        decoder->init(*input);
        avro::GenericDatum datum(schema_);
        avro::decode(*decoder, datum);
        return datum;
    }

    avro::ValidSchema schema_;
};

} // namespaces
