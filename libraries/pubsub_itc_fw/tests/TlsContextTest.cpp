// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file TlsContextTest.cpp
 * @brief Unit tests for TlsContext::create_server and TlsContext::create_client.
 *
 * Covers both success paths and every error branch (bad cert path, bad key
 * path, cert/key mismatch, bad CA path). Certificates are generated in
 * memory with the OpenSSL C API and written to a temporary directory so
 * that no external tooling is required.
 */

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <tuple>

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/TlsContext.hpp>

#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>
namespace pubsub_itc_fw::tests {

namespace {

EVP_PKEY* generate_ec_key() {
    EVP_PKEY_CTX* context = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
    if (context == nullptr) {
        return nullptr;
    }
    if (EVP_PKEY_keygen_init(context) <= 0 || EVP_PKEY_CTX_set_ec_paramgen_curve_nid(context, NID_X9_62_prime256v1) <= 0) {
        EVP_PKEY_CTX_free(context);
        return nullptr;
    }
    EVP_PKEY* key = nullptr;
    EVP_PKEY_keygen(context, &key);
    EVP_PKEY_CTX_free(context);
    return key;
}

void add_basic_constraints(X509* x509, bool is_ca) {
    X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, nullptr, NID_basic_constraints, is_ca ? "critical,CA:TRUE" : "critical,CA:FALSE");
    if (ext != nullptr) {
        X509_add_ext(x509, ext, -1);
        X509_EXTENSION_free(ext);
    }
}

X509* make_self_signed(EVP_PKEY* key, const char* cn) {
    X509* x = X509_new();
    if (x == nullptr) {
        return nullptr;
    }
    X509_set_version(x, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x), 1);
    X509_gmtime_adj(X509_get_notBefore(x), 0);
    X509_gmtime_adj(X509_get_notAfter(x), 86'400L);
    X509_set_pubkey(x, key);
    X509_NAME* n = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(n, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(cn), -1, -1, 0);
    X509_set_issuer_name(x, n);
    add_basic_constraints(x, true);
    if (X509_sign(x, key, EVP_sha256()) <= 0) {
        X509_free(x);
        return nullptr;
    }
    return x;
}

X509* make_signed(EVP_PKEY* subject_key, const char* cn, X509* ca_cert, EVP_PKEY* ca_key) {
    X509* x = X509_new();
    if (x == nullptr) {
        return nullptr;
    }
    X509_set_version(x, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x), 2);
    X509_gmtime_adj(X509_get_notBefore(x), 0);
    X509_gmtime_adj(X509_get_notAfter(x), 86'400L);
    X509_set_pubkey(x, subject_key);
    X509_NAME* n = X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(n, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(cn), -1, -1, 0);
    X509_set_issuer_name(x, X509_get_subject_name(ca_cert));
    add_basic_constraints(x, false);
    if (X509_sign(x, ca_key, EVP_sha256()) <= 0) {
        X509_free(x);
        return nullptr;
    }
    return x;
}

bool write_pem_cert(const std::string& path, X509* cert) {
    FILE* f = std::fopen(path.c_str(), "w");
    if (f == nullptr) {
        return false;
    }
    const int ok = PEM_write_X509(f, cert);
    std::fclose(f);
    return ok == 1;
}

bool write_pem_key(const std::string& path, EVP_PKEY* key) {
    FILE* f = std::fopen(path.c_str(), "w");
    if (f == nullptr) {
        return false;
    }
    const int ok = PEM_write_PrivateKey(f, key, nullptr, nullptr, 0, nullptr, nullptr);
    std::fclose(f);
    return ok == 1;
}

} // namespaces

// Fixture: generates CA, server cert+key, and a spare key (for
// mismatch tests) in a temporary directory.
class TlsContextTest : public ::testing::Test {
  protected:
    void SetUp() override {
        dir_ = pubsub_itc_fw::tests_common::make_scratch_directory("tls_ctx_test");

        EVP_PKEY* ca_key = generate_ec_key();
        X509* ca_cert = (ca_key != nullptr) ? make_self_signed(ca_key, "Test CA") : nullptr;

        EVP_PKEY* server_key = generate_ec_key();
        X509* server_cert = ((server_key != nullptr) && (ca_cert != nullptr)) ? make_signed(server_key, "Test Server", ca_cert, ca_key) : nullptr;

        EVP_PKEY* other_key = generate_ec_key();

        bool ok = (ca_cert != nullptr) && (server_cert != nullptr) && (other_key != nullptr);
        if (ok) {
            ca_cert_path_ = dir_ + "/ca.crt";
            server_cert_path_ = dir_ + "/server.crt";
            server_key_path_ = dir_ + "/server.key";
            other_key_path_ = dir_ + "/other.key";

            ok = write_pem_cert(ca_cert_path_, ca_cert) && write_pem_cert(server_cert_path_, server_cert) && write_pem_key(server_key_path_, server_key) &&
                 write_pem_key(other_key_path_, other_key);
        }

        if (ca_cert != nullptr) {
            X509_free(ca_cert);
        }
        if (server_cert != nullptr) {
            X509_free(server_cert);
        }
        if (ca_key != nullptr) {
            EVP_PKEY_free(ca_key);
        }
        if (server_key != nullptr) {
            EVP_PKEY_free(server_key);
        }
        if (other_key != nullptr) {
            EVP_PKEY_free(other_key);
        }

        ASSERT_TRUE(ok) << "Certificate generation failed";
        valid_ = ok;
    }

    void TearDown() override {
        std::filesystem::remove_all(dir_);
    }

    std::string dir_;
    std::string ca_cert_path_;
    std::string server_cert_path_;
    std::string server_key_path_;
    std::string other_key_path_;
    bool valid_{false};
};

// create_server: success paths

TEST_F(TlsContextTest, CreateServerSuccessNoCA) {
    auto [context, error] =
        TlsContext::create_server(server_cert_path_, server_key_path_, "", ClientCertificateFlag{ClientCertificateFlag::ClientCertificateOptional});
    EXPECT_NE(context, nullptr);
    EXPECT_TRUE(error.empty()) << "Unexpected error: " << error;
    EXPECT_NE(context->get(), nullptr);
}

TEST_F(TlsContextTest, CreateServerSuccessWithCANoClientCert) {
    auto [context, error] =
        TlsContext::create_server(server_cert_path_, server_key_path_, ca_cert_path_, ClientCertificateFlag{ClientCertificateFlag::ClientCertificateOptional});
    EXPECT_NE(context, nullptr);
    EXPECT_TRUE(error.empty()) << "Unexpected error: " << error;
}

TEST_F(TlsContextTest, CreateServerSuccessWithCARequireClientCert) {
    auto [context, error] =
        TlsContext::create_server(server_cert_path_, server_key_path_, ca_cert_path_, ClientCertificateFlag{ClientCertificateFlag::ClientCertificateRequired});
    EXPECT_NE(context, nullptr);
    EXPECT_TRUE(error.empty()) << "Unexpected error: " << error;
}

// create_server: error paths

TEST_F(TlsContextTest, CreateServerBadCertPath) {
    auto [context, error] =
        TlsContext::create_server("/nonexistent/cert.pem", server_key_path_, "", ClientCertificateFlag{ClientCertificateFlag::ClientCertificateOptional});
    EXPECT_EQ(context, nullptr);
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("failed to load certificate"), std::string::npos);
}

TEST_F(TlsContextTest, CreateServerBadKeyPath) {
    auto [context, error] =
        TlsContext::create_server(server_cert_path_, "/nonexistent/key.pem", "", ClientCertificateFlag{ClientCertificateFlag::ClientCertificateOptional});
    EXPECT_EQ(context, nullptr);
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("failed to load private key"), std::string::npos);
}

TEST_F(TlsContextTest, CreateServerMismatchedKey) {
    auto [context, error] =
        TlsContext::create_server(server_cert_path_, other_key_path_, "", ClientCertificateFlag{ClientCertificateFlag::ClientCertificateOptional});
    EXPECT_EQ(context, nullptr);
    EXPECT_FALSE(error.empty());
    // OpenSSL may detect the mismatch either at key-load time or at the
    // explicit check_private_key call, so we just assert that a failure occurred.
}

TEST_F(TlsContextTest, CreateServerBadCAPath) {
    auto [context, error] = TlsContext::create_server(server_cert_path_, server_key_path_, "/nonexistent/ca.pem",
                                                      ClientCertificateFlag{ClientCertificateFlag::ClientCertificateOptional});
    EXPECT_EQ(context, nullptr);
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("failed to load CA"), std::string::npos);
}

// create_client: success paths

TEST_F(TlsContextTest, CreateClientSuccessNoCerts) {
    auto [context, error] = TlsContext::create_client("", "", "");
    EXPECT_NE(context, nullptr);
    EXPECT_TRUE(error.empty()) << "Unexpected error: " << error;
    EXPECT_NE(context->get(), nullptr);
}

TEST_F(TlsContextTest, CreateClientSuccessWithCA) {
    auto [context, error] = TlsContext::create_client(ca_cert_path_, "", "");
    EXPECT_NE(context, nullptr);
    EXPECT_TRUE(error.empty()) << "Unexpected error: " << error;
}

TEST_F(TlsContextTest, CreateClientSuccessWithCAAndClientCert) {
    auto [context, error] = TlsContext::create_client(ca_cert_path_, server_cert_path_, server_key_path_);
    EXPECT_NE(context, nullptr);
    EXPECT_TRUE(error.empty()) << "Unexpected error: " << error;
}

// create_client: error paths

TEST_F(TlsContextTest, CreateClientBadCAPath) {
    auto [context, error] = TlsContext::create_client("/nonexistent/ca.pem", "", "");
    EXPECT_EQ(context, nullptr);
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("failed to load CA"), std::string::npos);
}

TEST_F(TlsContextTest, CreateClientBadCertPath) {
    auto [context, error] = TlsContext::create_client(ca_cert_path_, "/nonexistent/cert.pem", server_key_path_);
    EXPECT_EQ(context, nullptr);
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("failed to load certificate"), std::string::npos);
}

TEST_F(TlsContextTest, CreateClientBadKeyPath) {
    auto [context, error] = TlsContext::create_client(ca_cert_path_, server_cert_path_, "/nonexistent/key.pem");
    EXPECT_EQ(context, nullptr);
    EXPECT_FALSE(error.empty());
    EXPECT_NE(error.find("failed to load private key"), std::string::npos);
}

TEST_F(TlsContextTest, CreateClientMismatchedKey) {
    auto [context, error] = TlsContext::create_client(ca_cert_path_, server_cert_path_, other_key_path_);
    EXPECT_EQ(context, nullptr);
    EXPECT_FALSE(error.empty());
}

} // namespaces
