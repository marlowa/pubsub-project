// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <curl/curl.h>
#include <curl/easy.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include <fmt/format.h>

#include <external_messaging/SchemaRegistryClient.hpp>

#include <external_messaging/CurlDeleter.hpp>
#include <external_messaging/SchemaRegistryAnswer.hpp>
#include <external_messaging/SchemaRegistryConfiguration.hpp>

namespace external_messaging {

namespace {

// Far more than any schema needs. An address that answers with more is not a schema registry.
constexpr size_t largest_answer = 4 * 1024 * 1024;

// libcurl calls this with each part of the answer. Returning fewer bytes than it was given makes libcurl give up the request.
size_t append_to_answer(char* data, size_t element_size, size_t element_count, void* answer_text) {
    auto& text = *static_cast<std::string*>(answer_text);
    const size_t size = element_size * element_count;
    if (text.size() + size > largest_answer) {
        return 0;
    }
    text.append(data, size);
    return size;
}

std::string describe_refusal(long status) { // NOLINT(google-runtime-int): the type libcurl gives an HTTP status.
    if (status == 401) {
        return "the registry does not accept the user name and password (HTTP status 401)";
    }
    if (status == 403) {
        return "the registry does not let this user read schemas (HTTP status 403)";
    }
    return fmt::format("the registry answered with HTTP status {}", status);
}

} // un-named namespace

SchemaRegistryClient::~SchemaRegistryClient() {
    curl_global_cleanup();
}

SchemaRegistryClient::SchemaRegistryClient(SchemaRegistryConfiguration configuration) : configuration_(std::move(configuration)) {
    // Counted by libcurl, so it does not matter that librdkafka does the same. A failure shows itself as a failure to make a handle.
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

SchemaRegistryAnswer SchemaRegistryClient::fetch_schema(int32_t registry_id, std::chrono::milliseconds time_limit) const {
    const std::unique_ptr<CURL, CurlDeleter> handle(curl_easy_init());
    if (handle == nullptr) {
        return {SchemaRegistryAnswer::Kind::NoAnswer, "libcurl could not be started"};
    }
    const std::string url = fmt::format("{}/schemas/ids/{}/schema", configuration_.url, registry_id);
    std::string text;
    std::array<char, CURL_ERROR_SIZE> problem{};
    CURL* const curl = handle.get();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, problem.data());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &append_to_answer);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &text);
    // libcurl takes a limit of 0 to mean no limit. The cast is to the type it requires.
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(std::max<int64_t>(time_limit.count(), 1))); // NOLINT(google-runtime-int)
    // Without this, libcurl may use SIGALRM for its time limits.
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    // 2 means that the certificate must name the host.
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_CAINFO, configuration_.trusted_certificates_file.c_str());
    // Otherwise the authorities the operating system trusts would be trusted as well.
    curl_easy_setopt(curl, CURLOPT_CAPATH, nullptr);
    curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BASIC);
    curl_easy_setopt(curl, CURLOPT_USERNAME, configuration_.username.c_str());
    curl_easy_setopt(curl, CURLOPT_PASSWORD, configuration_.password.c_str());
    // An empty name stops libcurl using a proxy that an environment variable names.
    curl_easy_setopt(curl, CURLOPT_PROXY, "");

    const CURLcode result = curl_easy_perform(curl);
    if (result != CURLE_OK) {
        return {SchemaRegistryAnswer::Kind::NoAnswer, problem.front() != '\0' ? problem.data() : curl_easy_strerror(result)};
    }
    long status = 0; // NOLINT(google-runtime-int): the type libcurl requires.
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    if (status == 200) {
        return {SchemaRegistryAnswer::Kind::Schema, std::move(text)};
    }
    if (status == 404) {
        return {SchemaRegistryAnswer::Kind::NoSuchSchema, fmt::format("it holds no schema with number {}", registry_id)};
    }
    return {SchemaRegistryAnswer::Kind::NoAnswer, describe_refusal(status)};
}

} // namespaces
