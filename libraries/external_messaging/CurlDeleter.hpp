#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <curl/curl.h>

namespace external_messaging {

/// Frees what libcurl's functions return, for use with std::unique_ptr.
struct CurlDeleter {
    void operator()(CURL* handle) const {
        curl_easy_cleanup(handle);
    }
};

} // namespaces
