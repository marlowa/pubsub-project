// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file KafkaStatisticsTest.cpp
 * @brief Tests of reading, from librdkafka's statistics, how many of the Kafka cluster's machines a client is connected to.
 *
 * The statistics below are cut down from what librdkafka writes, keeping its spacing and the order of each broker's fields.
 */

#include <string>

#include <gtest/gtest.h>

#include <external_messaging/KafkaStatistics.hpp>

namespace external_messaging {

namespace {

std::string broker(const std::string& name, int nodeid, const std::string& source, const std::string& state) {
    return "\"" + name + "\": { \"name\":\"" + name + "\", \"nodeid\":" + std::to_string(nodeid) + ", \"nodename\":\"" + name + "\", \"source\":\"" + source +
           "\", \"state\":\"" + state + "\", \"stateage\":1000, \"int_latency\": { \"min\":0, \"max\":0 }, \"toppars\":{ } }";
}

std::string statistics(const std::string& brokers) {
    return "{ \"name\": \"rdkafka#producer-1\", \"type\": \"producer\", \"brokers\":{ " + brokers +
           "}, \"topics\":{ }, \"cgrp\": { \"state\": \"up\", \"stateage\": 1 } }";
}

} // un-named namespace

TEST(KafkaStatisticsTest, EachMachineOfTheClusterThatIsUpCounts) {
    const std::string brokers =
        broker("kafka1:9092/1", 1, "learned", "UP") + ", " + broker("kafka2:9092/2", 2, "learned", "UP") + ", " + broker("kafka3:9092/3", 3, "learned", "INIT");
    EXPECT_EQ(count_machines_connected(statistics(brokers)), 2);
}

TEST(KafkaStatisticsTest, TheAddressGivenToStartFromIsNotAMachine) {
    const std::string brokers = broker("localhost:9092/bootstrap", -1, "configured", "UP") + ", " + broker("kafka1:9092/1", 1, "learned", "UP");
    EXPECT_EQ(count_machines_connected(statistics(brokers)), 1);
}

TEST(KafkaStatisticsTest, BrokersOfTheClientsOwnAreNotMachines) {
    const std::string brokers = broker("GroupCoordinator", 1, "logical", "UP") + ", " + broker(":0/internal", -1, "internal", "UP");
    EXPECT_EQ(count_machines_connected(statistics(brokers)), 0);
}

TEST(KafkaStatisticsTest, AMachineThatIsDownDoesNotCount) {
    EXPECT_EQ(count_machines_connected(statistics(broker("kafka1:9092/1", 1, "learned", "DOWN"))), 0);
}

TEST(KafkaStatisticsTest, StatisticsWithNoBrokerCountNone) {
    EXPECT_EQ(count_machines_connected(statistics("")), 0);
    EXPECT_EQ(count_machines_connected(""), 0);
}

} // namespaces
