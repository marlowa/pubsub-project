#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/MetricsConfiguration.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>

namespace pubsub_itc_fw {

/** @ingroup reactor_subsystem */

/**
 * @brief Configuration data for the Reactor.
 *
 * This struct holds settings that control the core behaviour of the Reactor:
 * the epoll event loop, thread and socket inactivity timeouts, the command
 * queue and its allocator, TCP connect timeout, and inbound PDU slab sizing.
 *
 * HA topology (primary/secondary addresses, heartbeat intervals, instance IDs)
 * is held separately by each application. The Reactor has no knowledge of HA
 * concerns.
 */
struct ReactorConfiguration {
    ReactorConfiguration() {
        // Set defaults appropriate for the reactor's internal command queue.
        command_queue_configuration_.low_watermark = 2;
        command_queue_configuration_.high_watermark = 64;
        command_allocator_configuration_.objects_per_pool = 64;
        command_allocator_configuration_.initial_pools = 1;

        // The CPU pinning fields have safe defaults where they are declared.
        //
        // In production the TOML loader always overrides them via
        // get_required_except(), which enforces that every application
        // explicitly sets them. The defaults matter to code that constructs a
        // ReactorConfiguration directly (unit tests, benchmarks), which would
        // otherwise read uninitialised booleans.
        // cpu_registry_lock_file is std::string -- default-constructed to "".
        // Reactor::pin_registered_threads() skips pinning when it is empty.
    }

    /**
     * @brief Maximum number of epoll events to process in a single epoll_wait call.
     *
     * Limits the number of events handled per reactor loop iteration. A higher
     * value increases throughput under load but may increase latency for
     * lower-priority events.
     *
     * Default: 64.
     */
    size_t max_events_per_loop{64};

    /**
     * @brief Interval between housekeeping sweeps.
     *
     * Controls how often the reactor checks for inactive threads, idle sockets,
     * timed-out connect attempts, and pending shutdown. A shorter interval
     * reduces detection latency at the cost of slightly more CPU overhead.
     *
     * Default: 1 second.
     */
    std::chrono::milliseconds inactivity_check_interval_{std::chrono::seconds{1}};

    /**
     * @brief Maximum allowed inactivity interval for inter-thread communication.
     *
     * If an ApplicationThread has not processed any ITC messages within this
     * interval it is considered stuck. The reactor logs a warning and may
     * initiate shutdown depending on policy.
     *
     * Default: 60 seconds.
     */
    std::chrono::milliseconds itc_maximum_inactivity_interval_{std::chrono::seconds{60}};

    /**
     * @brief Maximum allowed inactivity interval for sockets.
     *
     * If no data has been received on an inbound connection within this interval
     * the reactor tears it down and delivers ConnectionLost to the application
     * thread.
     *
     * Default: 60 seconds.
     */
    std::chrono::milliseconds socket_maximum_inactivity_interval_{std::chrono::seconds{60}};

    /**
     * This is the maximum time that the reactor expects an ApplicationThread to take to process the init event.
     * If that time is exceeded then the application is deemed to be unresponsive and the reactor shuts down.
     */
    std::chrono::milliseconds init_phase_timeout_{std::chrono::seconds{10}};

    /**
     * @brief Maximum time allowed for a graceful shutdown to complete.
     *
     * After shutdown() is called the reactor waits up to this interval for
     * all ApplicationThreads to reach the Terminated state before forcing
     * them down.
     *
     * Default: 1 second.
     */
    std::chrono::milliseconds shutdown_timeout_{std::chrono::seconds{1}};

    /**
     * @brief Maximum time to wait for a non-blocking TCP connect() to complete.
     *
     * If finish_connect() has not succeeded within this interval after connect()
     * was called, the reactor tears down the connection attempt and delivers a
     * ConnectionFailed event to the requesting ApplicationThread.
     *
     * Default: 5 seconds -- appropriate for LAN connections. Increase for WAN.
     */
    std::chrono::milliseconds connect_timeout{std::chrono::seconds{5}};

    /**
     * @brief Interval between automatic retries of a failed outbound connect attempt.
     *
     * When a non-blocking connect fails (e.g. because the remote process has not
     * started yet), the reactor schedules a retry after this interval rather than
     * delivering ConnectionFailed to the application. Retries continue indefinitely
     * until the connection succeeds.
     *
     * This is a temporary workaround for the TCP rendezvous problem -- components
     * starting at different times need to find each other. The correct long-term
     * solution is WAL-based brokerless pub/sub, where publishers write to the log
     * regardless of subscriber presence and there is no connection to establish.
     * This retry mechanism should be removed when pub/sub replaces direct TCP.
     *
     * Default: 2 seconds.
     */
    std::chrono::milliseconds connect_retry_interval_{std::chrono::seconds{2}};

    /**
     * @brief How long to wait between "still not reconnected" log warnings during retry.
     *
     * After the first connect failure is logged, subsequent retry attempts are silent.
     * Once this interval elapses without a successful reconnect, a single warning is
     * logged showing the total time disconnected, then the timer resets. The cycle
     * repeats until the connection is re-established.
     *
     * Set to zero to disable the periodic reminder (all retries silent after the first).
     *
     * Default: 15 minutes.
     */
    std::chrono::milliseconds connect_retry_warning_interval_{std::chrono::minutes{15}};

    /**
     * @brief How long the reactor keeps looking for work before it sleeps, or zero to sleep at once.
     *
     * A reactor with nothing to do normally sleeps until the kernel wakes it. That is the right
     * thing on a machine doing other work, and it is expensive on one that is not: a core with
     * no thread on it drops to a fraction of its speed, and takes tens of microseconds of
     * continuous work to climb back. A thread that never sleeps never lets that happen, and on
     * this venue that was worth around forty per cent of the order round trip at low rates.
     *
     * The cost is a core. A reactor that keeps looking is using one whether or not any orders
     * arrive, and there are only so many. Set this only for the components on the order path,
     * and only where the venue is expected to be quiet between orders -- if orders arrive faster
     * than about one a millisecond the threads never sleep anyway and this buys nothing.
     *
     * Zero, the default, means sleep immediately, which is the behaviour without this setting.
     */
    std::chrono::microseconds spin_before_block{0};

    /**
     * @brief How many quiet spins to make between two looks at the sockets, while spinning.
     *
     * Looking at the sockets means asking the kernel, which costs on the order of a microsecond
     * and, worse, disturbs whatever shares the physical core: a reactor polling the kernel flat
     * out was measured making its own application thread nearly three times slower. Spinning
     * quietly in between costs about thirty nanoseconds a time and disturbs nothing.
     *
     * That trade is possible because looking often is not what helps. What helps is the core
     * never going idle, and a quiet spin keeps it busy just as well as a system call does. So
     * the loop mostly spins and looks now and then.
     *
     * The default of 64 is roughly two microseconds between looks on a machine where a quiet
     * spin costs thirty nanoseconds, which is the same order as the latency being saved. Raise
     * it to disturb the neighbour less and notice later; lower it for the reverse.
     */
    int32_t quiet_spins_between_polls{64};

    /**
     * @brief The largest message payload, in bytes, that this process sends or receives.
     *
     * One figure for the whole process, so that every part of it agrees on what fits. A PDU
     * whose payload is larger is refused on receipt: the parser reports a protocol error and
     * the reactor closes that connection, leaving every other connection alone. A send whose
     * payload is larger is refused to the code that asked for it (ApplicationThread::send_pdu,
     * send_pdu_payload and send_raw return false and log at Error), and nothing is sent.
     *
     * The three buffers a message passes through are checked against it when the process
     * starts, and the process refuses to start if one is too small: the inbound slab here, and
     * each thread's outbound slab and decode arena (ApplicationThreadConfiguration). See
     * docs/venue/messages_that_cannot_be_decoded.md.
     *
     * Default: 1,048,576 bytes (1 MiB). Raising it from 64 KiB to 1 MiB, with the three
     * buffers at 2 MiB, was measured to cost each process about 2 MB of memory per thread that
     * decodes messages, almost all of it the decode arena, which is written in full at start.
     */
    size_t largest_message_bytes{1024 * 1024};

    /**
     * @brief Size in bytes of each slab used by the reactor's inbound PDU slab allocator.
     *
     * The inbound allocator receives payload bytes directly from the socket into
     * slab-allocated chunks (zero-copy), so a slab must hold the largest payload this
     * process receives. The reactor refuses to start if this is smaller than
     * largest_message_bytes.
     *
     * A slab stays mapped while even one of its chunks is outstanding, so the most memory
     * a slow reader can hold on to rises with this value.
     *
     * Default: 2,097,152 bytes (2 MiB), twice largest_message_bytes, so that a slab holds
     * at least one largest message with room for others beside it.
     */
    size_t inbound_slab_size{2 * 1024 * 1024};

    /**
     * @brief Size in bytes of the SO_SNDBUF socket option applied to each
     * accepted inbound connection socket, and to each outbound connection
     * socket after connect() succeeds. A value of zero means do not set
     * the option (use the OS default).
     *
     * Setting this to a value smaller than the PDU being sent is the
     * reliable way to force partial sends and exercise the continue_send()
     * path in protocol handlers.
     *
     * Default: 0 (OS default, typically ~212 KB on Linux loopback).
     */
    int socket_send_buffer_size{0};

    /**
     * @brief Size in bytes of the SO_RCVBUF socket option applied to each
     * accepted inbound connection socket, and to each outbound connection
     * socket after connect() succeeds. A value of zero means do not set
     * the option (use the OS default).
     *
     * Default: 0 (OS default).
     */
    int socket_receive_buffer_size{0};

    /**
     * @brief The most sends that may wait for one connection while it is still writing an earlier
     * send.
     *
     * When a connection's socket cannot take a send at once, the rest of that send is written when the
     * socket has room, and any further send for the same connection waits in that connection's own
     * queue. Other connections are not held up. A connection whose queue reaches this many sends, or
     * connection_waiting_bytes_maximum bytes, is closed and its application told the connection was
     * lost, because a peer that has stopped reading would otherwise hold memory without limit.
     *
     * The queue takes no memory until a send first has to wait, and gives its memory back when it is
     * empty again. So the limit costs nothing for a connection that keeps up.
     *
     * Default: 65,536 sends.
     */
    size_t connection_waiting_sends_maximum{65'536};

    /**
     * @brief The most bytes the sends waiting for one connection may add up to. See
     * connection_waiting_sends_maximum.
     *
     * The bytes are held in the slab chunks of the application thread that asked for each send, so
     * this also bounds how much of that thread's slab memory one slow peer can hold.
     *
     * Default: 32 MiB.
     */
    size_t connection_waiting_bytes_maximum{32 * 1024 * 1024};

    /**
     * @brief How long the peer of an accepted connection may take nothing while more waits to be written to it, before the
     * connection is closed and its application told it was lost. Zero means that no connection is closed for this.
     *
     * A peer that is slow but still takes something is never closed by this, however slow it is. "Taken" is judged from the
     * operating system's count of the bytes the peer's machine has not acknowledged. It is looked at once every
     * inactivity_check_interval_, and only for connections with something waiting. A listener registered with
     * IdleTimeoutFlag::BypassIdleTimeout is left alone, because its peers are the application's own processes.
     */
    std::chrono::milliseconds peer_taking_nothing_maximum{0};

    /**
     * @brief Queue configuration for the reactor's internal command queue.
     *
     * ApplicationThreads enqueue ReactorControlCommands here. The defaults
     * set in the constructor are appropriate for normal operation.
     */
    QueueConfiguration command_queue_configuration_;

    /**
     * @brief Allocator configuration for the reactor's internal command queue.
     *
     * The defaults set in the constructor are appropriate for normal operation.
     */
    AllocatorConfiguration command_allocator_configuration_;

    // CPU pinning

    /**
     * @brief Take part in the machine's declared CPU layout.
     *
     * When true the process masks itself to the background tier at start-up and
     * the Reactor then promotes its reactor thread and registered
     * ApplicationThreads onto whatever dedicated cores the layout allocated it.
     *
     * It should be true for **every** component on a machine that has a layout,
     * not only those expecting dedicated cores. A component that pins nothing
     * still needs the background mask, because without one it is free to be
     * scheduled onto the cores other components depend on -- and a process that
     * quietly contaminates a hot-path core is exactly the fault this design
     * exists to remove. Such a component simply finds itself unadmitted in the
     * layout and stays in the background tier.
     *
     * Mandatory: must be explicitly set from the application's TOML configuration.
     */
    bool cpu_pinning_enabled{false};

    /**
     * @brief Exclude CPU 0 from the set of pinning candidates.
     *
     * CPU 0 is typically used by the OS for interrupt handling and housekeeping.
     * Set to true on machines where CPU 0 is not isolated (OS/interrupt use);
     * set to false on machines with properly isolated cores.
     *
     * Mandatory: must be explicitly set from the application's TOML configuration.
     */
    bool cpu_pinning_reserve_cpu0{false};

    /**
     * @brief Path to the shared registry file used for cross-process coordination.
     *
     * All cooperating processes on the same machine must use the same path, and
     * it belongs inside the deployment's own run directory rather than in a
     * machine-wide location such as /dev/shm: two installations on one machine
     * must not contend for a single registry, and staleness is dealt with by the
     * deployment tooling clearing the file, not by waiting for a reboot.
     *
     * Mandatory whenever cpu_pinning_enabled is true; there is deliberately no
     * default. Reactor::initialize() fails if pinning is enabled and this is empty.
     */
    std::string cpu_registry_shm_path;

    /**
     * @brief Path to the flock file used to serialise registry access.
     *
     * Same rules as cpu_registry_shm_path: all cooperating processes on the
     * machine share one path, it lives in the deployment's run directory, and it
     * is mandatory whenever cpu_pinning_enabled is true.
     */
    std::string cpu_registry_lock_file;

    /**
     * @brief Path to the machine-wide CPU layout file generated by deploy.py.
     *
     * Cores are allocated at deploy time rather than negotiated at run time, so
     * this file is the authority on which cores this process may use. One file
     * per machine, in the deployment's run directory, read by every component.
     *
     * Mandatory whenever cpu_pinning_enabled is true.
     */
    std::string cpu_layout_file;

    /**
     * @brief This component's key in the environment TOML, e.g. "sequencer_secondary".
     *
     * Identifies which entry of the layout file belongs to this process. It has
     * to be the instance name rather than the binary name, because a primary and
     * its secondary run the same binary and are ranked and placed separately.
     * deploy.py expands it into each component's configuration when it expands
     * the templates, so it is not hand-maintained.
     *
     * Mandatory whenever cpu_pinning_enabled is true.
     */
    std::string cpu_layout_component;

    /**
     * @brief The name the thread running this reactor is given when run() starts, as `top -H`, `ps -L` and
     *        `scripts/cpu_affinity_report.py` show it.
     *
     * Each program sets its own, such as `seqReactor` for the sequencer, so that its reactor thread can be told from
     * every other program's where the threads of several processes are listed together. A program that sets nothing
     * gets `Reactor`.
     *
     * The reactor usually runs on the program's main thread, and Linux shows the main thread's name as the name of the
     * whole process. So this is also the name `top`, `ps`, `pidof` and `pkill` show and match for the process; to find
     * a process by the program it runs, match its command line with `pgrep -f` or `pkill -f`.
     *
     * Linux keeps at most 15 characters of a thread's name and run() cuts a longer one to that length, which is why the
     * programs' names are abbreviated.
     */
    std::string thread_name{"Reactor"};

    /**
     * @brief This process's Prometheus scrape endpoint.
     *
     * Held here because the Reactor owns the endpoint: it is the only object with a
     * lifetime long enough for the metric handles it hands out, and it is what sequences
     * the start of the listener after the CPU layout has been applied.
     *
     * Disabled until a component's loader sets it from the required [metrics] section, so
     * that a test that builds a ReactorConfiguration directly gets no listener and no
     * collection rather than an accidental open port.
     */
    MetricsConfiguration metrics_configuration;
};

} // namespaces
