#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint> // IWYU pragma: keep
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/MetricsConfiguration.hpp>
#include <pubsub_itc_fw/TestEventsConfiguration.hpp>
#include <pubsub_itc_fw/WallClock.hpp>

namespace sequencer {

/**
 * @brief Configuration for the sequencer application.
 *
 * The sequencer accepts inbound PDU connections from gateways, stamps a
 * monotonically increasing sequence number onto each PDU, wraps it in a
 * SequencedMessage envelope, and forwards it to the matching engine.
 * The ME sends ExecutionReport PDUs back to the sequencer, which forwards
 * them to the originating gateway. Only the leader forwards; the follower
 * receives but discards, staying in sync so that failover is gap-free.
 *
 * HA: primary and secondary instances are managed by the arbiter pool
 * (arbiter-primary, arbiter-secondary, witness). Each sequencer connects
 * to both arbiter instances. The arbiter makes authoritative leadership
 * decisions; the witness resolves ties within the arbiter pair itself.
 *
 * See pubsub_itc_fw_topology.puml for the authoritative topology.
 */
struct SequencerConfiguration {
    // Inbound -- gateway order PDUs

    /** @brief Host address on which the sequencer listens for gateway PDUs. */
    std::string listen_host{"127.0.0.1"};

    /** @brief TCP port on which the sequencer listens for gateway PDUs. */
    uint16_t listen_port{7001};

    // Inbound -- ExecutionReport PDUs from the matching engine

    /** @brief Host address on which the sequencer listens for ER PDUs from the ME. */
    std::string execution_report_listen_host{"127.0.0.1"};

    /** @brief TCP port on which the sequencer listens for ER PDUs from the ME. */
    uint16_t execution_report_listen_port{7021};

    // Outbound -- gateway ER forwarding
    //
    // A venue runs more than one gateway: the ASCII FIX one and the binary one speak
    // different client protocols into the same book, and each may run as several
    // instances for availability. The sequencer dials every configured endpoint and
    // routes each ER back to the one the order came from.
    //
    // A session connection id is only unique within a single gateway process, so it is
    // the triple (protocol, instance, connection) that identifies a session venue-wide.
    // This collection supplies the first two: protocol says which wire format the report
    // is encoded in, instance says which process to send it to.
    //
    // See docs/availability/gateway_ha.md.

    /** @brief One gateway process the sequencer delivers execution reports to. */
    struct GatewayEndpoint {
        /** @brief Which client protocol, from gateway_ids: fix_order_gateway or binary_order_gateway. */
        int16_t protocol{1};

        /** @brief Which instance of that protocol, numbered from 1 within the protocol. */
        int16_t instance{1};

        /** @brief Host address of this gateway's ER inbound listener. */
        std::string host{"127.0.0.1"};

        /** @brief TCP port of this gateway's ER inbound listener. */
        uint16_t port{7010};

        /**
         * @brief Reactor service name for this endpoint, e.g. "gateway_1_2".
         *
         * Unique per (protocol, instance) so the two axes cannot alias: instance 1 of the
         * FIX gateway and instance 1 of the binary gateway are different processes.
         */
        [[nodiscard]] std::string service_name() const {
            return "gateway_" + std::to_string(protocol) + "_" + std::to_string(instance);
        }
        // The longest name this can make, with both numbers at their longest, must fit in a ConnectionID (BUG-0270).
        static_assert(std::string_view("gateway_").size() + std::numeric_limits<decltype(protocol)>::digits10 + 2 + 1 +
                              std::numeric_limits<decltype(instance)>::digits10 + 2 <=
                          pubsub_itc_fw::max_service_name_length,
                      "the longest gateway service name must fit in a ConnectionID");
    };

    /**
     * @brief Every gateway process to deliver execution reports to.
     *
     * Replaces the earlier scalar gateway_host/gateway_port pair and the
     * binary_order_gateway_enabled flag: a gateway that is not deployed simply has no entry,
     * which says the same thing without a separate switch.
     */
    std::vector<GatewayEndpoint> gateway_endpoints{};

    // Outbound -- matching engine order forwarding
    //
    // The sequencer connects outbound to the ME's order listener and
    // forwards sequenced order PDUs over that connection.

    /** @brief Host address of the matching engine order inbound listener. */
    std::string matching_engine_host{"127.0.0.1"};

    /** @brief TCP port of the matching engine order inbound listener. */
    uint16_t matching_engine_port{7020};

    /**
     * @brief Host address of the ME-secondary order inbound listener.
     *
     * Only used when ha_enabled=true. The sequencer keeps a pre-warmed standby
     * connection to ME-secondary. On ME failover the secondary sends a
     * WalFollowRequest over this connection; the sequencer replays the WAL
     * catch-up and then promotes the standby to the active ME order connection.
     */
    std::string matching_engine_secondary_host{"127.0.0.1"};

    /** @brief TCP port of the ME-secondary order inbound listener (ha_enabled only). */
    uint16_t matching_engine_secondary_port{7023};

    // HA -- leader-follower via arbiter pool

    /** @brief Unique integer identifier for this sequencer instance. Lowest wins. */
    int32_t instance_id{1};
    /// Which instance of its pair this is, "primary" or "secondary", from `[ha] role`, read whether or not high
    /// availability is on: with it off, the secondary refuses to start (R-0163, BUG-0061).
    std::string ha_role{"primary"};

    /// The trading day this sequencer is started for, as the number yyyymmdd, from its --trading-day argument, not from
    /// the configuration file. It answers a request to start a trading day only for this day (docs/venue/trading_day_plan.md).
    int32_t trading_day{0};

    /** @brief Host address of the primary arbiter's component listener. */
    std::string arbiter_primary_host{"127.0.0.1"};

    /** @brief TCP port of the primary arbiter's component listener. */
    uint16_t arbiter_primary_port{7200};

    /** @brief Host address of the secondary arbiter's component listener. */
    std::string arbiter_secondary_host{"127.0.0.1"};

    /** @brief TCP port of the secondary arbiter's component listener. */
    uint16_t arbiter_secondary_port{7201};

    /**
     * @brief The timings of the leases that decide which sequencer leads. Only applies when ha_enabled=true.
     *
     * Expanded from the environment's [shared] section, because every voter and every instance
     * holding a lease must use the same values. See pubsub_itc_fw/LeaseTiming.hpp.
     */
    pubsub_itc_fw::LeaseTiming lease{};

    /**
     * @brief The most new orders the venue takes in one trading day: its daily capacity for new orders.
     *
     * The record of command identifiers holds an entry for each new order and one for its first cancel, so it is
     * reserved for twice this many (record_entries()). 24 bytes a slot, in a table whose size is a power of two never
     * more than 90% full: 30 million reserves 1.5 GiB, 200 million 12 GiB. See pubsub_itc_fw::LoggedCommandIdentifiers
     * and docs/availability/the_record_of_commands_never_stops_trading.md, section 4.
     */
    int64_t most_new_orders_in_a_day{0};

    /// The share of a firm whose own is not set: the most new orders its comp ids together may place in one trading day.
    int64_t default_firm_new_orders_in_a_day{0};

    /// The most orders the matching engine can hold resting at once, its order_book_region_capacity: the room the record
    /// keeps for one cancel of each (docs/availability/the_record_of_commands_never_stops_trading.md, section 6).
    int64_t open_orders_capacity{0};

    /// The file of each firm's share and each comp id's firm, written by db/export_credentials.py.
    std::string firm_shares_file;

    /// The entries the record of command identifiers is reserved for: one for each new order and one for its cancel.
    [[nodiscard]] size_t record_entries() const {
        return static_cast<size_t>(most_new_orders_in_a_day) * 2;
    }

    /**
     * @brief How many orders the leader holds at most while waiting for the follower's acknowledgement
     * or a voter's confirmation. Orders that arrive with the storage full wait in the WAL instead, and
     * are sent to the matching engine from there when they are released, by the reading thread. When
     * the storage is full the follower is treated as too far behind and the leader runs as if alone. At
     * the highest rate measured on this venue, about 115,000 orders a second with both sequencers and
     * both matching engines (perf_run.py, 21 December 2026), 16,384 is about 140 milliseconds of orders,
     * still beyond the replicated WAL's acknowledgement timeout of 100 milliseconds, so in practice the
     * timeout is what notices a follower that has stopped, and this only bounds the storage. Each slot
     * holds the envelope and a pointer, so 16,384 slots are a few megabytes, allocated once when the
     * sequencer starts. Read only when ha_enabled=true; otherwise 16,384.
     */
    size_t orders_held_at_most{16'384};

    // HA mode -- when false, the sequencer starts as leader immediately
    // with no peer election. Set to true only when running a paired
    // primary + secondary deployment.

    /**
     * @brief Enable leader-follower HA. When false (default), the sequencer
     * starts as leader immediately and skips all peer/election machinery.
     * When true, the peer election protocol runs and a secondary sequencer
     * is expected.
     */
    bool ha_enabled{false};

    // Peer -- the other sequencer of the pair
    //
    // Each sequencer binds a dedicated listener for peer PDUs and connects
    // outbound to the other sequencer's peer listener. Primary listens on
    // 7003 and connects to 7004; secondary listens on 7004 and connects to
    // 7003. The peer link carries the lease requests that decide which
    // sequencer leads, and the write-ahead log records the leader replicates.

    /** @brief Host address on which the peer PDU listener binds. */
    std::string peer_listen_host{"127.0.0.1"};

    /** @brief TCP port on which the peer PDU listener binds (7003 primary, 7004 secondary). */
    uint16_t peer_listen_port{7003};

    /** @brief Host address of the peer sequencer's peer listener. */
    std::string peer_host{"127.0.0.1"};

    /** @brief TCP port of the peer sequencer's peer listener (7004 primary, 7003 secondary). */
    uint16_t peer_port{7004};

    // WAL -- mmap'd on-disk write-ahead log

    /**
     * @brief Directory in which WAL segment files are created. Required in the configuration file;
     *        there is no default, because any default would be a guess at a machine-wide location.
     */
    std::string wal_directory;

    /** @brief Pre-allocation size of each WAL segment file in bytes. */
    size_t wal_segment_size{4 * 1024 * 1024};
    /// How many segments the WAL's helper keeps ready ahead of the one being written, from the required
    /// `[wal] segments_kept_ready` (docs/durability/keeping_segments_ready.md).
    size_t wal_segments_kept_ready{4};
    /// How often the WAL is synced to disk while this instance leads and commits orders without waiting for its follower,
    /// when the leader's machine holds the only copy of the records the follower lacks, from the required
    /// `[wal] sync_interval_while_without_follower_milliseconds` (docs/bug_list.md, BUG-0135).
    std::chrono::milliseconds wal_sync_interval_without_follower{1000};

    /**
     * @brief How many records, and how many bytes of records, the leader keeps in memory from when it writes
     *        each one until it has sent it to the matching engine publishers, so that it sends them the copy
     *        and does not read the record back from the WAL (docs/availability/publishers_sent_from_memory.md).
     *
     * A record that arrives with either limit reached is read back from the WAL when it is sent, as is
     * every record when either limit is zero. Records are at most about 400 bytes, so 16 MiB holds the
     * 32,768 records allowed, which is every order the storage for held orders can hold with one execution
     * report each. Allocated once when the sequencer starts.
     */
    size_t records_kept_for_publishers{32'768};
    size_t bytes_kept_for_publishers{16 * 1024 * 1024};

    /** @brief How often the WAL's gauge is published and the room on its disk judged, in seconds. */
    int32_t check_interval_seconds{30};

    /** @brief What one command adds to the WAL on average, in bytes, measured; the start-up check of the disk's room uses it. */
    int64_t wal_bytes_for_each_command{0};

    /**
     * @brief Whether a matching engine catching up is told to send every report again, rather than only those of the
     *        commands after the last one the WAL holds every report of. `[catch_up] send_every_report`.
     *
     * False in every environment: the reports the WAL holds reach their members through the sequencers, and sending
     * them again flooded the leading sequencer (docs/availability/far_back_catch_up.md, section 2). True only for the
     * check in ha_test.py that runs both engines on a copy of a scenario's WAL, which compares every report each sends
     * with a replay (section 2.6).
     */
    bool send_every_report{false};

    /**
     * @brief The longest the venue recovers by itself while no matching engine can trade.
     *        `[recovery] automatic_recovery_limit_seconds`.
     *
     * While this instance leads and no engine is routed to, it measures how long that has lasted and how long the
     * catch-up under way will still take, and when the two together pass this, it halts trading with a TechnicalEvent
     * and tells the gateways to refuse orders with the reason (RecoveryLimitRule). Both instances of the pair must have
     * the same figure (docs/availability/far_back_catch_up.md, section 5).
     */
    int32_t automatic_recovery_limit_seconds{10};

    /**
     * @brief The longest orders are held while no matching engine leads. `[recovery] orders_held_at_most_seconds`.
     *
     * While no engine leads, the leading sequencer holds every order it writes, and releases them to the engine that
     * next leads. Once no engine has led for this long, it tells the gateways to refuse new orders until one leads; the
     * orders already held stay held. Both instances of the pair must have the same figure
     * (docs/availability/voided_commands.md, section 5.2).
     */
    int32_t orders_held_at_most_seconds{5};

    /**
     * @brief How long the leading matching engine may go without progress, while it has work, before this instance,
     *        leading, judges that it has stopped working. `[recovery] engine_stall_limit_seconds`.
     *
     * The leading sequencer asks the engine orders are routed to for its position once a second, and judges it with
     * StalledEngineRule. The loader requires at least two query intervals, so that one late answer cannot make an engine
     * look stopped, and no more than orders_held_at_most_seconds less one query interval, so that a member waits no longer
     * for the venue to act on a stopped engine than it may wait for any change of engine leader. Both instances of the
     * pair must have the same figure (docs/availability/a_matching_engine_that_stops_working.md, section 4.4).
     */
    int32_t engine_stall_limit_seconds{3};

    /**
     * @brief How long every gateway instance of one protocol may be down before this instance, leading, tells an operator.
     *        `[recovery] gateway_outage_alarm_after_seconds`.
     *
     * Longer than an instance takes to be started again, and than the gateways take to connect to a sequencer that has just taken
     * the lead, so that neither raises the alarm (GatewayOutageRule).
     */
    int32_t gateway_outage_alarm_after_seconds{10};

    /**
     * @brief The most orders one CancelSessionOrders command cancels. `[cancel_on_disconnect] orders_per_command`.
     *
     * A session with more has them cancelled by several commands, and other members' commands are applied between them. They wait
     * while a command is applied and its reports are written, so a larger number makes them wait longer, and a smaller one makes
     * the whole cancel take longer, because each command is written only once the WAL holds the reports of the one before.
     */
    int32_t cancel_on_disconnect_orders_per_command{100};

    /**
     * @brief How many matching engine publishers the leading sequencer waits for at the end of day.
     *        `[end_of_day] publishers`.
     *
     * After the end-of-day begin, the leading sequencer writes the end-of-day end only once this many publishers have
     * said their copy of the WAL holds every record up to the begin, or once longest_wait_for_copies_seconds has passed
     * (docs/venue/start_and_end_of_day.md, section 4.2, decision 3). deploy.py fills it in by counting the publishers the
     * environment starts, so that it cannot disagree with them; it is zero in an environment that runs none.
     */
    int32_t end_of_day_publishers{0};

    /**
     * @brief The longest the leading sequencer waits, after the end-of-day begin, for the follower sequencer and the
     *        publishers to hold every record up to it. `[end_of_day] longest_wait_for_copies_seconds`.
     *
     * Once it has passed, the end-of-day end is written with a copy still incomplete, and that is logged at Warning
     * (section 4.2, decision 4, cases 4 and 5). Counted from when this instance, leading, first finds the venue in the
     * end-of-day begin, so a new leader waits the whole time again. Both instances of the pair must have the same figure.
     */
    int32_t end_of_day_longest_wait_for_copies_seconds{600};

    /// The file of this instance's last trading state, which outlives the day; read first at start-up, so that a sequencer
    /// finding the end-of-day end of its own day exits at once for the end of day. See pubsub_itc_fw::LastStateFile and
    /// docs/venue/start_and_end_of_day.md, section 4.2, decision 5.
    std::string last_state_file;

    // External WAL subscriber listener (MEP primary and secondary connect here)

    /** @brief Host address on which the external WAL subscriber listener binds. */
    std::string wal_subscriber_listen_host{"127.0.0.1"};

    /** @brief TCP port on which the external WAL subscriber listener binds (7030 primary, 7031 secondary). */
    uint16_t wal_subscriber_listen_port{7030};

    // The listener for operators: TLS only, and a client must present a certificate signed by the operator's certificate
    // authority. An operator halts trading, or lifts a halt, over it (docs/availability/voided_commands.md, section 6.2).

    /** @brief Host address on which the listener for operators binds. `[operator] listen_host`. */
    std::string operator_listen_host{"127.0.0.1"};

    /** @brief TCP port on which the listener for operators binds. `[operator] listen_port`. */
    uint16_t operator_listen_port{0};

    /** @brief This sequencer's certificate on the listener for operators. `[operator] tls_certificate_path`. */
    std::string operator_tls_certificate_path;

    /** @brief The private key of that certificate. `[operator] tls_private_key_path`. */
    std::string operator_tls_private_key_path;

    /**
     * @brief The certificate of the operator's certificate authority. `[operator] tls_ca_path`.
     *
     * A client is accepted only if it presents a certificate this authority signed, so it may not be empty.
     */
    std::string operator_tls_ca_path;

    /** @brief Minimum severity written to the application log file. */
    pubsub_itc_fw::FwLogLevel applog_level{pubsub_itc_fw::FwLogLevel::Info};

    /** @brief Minimum severity written to syslog. */
    pubsub_itc_fw::FwLogLevel syslog_level{pubsub_itc_fw::FwLogLevel::Info};

    // Reactor

    /** @brief Enable CPU core pinning for registered application threads.
     *  Mandatory: must be set explicitly in the TOML configuration file. */
    bool cpu_pinning_enabled;

    /** @brief Exclude CPU 0 from pinning candidates (for machines without isolated cores).
     *  Mandatory: must be set explicitly in the TOML configuration file. */
    bool cpu_pinning_reserve_cpu0;

    /** @brief Path to the shared CPU registry file, and to the flock file that serialises
     *  access to it. Both live under the deployment's run directory so that two
     *  installations on one machine cannot contend for a single registry.
     *  Mandatory whenever cpu_pinning_enabled is true. */
    std::string cpu_registry_shm_path;
    std::string cpu_registry_lock_file;

    /** The machine-wide CPU layout file written by deploy.py, and this
     *  component's key within it (e.g. "sequencer_secondary" -- the instance,
     *  not the binary, since a primary and its secondary are placed separately).
     *  Cores are allocated at deploy time, not negotiated at run time.
     *  Mandatory whenever cpu_pinning_enabled is true. */
    std::string cpu_layout_file;
    std::string cpu_layout_component;

    /** @brief How long to wait between "still disconnected" log warnings during outbound retry. */
    std::chrono::milliseconds connect_retry_warning_interval;

    /** @brief How long the reactor looks for work before sleeping, or zero to sleep at once.
     *
     *  Read from a duration written with its unit, such as "50ms".
     *
     *  Optional, and zero where the file says nothing, which is the behaviour without it.
     *  Setting it uses a whole core whether or not orders arrive, so it belongs only on the
     *  components of the order path and only where the venue is quiet between orders. See
     *  ReactorConfiguration::spin_before_block. */
    std::chrono::microseconds reactor_spin_before_block{0};

    /**
     * @brief Quiet spins between one look for work and the next, while the reactor is looking
     *        for work rather than sleeping on it.
     *
     * Negative means the deployed file did not say, and the framework's own default is used.
     * That is why this is not initialised to the default itself: a second copy of the number
     * here could drift away from ReactorConfiguration::quiet_spins_between_polls without
     * anything failing, and the symptom would be a component quietly polling at a rate nobody
     * chose.
     */
    int32_t reactor_quiet_spins_between_polls{-1};

    // Event queue pool  (ApplicationThread inbound EventMessage queue)

    /** @brief Number of objects in each fixed-size memory pool slab.
     *  Increase if event-queue pool-exhaustion warnings appear in the log. */
    int32_t event_queue_pool_objects_per_slab{64};

    /** @brief Number of event queue pool slabs pre-allocated at startup. */
    int32_t event_queue_pool_initial_slabs{1};

    // Command queue pool  (Reactor ReactorControlCommand outbound queue)

    /** @brief Number of objects in each fixed-size memory pool slab.
     *  Increase if command-queue pool-exhaustion warnings appear in the log. */
    int32_t command_queue_pool_objects_per_slab{64};

    /** @brief Number of command queue pool slabs pre-allocated at startup. */
    int32_t command_queue_pool_initial_slabs{1};

    // Wall clock

    /** @brief Clock used to stamp sequenced_at on outbound NOS and OCR PDUs.
     *  Defaults to SystemWallClock (real UTC wall time). Inject a ReplayClock
     *  to drive timestamps from WAL records during replay. */
    std::shared_ptr<pubsub_itc_fw::WallClock> wall_clock{std::make_shared<pubsub_itc_fw::SystemWallClock>()};

    /**
     * @brief This process's Prometheus scrape endpoint; see docs/operations/metrics.md.
     *
     * Copied into ReactorConfiguration, which is where the Reactor reads it from.
     */
    pubsub_itc_fw::MetricsConfiguration metrics_configuration;

    /**
     * @brief Where to send test events, from the optional [test_events] section; see docs/availability/test_events.md.
     *
     * Only a test writes the section. Without it, no test events are sent and no connection is opened for them.
     */
    pubsub_itc_fw::TestEventsConfiguration test_events;

    /** @brief Bucket bounds, in nanoseconds, for how long committing one record to the log takes.
     *
     *  Every order the venue takes is committed here before it is forwarded, on the reactor
     *  thread, so this is on the order path and a slow commit is a stalled sequencer.
     *
     *  **The bounds must reach into the hundreds of milliseconds.** On 2026-08-31 the thread was
     *  measured blocked in uninterruptible I/O for up to 557 ms at a stretch, which is four
     *  orders of magnitude above the ordinary commit. Bounds chosen for the ordinary case would
     *  put every one of those in the top bucket and report the same percentile whatever the
     *  truth was.
     *
     *  There is deliberately no default, for the reason GatewayMetrics.hpp gives about its own:
     *  a default is the one value nobody revisits, and bounds that do not bracket what is
     *  actually served are worse than no histogram at all. */
    std::vector<double> wal_append_buckets;

    /** @brief Bucket bounds in nanoseconds for order_path_elapsed_nanoseconds, ascending.
     *
     *  Empty when metrics are disabled, in which case nothing registers and it is unused.
     *
     *  **Must match every other component on the order path exactly.** The metric's only use
     *  is the difference between two checkpoints recorded by two different processes, and a
     *  difference between percentiles drawn from histograms with unequal boundaries is not an
     *  approximation of anything. That is why the value comes from a single shared placeholder
     *  expanded into every component's file. See OrderPathMetrics.hpp. */
    std::vector<double> order_path_elapsed_buckets;

    /// Settings in the file that have no effect as the rest of it stands, each with the reason, for the component to log.
    std::vector<std::string> settings_not_used;
};

} // namespaces
