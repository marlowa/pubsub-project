// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <scram_crypto/ScramCrypto.hpp>

#include <ScramClientProof.hpp>

namespace fix_common {

namespace {

const std::vector<uint8_t> salt{0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};
const std::vector<uint8_t> client_nonce{0x10, 0x11, 0x12, 0x13};
const std::vector<uint8_t> server_nonce{0x20, 0x21, 0x22, 0x23};
constexpr int32_t iterations = 4096;

// Whether the authentication service, holding only @p credential, accepts @p proof: the check it makes, from the
// stored key alone, without the password.
bool service_accepts(const scram_crypto::ScramCredential& credential, const std::string& comp_id, const std::vector<uint8_t>& proof) {
    const std::vector<uint8_t> auth_message =
        scram_crypto::compute_auth_message(comp_id, client_nonce, server_nonce, credential.salt.data(), credential.salt.size(), credential.iterations);
    const std::vector<uint8_t> client_signature =
        scram_crypto::hmac_sha256(credential.stored_key.data(), credential.stored_key.size(), auth_message.data(), auth_message.size());
    if (proof.size() != client_signature.size()) {
        return false;
    }
    std::vector<uint8_t> client_key(proof.size());
    for (size_t index = 0; index < proof.size(); ++index) {
        client_key[index] = proof[index] ^ client_signature[index];
    }
    return scram_crypto::sha256(client_key.data(), client_key.size()) == credential.stored_key;
}

// The signature the service sends back, from its stored server key.
std::vector<uint8_t> service_signature(const scram_crypto::ScramCredential& credential, const std::string& comp_id) {
    const std::vector<uint8_t> auth_message =
        scram_crypto::compute_auth_message(comp_id, client_nonce, server_nonce, credential.salt.data(), credential.salt.size(), credential.iterations);
    return scram_crypto::hmac_sha256(credential.server_key.data(), credential.server_key.size(), auth_message.data(), auth_message.size());
}

} // namespaces

// The proof made from the right password is accepted by the service's check, and the signature expected is the one
// the service sends.
TEST(ScramClientProofTest, TheRightPasswordGivesAProofTheServiceAcceptsAndExpectsItsSignature) {
    const scram_crypto::ScramCredential credential = scram_crypto::make_scram_credential("secret", salt.data(), salt.size(), iterations);
    const ScramClientProof derived = compute_scram_client_proof("FIRMA-DC", "secret", client_nonce, server_nonce, salt.data(), salt.size(), iterations);

    EXPECT_TRUE(service_accepts(credential, "FIRMA-DC", derived.client_proof));
    EXPECT_EQ(derived.expected_server_signature, service_signature(credential, "FIRMA-DC"));
}

// A wrong password gives a proof the service refuses.
TEST(ScramClientProofTest, AWrongPasswordGivesAProofTheServiceRefuses) {
    const scram_crypto::ScramCredential credential = scram_crypto::make_scram_credential("secret", salt.data(), salt.size(), iterations);
    const ScramClientProof derived = compute_scram_client_proof("FIRMA-DC", "guess", client_nonce, server_nonce, salt.data(), salt.size(), iterations);

    EXPECT_FALSE(service_accepts(credential, "FIRMA-DC", derived.client_proof));
    EXPECT_NE(derived.expected_server_signature, service_signature(credential, "FIRMA-DC"));
}

// The proof is bound to the comp id: the same password under another comp id is refused.
TEST(ScramClientProofTest, TheProofIsBoundToTheCompId) {
    const scram_crypto::ScramCredential credential = scram_crypto::make_scram_credential("secret", salt.data(), salt.size(), iterations);
    const ScramClientProof derived = compute_scram_client_proof("FIRMB-DC", "secret", client_nonce, server_nonce, salt.data(), salt.size(), iterations);

    EXPECT_FALSE(service_accepts(credential, "FIRMA-DC", derived.client_proof));
}

} // namespaces
