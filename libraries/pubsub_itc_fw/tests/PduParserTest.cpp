// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// Unit tests for PduParser error paths not covered by PduFramerParserTest.cpp:
//
//   ZeroLengthPayload        -- byte_count = 0 in header -> error before allocation
//   OversizedPayload         -- byte_count > slab_size() -> error before allocation
//   DisconnectDuringPayload  -- valid header then peer disconnect -> handler called
//   ReadErrorDuringPayload   -- valid header then socket error -> slab freed, error returned
//   EagainDuringPayload      -- valid header then EAGAIN -> {true,""}, PDU dispatched on next call
//   ReadErrorDuringHeader    -- socket error while reading header bytes -> {false, error}

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <arpa/inet.h> // IWYU pragma: keep
#include <gtest/gtest.h>
#include <netinet/in.h>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/ByteStreamInterface.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/EventType.hpp>
#include <pubsub_itc_fw/ExpandableSlabAllocator.hpp>
#include <pubsub_itc_fw/InetAddress.hpp>
#include <pubsub_itc_fw/PduHeader.hpp>
#include <pubsub_itc_fw/PduParser.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>

#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>

using pubsub_itc_fw::tests_common::LoggerWithSink;
namespace pubsub_itc_fw {

// Stream stub: pending bytes are delivered first; once exhausted,
// recv_disconnect fires next, then recv_error_code, then EAGAIN.
// This ordering lets tests inject errors at the payload phase
// by queuing header bytes first and then setting recv_error_code.

class PduParserTestStream : public ByteStreamInterface {
  public:
    std::deque<uint8_t> receive_bytes;
    bool recv_disconnect{false};
    int recv_error_code{0};
    std::string recv_error_message;

    void feed_header_only(int16_t pdu_id, int8_t version, uint32_t payload_size) {
        PduHeader header{};
        header.byte_count = htonl(payload_size);
        header.pdu_id = htons(static_cast<uint16_t>(pdu_id));
        header.version = version;
        header.filler_a = 0;
        header.seq_no = 0;
        header.canary = htonl(pdu_canary_value);
        header.filler_b = 0;
        const auto* b = reinterpret_cast<const uint8_t*>(&header);
        for (size_t i = 0; i < sizeof(PduHeader); ++i) {
            receive_bytes.push_back(b[i]);
        }
    }

    void feed_message(int16_t pdu_id, const std::vector<uint8_t>& payload) {
        feed_header_only(pdu_id, 1, static_cast<uint32_t>(payload.size()));
        for (const uint8_t b : payload) {
            receive_bytes.push_back(b);
        }
    }

    [[nodiscard]] std::tuple<int, std::string> receive(SimpleSpan<uint8_t> buffer) override {
        if (!receive_bytes.empty()) {
            const size_t n = std::min(buffer.size(), receive_bytes.size());
            for (size_t i = 0; i < n; ++i) {
                buffer.data()[i] = receive_bytes.front();
                receive_bytes.pop_front();
            }
            return {static_cast<int>(n), ""};
        }
        if (recv_disconnect) {
            recv_disconnect = false;
            return {0, ""};
        }
        if (recv_error_code != 0) {
            const int code = recv_error_code;
            std::string message = std::move(recv_error_message);
            recv_error_code = 0;
            return {code, std::move(message)};
        }
        return {-EAGAIN, ""};
    }

    [[nodiscard]] std::tuple<int, std::string> send(SimpleSpan<const uint8_t> data) override {
        return {static_cast<int>(data.size()), ""};
    }

    void close() override {}

    [[nodiscard]] std::tuple<std::unique_ptr<InetAddress>, std::string> get_peer_address() const override {
        return {nullptr, "stub"};
    }
};

// Minimal ApplicationThread for PduParser tests

class PduParserTestThread : public ApplicationThread {
  public:
    PduParserTestThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor)
        : ApplicationThread(token, logger, reactor, "PduParserTestThread", ThreadID{3}, make_queue_config(), make_allocator_config(),
                            ApplicationThreadConfiguration{}) {}

    void on_itc_message([[maybe_unused]] const EventMessage& message) override {}

  private:
    static QueueConfiguration make_queue_config() {
        QueueConfiguration configuration{};
        configuration.low_watermark = 1;
        configuration.high_watermark = 64;
        return configuration;
    }

    static AllocatorConfiguration make_allocator_config() {
        AllocatorConfiguration configuration{};
        configuration.pool_name = "PduParserTestPool";
        configuration.objects_per_pool = 64;
        configuration.initial_pools = 1;
        return configuration;
    }
};

// Test fixture

class PduParserErrorTest : public ::testing::Test {
  protected:
    void SetUp() override {
        logger_ = std::make_unique<LoggerWithSink>();
        reactor_ = std::make_unique<Reactor>(ReactorConfiguration{}, registry_, logger_->logger);
        thread_ = ApplicationThread::create<PduParserTestThread>(logger_->logger, *reactor_);
    }

    std::unique_ptr<LoggerWithSink> logger_;
    ServiceRegistry registry_;
    std::unique_ptr<Reactor> reactor_;
    std::shared_ptr<PduParserTestThread> thread_;
    PduParserTestStream stream_;
    ExpandableSlabAllocator slab_{4096};
};

// Tests

TEST_F(PduParserErrorTest, ZeroLengthPayloadReturnsError) {
    PduParser parser(stream_, *thread_, slab_, logger_->logger, nullptr, ConnectionID{});
    stream_.feed_header_only(10, 1, 0); // byte_count = 0

    auto [ok, error] = parser.receive();

    EXPECT_FALSE(ok);
    EXPECT_NE(error.find("zero-length"), std::string::npos);
    EXPECT_TRUE(thread_->get_queue().empty());
}

TEST_F(PduParserErrorTest, OversizedPayloadReturnsError) {
    ExpandableSlabAllocator small_slab{64};
    PduParser parser(stream_, *thread_, small_slab, logger_->logger, nullptr, ConnectionID{});
    stream_.feed_header_only(10, 1, 65); // one byte over slab_size()

    auto [ok, error] = parser.receive();

    EXPECT_FALSE(ok);
    EXPECT_NE(error.find("exceeds"), std::string::npos);
    EXPECT_TRUE(thread_->get_queue().empty());
}

TEST_F(PduParserErrorTest, PayloadLargerThanTheLargestMessageReturnsError) {
    // The slab could hold it; the largest message this process accepts is what refuses it.
    const size_t over_the_limit = thread_->largest_message_bytes() + 1;
    ExpandableSlabAllocator large_slab{over_the_limit * 2};
    PduParser parser(stream_, *thread_, large_slab, logger_->logger, nullptr, ConnectionID{});
    stream_.feed_header_only(10, 1, static_cast<uint32_t>(over_the_limit));

    auto [ok, error] = parser.receive();

    EXPECT_FALSE(ok);
    EXPECT_NE(error.find("largest_message_bytes"), std::string::npos) << error;
    EXPECT_TRUE(thread_->get_queue().empty());
}

TEST_F(PduParserErrorTest, RandomFramesNeverMakeTheParserMisbehave) {
    // A member's binary connection is read by this parser, so its headers are whatever the member sends. Each case is a
    // run of frames, each either valid, a header with random fields under a valid or random canary, or bytes that were
    // never a frame. The parser must not throw; it either reads every frame or stops with an error; and it delivers no
    // more messages than there were valid frames before the first damaged one. The seed is fixed so that a failure can
    // be repeated.
    std::mt19937_64 generator(20'261'210); // NOLINT(cert-msc32-c,cert-msc51-cpp) -- a fixed seed, so that a failure repeats exactly
    auto number_up_to = [&generator](uint64_t largest) { return std::uniform_int_distribution<uint64_t>(0, largest)(generator); };

    for (int case_number = 0; case_number < 2000; ++case_number) {
        PduParserTestStream stream;
        size_t valid_frames_before_damage = 0;
        bool damaged = false;
        for (uint64_t frame = number_up_to(3) + 1; frame > 0; --frame) {
            const uint64_t kind = number_up_to(3);
            if (kind == 0) {
                std::vector<uint8_t> payload(number_up_to(64) + 1);
                for (auto& byte : payload) {
                    byte = static_cast<uint8_t>(number_up_to(255));
                }
                stream.feed_message(static_cast<int16_t>(number_up_to(2000)), payload);
                valid_frames_before_damage += damaged ? 0 : 1;
                continue;
            }
            damaged = true;
            if (kind == 1) {
                PduHeader header{};
                header.byte_count = static_cast<uint32_t>(generator());
                header.pdu_id = static_cast<int16_t>(generator());
                header.version = static_cast<int8_t>(generator());
                header.seq_no = static_cast<int64_t>(generator());
                header.canary = number_up_to(1) == 0 ? htonl(pdu_canary_value) : static_cast<uint32_t>(generator());
                const auto* bytes = reinterpret_cast<const uint8_t*>(&header);
                for (size_t index = 0; index < sizeof(PduHeader); ++index) {
                    stream.receive_bytes.push_back(bytes[index]);
                }
            }
            for (uint64_t extra = number_up_to(40); extra > 0; --extra) {
                stream.receive_bytes.push_back(static_cast<uint8_t>(number_up_to(255)));
            }
        }

        PduParser parser(stream, *thread_, slab_, logger_->logger, nullptr, ConnectionID{});
        size_t delivered = 0;
        for (int attempt = 0; attempt < 100 && !stream.receive_bytes.empty(); ++attempt) {
            bool ok = false;
            try {
                std::tie(ok, std::ignore) = parser.receive();
            } catch (const std::exception& error) {
                FAIL() << "case " << case_number << ": receive threw " << error.what();
            }
            while (auto message = thread_->get_queue().dequeue()) {
                ++delivered;
                // The parser allocated from the test's own slab, so the payload goes back to it.
                // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) -- the message only reads its payload; the allocator that owns the memory takes it back
                slab_.deallocate(message->slab_id(), const_cast<uint8_t*>(message->payload()));
            }
            if (!ok) {
                break;
            }
        }
        while (auto message = thread_->get_queue().dequeue()) {
            ++delivered;
            // The parser allocated from the test's own slab, so the payload goes back to it.
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) -- the message only reads its payload; the allocator that owns the memory takes it back
            slab_.deallocate(message->slab_id(), const_cast<uint8_t*>(message->payload()));
        }
        if (!damaged) {
            EXPECT_EQ(delivered, valid_frames_before_damage) << "case " << case_number;
        }
        // A damaged header can still describe a frame that happens to be readable, so after damage only an upper bound
        // holds: no more frames than the bytes could contain.
        EXPECT_LE(delivered, valid_frames_before_damage + 4) << "case " << case_number;
        if (HasFailure()) {
            FAIL() << "stopped at case " << case_number << " so that the first failure can be repeated";
        }
    }
}

TEST_F(PduParserErrorTest, DisconnectDuringPayloadCallsHandlerAndReturnsFalse) {
    bool disconnected = false;
    PduParser parser(stream_, *thread_, slab_, logger_->logger, [&disconnected]() { disconnected = true; }, ConnectionID{});

    stream_.feed_header_only(10, 1, 4); // valid 4-byte payload header
    stream_.recv_disconnect = true;     // disconnect fires when payload bytes are requested

    auto [ok, error] = parser.receive();

    EXPECT_FALSE(ok);
    EXPECT_TRUE(error.empty()); // graceful disconnect: no error string
    EXPECT_TRUE(disconnected);
    EXPECT_TRUE(thread_->get_queue().empty());
}

TEST_F(PduParserErrorTest, ReadErrorDuringPayloadReturnsFalse) {
    PduParser parser(stream_, *thread_, slab_, logger_->logger, nullptr, ConnectionID{});

    stream_.feed_header_only(10, 1, 4);
    stream_.recv_error_code = -ECONNRESET;
    stream_.recv_error_message = "simulated reset during payload";

    auto [ok, error] = parser.receive();

    EXPECT_FALSE(ok);
    EXPECT_FALSE(error.empty());
    EXPECT_TRUE(thread_->get_queue().empty());
}

TEST_F(PduParserErrorTest, EagainDuringPayloadResumesOnNextCall) {
    PduParser parser(stream_, *thread_, slab_, logger_->logger, nullptr, ConnectionID{});

    const uint8_t payload[] = {0xAA, 0xBB, 0xCC, 0xDD};

    // First call: header present, no payload yet -> EAGAIN during payload read -> {true, ""}
    stream_.feed_header_only(10, 1, sizeof(payload));

    auto [ok1, error1] = parser.receive();
    EXPECT_TRUE(ok1);
    EXPECT_TRUE(error1.empty());
    EXPECT_TRUE(thread_->get_queue().empty());

    // Second call: payload arrives -> complete frame dispatched -> {true, ""}
    for (const uint8_t b : payload) {
        stream_.receive_bytes.push_back(b);
    }

    auto [ok2, error2] = parser.receive();
    EXPECT_TRUE(ok2);
    EXPECT_TRUE(error2.empty());

    auto message = thread_->get_queue().dequeue();
    if (!message.has_value()) {
        FAIL() << "message has no value";
    }
    EXPECT_EQ(message->type().as_tag(), EventType::FrameworkPdu);
    EXPECT_EQ(message->payload_size(), static_cast<int>(sizeof(payload)));
    EXPECT_EQ(std::memcmp(message->payload(), payload, sizeof(payload)), 0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) -- the message only reads its payload; the allocator that owns the memory takes it back
    slab_.deallocate(message->slab_id(), const_cast<uint8_t*>(message->payload()));
}

// TCP may deliver a header in more than one piece. Each piece must go after the bytes already held, so the header is
// whole when its last byte arrives.
TEST_F(PduParserErrorTest, AHeaderThatArrivesInTwoPiecesIsPutTogether) {
    PduParser parser(stream_, *thread_, slab_, logger_->logger, nullptr, ConnectionID{});
    const std::vector<uint8_t> payload{0x11, 0x22, 0x33};
    PduParserTestStream whole;
    whole.feed_message(10, payload);
    const std::vector<uint8_t> frame(whole.receive_bytes.begin(), whole.receive_bytes.end());
    constexpr size_t first_piece = 10;

    stream_.receive_bytes.assign(frame.begin(), frame.begin() + first_piece);
    auto [ok1, error1] = parser.receive();
    EXPECT_TRUE(ok1) << error1;
    EXPECT_TRUE(thread_->get_queue().empty()) << "nothing is dispatched before the header is whole";

    stream_.receive_bytes.assign(frame.begin() + first_piece, frame.end());
    auto [ok2, error2] = parser.receive();
    EXPECT_TRUE(ok2) << error2;

    auto message = thread_->get_queue().dequeue();
    if (!message.has_value()) {
        FAIL() << "the message was not dispatched once the rest of its header and its payload arrived";
    }
    EXPECT_EQ(message->payload_size(), static_cast<int>(payload.size()));
    EXPECT_EQ(std::memcmp(message->payload(), payload.data(), payload.size()), 0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) -- the message only reads its payload; the allocator that owns the memory takes it back
    slab_.deallocate(message->slab_id(), const_cast<uint8_t*>(message->payload()));
}

TEST_F(PduParserErrorTest, ReadErrorDuringHeaderReturnsError) {
    PduParser parser(stream_, *thread_, slab_, logger_->logger, nullptr, ConnectionID{});

    // No bytes queued -- error fires immediately on first header read.
    stream_.recv_error_code = -ECONNRESET;
    stream_.recv_error_message = "simulated reset during header";

    auto [ok, error] = parser.receive();

    EXPECT_FALSE(ok);
    EXPECT_FALSE(error.empty());
    EXPECT_TRUE(thread_->get_queue().empty());
}

// BUG-0238: one call dispatches no more than messages_per_receive complete messages and leaves the rest in the stream,
// so that a peer keeping the socket full cannot hold the reactor in one call.
TEST_F(PduParserErrorTest, OneCallDispatchesNoMoreThanTheBoundAndLeavesTheRestToBeRead) {
    PduParser parser(stream_, *thread_, slab_, logger_->logger, nullptr, ConnectionID{});
    const std::vector<uint8_t> payload{0x01, 0x02, 0x03, 0x04};
    constexpr int fed = 100;
    for (int index = 0; index < fed; ++index) {
        stream_.feed_message(10, payload);
    }
    const size_t one_message = sizeof(PduHeader) + payload.size();

    const auto drain = [this]() {
        int taken = 0;
        while (auto message = thread_->get_queue().dequeue()) {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) -- the message only reads its payload; the allocator that owns the memory takes it back
            slab_.deallocate(message->slab_id(), const_cast<uint8_t*>(message->payload()));
            ++taken;
        }
        return taken;
    };

    auto [ok1, error1] = parser.receive();
    EXPECT_TRUE(ok1) << error1;
    EXPECT_EQ(drain(), PduParser::messages_per_receive);
    EXPECT_EQ(stream_.receive_bytes.size(), static_cast<size_t>(fed - PduParser::messages_per_receive) * one_message)
        << "the messages after the bound were read from the stream";

    auto [ok2, error2] = parser.receive();
    EXPECT_TRUE(ok2) << error2;
    EXPECT_EQ(drain(), fed - PduParser::messages_per_receive);
    EXPECT_TRUE(stream_.receive_bytes.empty());
}

} // namespaces
