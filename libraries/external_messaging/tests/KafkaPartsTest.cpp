// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file KafkaPartsTest.cpp
 * @brief Tests of what the Kafka implementation does without a Kafka. scripts/kafka_recorder_test.py tests it with one.
 */

#include <pthread.h>
#include <sched.h>
#include <sys/poll.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <librdkafka/rdkafka.h>

#include <external_messaging/BorrowedAffinity.hpp>
#include <external_messaging/KafkaAuthentication.hpp>
#include <external_messaging/KafkaConnectionConfiguration.hpp>
#include <external_messaging/KafkaDeleter.hpp>
#include <external_messaging/KafkaProperties.hpp>
#include <external_messaging/KafkaRequest.hpp>
#include <external_messaging/KafkaRequestList.hpp>
#include <external_messaging/WakeUpDescriptor.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>

namespace external_messaging {

namespace {

constexpr std::array every_authentication{KafkaAuthentication::ScramSha512, KafkaAuthentication::TlsCertificate, KafkaAuthentication::Kerberos};

KafkaConnectionConfiguration make_connection(KafkaAuthentication authentication) {
    KafkaConnectionConfiguration connection;
    connection.bootstrap_servers = {"first:9093", "second:9093"};
    connection.trusted_certificates_file = "authority.pem";
    connection.authentication = authentication;
    connection.username = "recorder";
    connection.password = "a password";
    connection.client_certificate_file = "recorder.crt";
    connection.client_key_file = "recorder.key";
    connection.kerberos_principal = "recorder@VENUE";
    connection.kerberos_keytab_file = "recorder.keytab";
    connection.kerberos_renewal_interval = std::chrono::milliseconds(60'000);
    return connection;
}

std::string value_of(const KafkaProperties& properties, const std::string& wanted) {
    const auto found = std::find_if(properties.begin(), properties.end(), [&wanted](const auto& property) { return property.first == wanted; });
    return found == properties.end() ? "not set" : found->second;
}

void expect_accepted(const KafkaProperties& properties) {
    const std::unique_ptr<rd_kafka_conf_t, KafkaDeleter> configuration(rd_kafka_conf_new());
    std::string error(512, '\0');
    for (const auto& [name, value] : properties) {
        EXPECT_EQ(rd_kafka_conf_set(configuration.get(), name.c_str(), value.c_str(), error.data(), error.size()), RD_KAFKA_CONF_OK) << error;
    }
}

// Whether the descriptor can be read now, without waiting.
bool is_readable(const WakeUpDescriptor& descriptor) {
    pollfd watched{descriptor.get(), POLLIN, 0};
    constexpr int do_not_wait = 0;
    return ::poll(&watched, 1, do_not_wait) == 1 && (static_cast<unsigned int>(watched.revents) & static_cast<unsigned int>(POLLIN)) != 0;
}

cpu_set_t affinity_of(pthread_t thread) {
    cpu_set_t cpus;
    CPU_ZERO(&cpus);
    EXPECT_EQ(pthread_getaffinity_np(thread, sizeof(cpus), &cpus), 0);
    return cpus;
}

std::unique_ptr<KafkaRequest> make_request(const std::string& topic) {
    auto request = std::make_unique<KafkaRequest>();
    request->topic = topic;
    return request;
}

} // un-named namespace

TEST(KafkaPropertiesTest, LibrdkafkaKnowsEveryPropertyAndAcceptsItsValue) {
    for (const KafkaAuthentication authentication : every_authentication) {
        expect_accepted(make_producer_properties(make_connection(authentication), "client"));
        expect_accepted(make_reader_properties(make_connection(authentication), "client"));
        expect_accepted(make_watching_properties(make_connection(authentication), "client"));
    }
}

TEST(KafkaPropertiesTest, EveryConnectionIsEncryptedAndTheServersCertificateIsChecked) {
    for (const KafkaAuthentication authentication : every_authentication) {
        const KafkaConnectionConfiguration connection = make_connection(authentication);
        for (const KafkaProperties& properties :
             {make_producer_properties(connection, "client"), make_reader_properties(connection, "client"), make_watching_properties(connection, "client")}) {
            EXPECT_EQ(value_of(properties, "security.protocol"), authentication == KafkaAuthentication::TlsCertificate ? "SSL" : "SASL_SSL");
            EXPECT_EQ(value_of(properties, "enable.ssl.certificate.verification"), "true");
            EXPECT_EQ(value_of(properties, "ssl.endpoint.identification.algorithm"), "https");
            EXPECT_EQ(value_of(properties, "bootstrap.servers"), "first:9093,second:9093");
        }
    }
}

TEST(KafkaPropertiesTest, APasswordIsGivenOnlyWhenItIsUsed) {
    const KafkaProperties properties = make_producer_properties(make_connection(KafkaAuthentication::TlsCertificate), "client");
    EXPECT_EQ(value_of(properties, "sasl.password"), "not set");
}

TEST(KafkaPropertiesTest, KerberosIsGivenThePrincipalItsKeyAndHowOftenToRenewTheTicket) {
    const KafkaProperties properties = make_producer_properties(make_connection(KafkaAuthentication::Kerberos), "client");
    EXPECT_EQ(value_of(properties, "sasl.mechanisms"), "GSSAPI");
    EXPECT_EQ(value_of(properties, "sasl.kerberos.principal"), "recorder@VENUE");
    EXPECT_EQ(value_of(properties, "sasl.kerberos.keytab"), "recorder.keytab");
    EXPECT_EQ(value_of(properties, "sasl.kerberos.min.time.before.relogin"), "60000");
    EXPECT_EQ(value_of(properties, "sasl.password"), "not set");
}

TEST(KafkaRequestListTest, RequestsAreTakenOldestFirstAndOnlyOnce) {
    KafkaRequestList list;
    list.add(make_request("first"));
    list.add(make_request("second"));
    list.add(make_request("third"));
    const std::vector<std::unique_ptr<KafkaRequest>> taken = list.take_all();
    ASSERT_EQ(taken.size(), 3U);
    EXPECT_EQ(taken[0]->topic, "first");
    EXPECT_EQ(taken[1]->topic, "second");
    EXPECT_EQ(taken[2]->topic, "third");
    EXPECT_TRUE(list.take_all().empty());
}

// LeakSanitizer fails this test if the list does not free what it holds.
TEST(KafkaRequestListTest, RequestsNeverTakenAreFreedWithTheList) {
    KafkaRequestList list;
    list.add(make_request("never taken"));
}

TEST(KafkaRequestListTest, NothingIsLostWhenOneThreadAddsWhileAnotherTakes) {
    constexpr size_t number_of_requests = 100'000;
    KafkaRequestList list;
    std::vector<int64_t> taken;
    std::atomic<bool> stop{false};
    pubsub_itc_fw::ThreadWithJoinTimeout taker([&list, &taken, &stop]() {
        bool last_time = false;
        while (!last_time) {
            last_time = stop.load(std::memory_order_acquire);
            for (const std::unique_ptr<KafkaRequest>& request : list.take_all()) {
                taken.push_back(request->producer_number);
            }
        }
    });
    for (size_t number = 0; number < number_of_requests; ++number) {
        std::unique_ptr<KafkaRequest> request = make_request("");
        request->producer_number = static_cast<int64_t>(number);
        list.add(std::move(request));
    }
    stop.store(true, std::memory_order_release);
    ASSERT_TRUE(taker.join_with_timeout(std::chrono::seconds(10)));
    ASSERT_EQ(taken.size(), number_of_requests);
    EXPECT_TRUE(std::is_sorted(taken.begin(), taken.end()));
}

TEST(WakeUpDescriptorTest, ItIsReadableAfterASignalUntilItIsCleared) {
    const WakeUpDescriptor descriptor;
    EXPECT_FALSE(is_readable(descriptor));
    descriptor.signal();
    descriptor.signal();
    EXPECT_TRUE(is_readable(descriptor));
    descriptor.clear();
    EXPECT_FALSE(is_readable(descriptor)) << "one clear did not undo every signal before it";
    descriptor.clear();
    EXPECT_FALSE(is_readable(descriptor));
    descriptor.signal();
    EXPECT_TRUE(is_readable(descriptor));
}

TEST(BorrowedAffinityTest, TheThreadRunsWhereTheLenderMayAndGoesBackAfterwards) {
    const cpu_set_t own = affinity_of(pthread_self());
    // The lender may run on one CPU only, the first this thread may run on, so that the two affinities differ wherever this thread
    // may run on more than one.
    int first_cpu = 0;
    while (CPU_ISSET(first_cpu, &own) == 0) {
        ++first_cpu;
    }
    cpu_set_t lenders{};
    CPU_ZERO(&lenders);
    CPU_SET(first_cpu, &lenders);

    std::atomic<bool> lender_ready{false};
    std::atomic<bool> lender_may_stop{false};
    std::atomic<pthread_t> lender_id{};
    pubsub_itc_fw::ThreadWithJoinTimeout lender([&]() {
        EXPECT_EQ(pthread_setaffinity_np(pthread_self(), sizeof(lenders), &lenders), 0);
        lender_id.store(pthread_self(), std::memory_order_release);
        lender_ready.store(true, std::memory_order_release);
        while (!lender_may_stop.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    while (!lender_ready.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    {
        const BorrowedAffinity borrowed(lender_id.load(std::memory_order_acquire));
        const cpu_set_t during = affinity_of(pthread_self());
        EXPECT_TRUE(CPU_EQUAL(&during, &lenders) != 0);
    }
    const cpu_set_t after = affinity_of(pthread_self());
    EXPECT_TRUE(CPU_EQUAL(&after, &own) != 0);
    lender_may_stop.store(true, std::memory_order_release);
    ASSERT_TRUE(lender.join_with_timeout(std::chrono::seconds(10)));
}

} // namespaces
