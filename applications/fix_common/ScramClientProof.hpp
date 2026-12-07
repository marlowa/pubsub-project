#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <scram_crypto/ScramCrypto.hpp>

namespace fix_common {

/**
 * @brief What the client side of a SCRAM-SHA-256 exchange works out from the authentication service's challenge.
 *
 * A FIX session sends its password in its Logon. The program that accepted the session, the FIX gateway or the drop
 * copy service, then authenticates the comp id with the authentication service on the session's behalf, so that the
 * password never leaves that program: it sends a nonce of its own, receives the service's nonce, salt and iteration
 * count, and answers with a proof that it knows the password. The service answers with its own signature, which the
 * program checks against the one it expects, to be sure it is speaking to the genuine service
 * (docs/venue/authentication_service.md).
 */
struct ScramClientProof {
    /// ClientKey XOR ClientSignature, sent to the service in AuthenticationProof.
    std::vector<uint8_t> client_proof;
    /// The ServerSignature the genuine service sends back in AuthenticationResult.
    std::vector<uint8_t> expected_server_signature;
};

/**
 * @brief Works out the proof to send and the server signature to expect, from the password and the challenge.
 *
 * The caller clears the password as soon as this returns.
 *
 * @param[in] comp_id      The comp id being authenticated.
 * @param[in] password     The password from the session's Logon.
 * @param[in] client_nonce The nonce the caller sent in AuthenticationRequest.
 * @param[in] server_nonce The nonce from the service's AuthenticationChallenge.
 * @param[in] salt         The salt from the challenge.
 * @param[in] salt_size    How many bytes @p salt has.
 * @param[in] iterations   The iteration count from the challenge.
 * @return The proof and the expected server signature.
 * @throws std::runtime_error if an OpenSSL call fails.
 */
[[nodiscard]] inline ScramClientProof compute_scram_client_proof(std::string_view comp_id, std::string_view password, const std::vector<uint8_t>& client_nonce,
                                                                 const std::vector<uint8_t>& server_nonce, const uint8_t* salt, size_t salt_size,
                                                                 int32_t iterations) {
    static const std::string client_key_label = "Client Key";
    static const std::string server_key_label = "Server Key";

    const std::vector<uint8_t> auth_message = scram_crypto::compute_auth_message(comp_id, client_nonce, server_nonce, salt, salt_size, iterations);
    const std::vector<uint8_t> salted_password = scram_crypto::pbkdf2_sha256(password, salt, salt_size, iterations);

    const std::vector<uint8_t> client_key = scram_crypto::hmac_sha256(salted_password.data(), salted_password.size(),
                                                                      reinterpret_cast<const uint8_t*>(client_key_label.data()), client_key_label.size());
    const std::vector<uint8_t> stored_key = scram_crypto::sha256(client_key.data(), client_key.size());
    const std::vector<uint8_t> client_signature = scram_crypto::hmac_sha256(stored_key.data(), stored_key.size(), auth_message.data(), auth_message.size());

    ScramClientProof result;
    result.client_proof.resize(client_key.size());
    for (size_t index = 0; index < client_key.size(); ++index) {
        result.client_proof[index] = client_key[index] ^ client_signature[index];
    }

    const std::vector<uint8_t> server_key = scram_crypto::hmac_sha256(salted_password.data(), salted_password.size(),
                                                                      reinterpret_cast<const uint8_t*>(server_key_label.data()), server_key_label.size());
    result.expected_server_signature = scram_crypto::hmac_sha256(server_key.data(), server_key.size(), auth_message.data(), auth_message.size());
    return result;
}

} // namespaces
