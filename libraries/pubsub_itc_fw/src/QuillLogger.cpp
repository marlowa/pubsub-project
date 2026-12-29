// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <csignal>
#include <cstdint>

#include <cstddef>
#include <cstdio>
#include <exception>
#include <fstream>
#include <ios>
#include <memory>
#include <mutex>
// NOLINTNEXTLINE(hicpp-deprecated-headers,modernize-deprecated-headers) -- for POSIX's pthread_sigmask and signal sets, which <csignal> does not declare
#include <signal.h>
#include <string>
#include <string_view>
#include <utility> // for std::move and std::pair
#include <vector>

#include <fmt/base.h>
#include <quill/Backend.h>
#include <quill/Frontend.h>
#include <quill/Logger.h>
#include <quill/backend/BackendOptions.h>
#include <quill/core/Common.h>
#include <quill/core/LogLevel.h>
#include <quill/core/PatternFormatterOptions.h>
#include <quill/sinks/ConsoleSink.h>
#include <quill/sinks/FileSink.h>
#include <quill/sinks/RotatingFileSink.h>
#include <quill/sinks/RotatingSink.h>
#include <quill/sinks/Sink.h>
#include <quill/sinks/StreamSink.h>
// LOG_USER and LOG_PID come from <syslog.h>, which SyslogSink.h includes. <syslog.h> must not be included above this
// line: its LOG_DEBUG and LOG_INFO share their names with quill's logging macros from LogMacros.h, and SyslogSink.h
// relies on <syslog.h>, read here for the first time, to define them again as syslog's levels.
#include <quill/sinks/SyslogSink.h>

#include <pubsub_itc_fw/ExclusiveUse.hpp>
#include <pubsub_itc_fw/FileOpenMode.hpp>
#include <pubsub_itc_fw/FileSystemUtils.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggerUtils.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/QuillLoggerFrontendOptions.hpp>
#include <pubsub_itc_fw/RollingLogfileConfiguration.hpp>

/*
 * Quill starts its backend thread when the first logger is constructed, before
 * the component CPU layout is loaded. Applying the process affinity later does
 * not change this existing thread, so apply_background_affinity() assigns the
 * backend's affinity from the generated layout. It pins the backend to its
 * allocated background CPU when one is present, otherwise to the background
 * CPU set. The Reactor does not pin the backend.
 */

namespace {

// Type alias so all create_or_get_sink / create_or_get_logger calls below use
// QuillLoggerFrontendOptions (32 MiB initial SPSC queue) rather than Quill's default
// FrontendOptions (128 KiB). See QuillLoggerFrontendOptions.hpp for the rationale.
using PubsubFrontend = quill::FrontendImpl<pubsub_itc_fw::QuillLoggerFrontendOptions>;

constexpr const char* log_pattern = "%(time) [%(thread_id)] %(thread_name:<24) %(short_source_location:<28) %(log_level:<10) %(logger:<16) %(message)";
constexpr const char* time_format = "%Y-%m-%d %H:%M:%S.%Qns";

// std::call_once needs a flag it can change. It starts the Quill back end once in the process.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::once_flag backend_started;

void ensure_backend_started() {
    std::call_once(backend_started, []() { quill::Backend::start(quill::BackendOptions{}); });
}

quill::PatternFormatterOptions make_pattern_formatter_options() {
    quill::PatternFormatterOptions options;
    options.format_pattern = log_pattern;
    options.timestamp_pattern = time_format;
    options.timestamp_timezone = quill::Timezone::LocalTime;
    return options;
}

/*
 * CallbackSink -- a Quill sink that forwards each fully formatted log record
 * to a user-supplied callback.  Used in unit-test mode so that tests can
 * assert on the contents of logged records without touching the filesystem
 * or syslog.
 */
class CallbackSink : public quill::Sink {
  public:
    explicit CallbackSink(pubsub_itc_fw::QuillLogger::LogCallback callback) : callback_(std::move(callback)) {}

    void write_log(const quill::MacroMetadata* /*metadata*/, uint64_t /*log_timestamp*/, std::string_view /*thread_id*/, std::string_view /*thread_name*/,
                   const std::string& /*process_id*/, std::string_view /*logger_name*/, quill::LogLevel /*log_level*/,
                   std::string_view /*log_level_description*/, std::string_view /*log_level_short_code*/,
                   const std::vector<std::pair<std::string, std::string>>* /*named_args*/, std::string_view /*log_message*/,
                   std::string_view log_statement) override {
        if (callback_ != nullptr) {
            callback_(std::string{log_statement});
        }
    }

    void flush_sink() override {}

  private:
    pubsub_itc_fw::QuillLogger::LogCallback callback_;
};

} // namespaces

namespace pubsub_itc_fw {

std::atomic<uint64_t> QuillLogger::instance_counter_{0};

std::string QuillLogger::generate_unique_logger_name(const std::string& prefix) {
    const uint64_t id = instance_counter_.fetch_add(1, std::memory_order_relaxed);
    return prefix + "_logger_" + std::to_string(id);
}

std::string QuillLogger::generate_unique_sink_name(const std::string& prefix) {
    const uint64_t id = instance_counter_.fetch_add(1, std::memory_order_relaxed);
    return prefix + "_sink_" + std::to_string(id);
}

void QuillLogger::block_signals_before_construction() {
    sigset_t mask;
    ::sigemptyset(&mask);
    ::sigaddset(&mask, SIGTERM);
    ::sigaddset(&mask, SIGINT);
    ::pthread_sigmask(SIG_BLOCK, &mask, nullptr);
}

std::string QuillLogger::ensure_log_file_writable(const std::string& file_path) {
    // Extract the parent directory from the file path.
    const size_t last_slash = file_path.rfind('/');
    if (last_slash != std::string::npos && last_slash > 0) {
        const std::string parent_dir = file_path.substr(0, last_slash);
        const std::string dir_error = FileSystemUtils::make_directories(parent_dir);
        if (!dir_error.empty()) {
            return "QuillLogger::ensure_log_file_writable: " + dir_error;
        }
    }

    // Attempt to open the file for writing to verify it is accessible.
    std::ofstream test_file(file_path, std::ios::app);
    if (!test_file.is_open()) {
        return "QuillLogger::ensure_log_file_writable: cannot open '" + file_path + "' for writing";
    }

    // Held only for this check. The logger takes it for as long as it lasts.
    try {
        const ExclusiveUse check(file_path);
    } catch (const PubSubItcException& in_use) {
        return in_use.what();
    }

    return "";
}

QuillLogger::~QuillLogger() {
    // flush_log() never returns if the backend thread is not running; see the header.
    if (callback_sink_ != nullptr && quill::Backend::is_running()) {
        // A destructor must not let an exception out, and must not use the logger.
        try {
            flush();
        } catch (const std::exception& error) {
            fmt::print(stderr, "QuillLogger: the log could not be flushed as the logger is destroyed: {}\n", error.what());
        }
    }
}

QuillLogger::QuillLogger(const std::string& file_path, FileOpenMode file_mode, FwLogLevel applog_level, FwLogLevel syslog_level,
                         const RollingLogfileConfiguration& rolling_logfile_configuration)
    : applog_level_{applog_level}
    , syslog_level_{syslog_level}
    , m_rolling_logfile_configuration(rolling_logfile_configuration)
    , exclusive_use_(std::make_unique<ExclusiveUse>(file_path)) {
    ensure_backend_started();

    quill::FileSinkConfig file_config;
    file_config.set_open_mode(file_mode == FileOpenMode(FileOpenMode::Append) ? 'a' : 'w');
    if (m_rolling_logfile_configuration.mode == RollingLogfileConfiguration::Mode::Size) {
        applog_sink_ = PubsubFrontend::create_or_get_sink<quill::RotatingFileSink>(file_path, [file_mode, this]() {
            quill::RotatingFileSinkConfig configuration;
            configuration.set_open_mode(file_mode == FileOpenMode(FileOpenMode::Append) ? 'a' : 'w');
            configuration.set_rotation_max_file_size(m_rolling_logfile_configuration.max_file_size);
            configuration.set_max_backup_files(m_rolling_logfile_configuration.max_backup_files);
            return configuration;
        }());
    } else if (m_rolling_logfile_configuration.mode == RollingLogfileConfiguration::Mode::Daily) {
        applog_sink_ = PubsubFrontend::create_or_get_sink<quill::RotatingFileSink>(file_path, [file_mode, this]() {
            quill::RotatingFileSinkConfig configuration;
            configuration.set_open_mode(file_mode == FileOpenMode(FileOpenMode::Append) ? 'a' : 'w');
            configuration.set_rotation_time_daily(m_rolling_logfile_configuration.rotation_time);
            configuration.set_max_backup_files(m_rolling_logfile_configuration.max_backup_files);
            return configuration;
        }());
    } else {
        applog_sink_ = PubsubFrontend::create_or_get_sink<quill::FileSink>(file_path, file_config, quill::FileEventNotifier{});
    }

    const quill::PatternFormatterOptions formatter_options = make_pattern_formatter_options();

    quill::SyslogSinkConfig syslog_config;
    syslog_config.set_identifier("pubsub_app");
    syslog_config.set_facility(LOG_USER);
    syslog_config.set_options(LOG_PID);
    syslog_config.set_format_message(false);
    syslog_sink_ = PubsubFrontend::create_or_get_sink<quill::SyslogSink>(generate_unique_sink_name("syslog"), syslog_config);

    applog_sink_->set_log_level_filter(LoggerUtils::to_quill_log_level(applog_level));
    syslog_sink_->set_log_level_filter(LoggerUtils::to_quill_log_level(syslog_level));

    const quill::LogLevel gate = applog_level <= syslog_level ? LoggerUtils::to_quill_log_level(applog_level) : LoggerUtils::to_quill_log_level(syslog_level);

    quill_logger_ = PubsubFrontend::create_or_get_logger(generate_unique_logger_name("quillLog"), {applog_sink_, syslog_sink_}, formatter_options);
    quill_logger_->set_log_level(gate);
}

QuillLogger::QuillLogger(FwLogLevel applog_level, LogCallback callback) : applog_level_{applog_level}, syslog_level_{applog_level} {
    ensure_backend_started();

    applog_sink_ = PubsubFrontend::create_or_get_sink<quill::ConsoleSink>(generate_unique_sink_name("console"));
    applog_sink_->set_log_level_filter(LoggerUtils::to_quill_log_level(applog_level));

    std::vector<std::shared_ptr<quill::Sink>> sinks{applog_sink_};

    if (callback != nullptr) {
        auto callback_sink = PubsubFrontend::create_or_get_sink<CallbackSink>(generate_unique_sink_name("callback"), std::move(callback));
        callback_sink->set_log_level_filter(LoggerUtils::to_quill_log_level(applog_level));
        callback_sink_ = callback_sink;
        sinks.push_back(std::move(callback_sink));
    }

    quill_logger_ = PubsubFrontend::create_or_get_logger(generate_unique_logger_name("pubsub_test"), sinks, make_pattern_formatter_options());
    quill_logger_->set_log_level(LoggerUtils::to_quill_log_level(applog_level));
}

void QuillLogger::set_log_level(FwLogLevel level) {
    applog_level_ = level;
    if (applog_sink_ != nullptr) {
        applog_sink_->set_log_level_filter(LoggerUtils::to_quill_log_level(level));
    }
    if (callback_sink_ != nullptr) {
        callback_sink_->set_log_level_filter(LoggerUtils::to_quill_log_level(level));
    }
    if (quill_logger_ != nullptr) {
        // Recompute the gate as the minimum of applog and syslog thresholds.
        const quill::LogLevel gate =
            applog_level_ <= syslog_level_ ? LoggerUtils::to_quill_log_level(applog_level_) : LoggerUtils::to_quill_log_level(syslog_level_);
        quill_logger_->set_log_level(gate);
    }
}

void QuillLogger::flush() {
    if (quill_logger_ != nullptr) {
        quill_logger_->flush_log();
    }
}

void QuillLogger::set_syslog_level(FwLogLevel level) {
    syslog_level_ = level;
    if (syslog_sink_ != nullptr) {
        syslog_sink_->set_log_level_filter(LoggerUtils::to_quill_log_level(level));
    }
    if (quill_logger_ != nullptr) {
        // Recompute the gate as the minimum of applog and syslog thresholds.
        const quill::LogLevel gate =
            applog_level_ <= syslog_level_ ? LoggerUtils::to_quill_log_level(applog_level_) : LoggerUtils::to_quill_log_level(syslog_level_);
        quill_logger_->set_log_level(gate);
    }
}

} // namespaces
