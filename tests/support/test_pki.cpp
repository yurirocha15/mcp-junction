#include "test_pki.hpp"

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cstdio>
#include <filesystem>
#include <memory>
#include <stdexcept>

namespace junction::test {

namespace {

struct KeyDelete {
    void operator()(EVP_PKEY* key) const { EVP_PKEY_free(key); }
};
struct CertDelete {
    void operator()(X509* cert) const { X509_free(cert); }
};
struct NameDelete {
    void operator()(X509_NAME* name) const { X509_NAME_free(name); }
};
using Key = std::unique_ptr<EVP_PKEY, KeyDelete>;
using Cert = std::unique_ptr<X509, CertDelete>;
using Name = std::unique_ptr<X509_NAME, NameDelete>;

void check(bool ok, const char* what) {
    if (!ok) {
        throw std::runtime_error(std::string("test PKI: ") + what);
    }
}

Key make_key() {
    Key key(EVP_EC_gen("P-256"));
    check(key != nullptr, "EVP_EC_gen");
    return key;
}

void add_extension(X509* cert, X509* issuer, int nid, const char* value) {
    X509V3_CTX context;
    X509V3_set_ctx_nodb(&context);
    X509V3_set_ctx(&context, issuer, cert, nullptr, nullptr, 0);
    X509_EXTENSION* extension = X509V3_EXT_conf_nid(nullptr, &context, nid, value);
    check(extension != nullptr, "X509V3_EXT_conf_nid");
    check(X509_add_ext(cert, extension, -1) == 1, "X509_add_ext");
    X509_EXTENSION_free(extension);
}

/// A certificate for @p key named @p common_name, signed by @p issuer_key; self-signed when
/// @p issuer is null.
Cert make_certificate(EVP_PKEY* key, const char* common_name, X509* issuer, EVP_PKEY* issuer_key,
                      long serial, bool authority, const char* usage, const char* names) {
    Cert cert(X509_new());
    check(cert != nullptr, "X509_new");
    check(X509_set_version(cert.get(), 2) == 1, "X509_set_version");
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), serial);
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), 7L * 24 * 3600);
    check(X509_set_pubkey(cert.get(), key) == 1, "X509_set_pubkey");
    // OpenSSL 4 hands out a certificate's subject read-only, so the name is built apart and copied.
    Name name(X509_NAME_new());
    check(name != nullptr, "X509_NAME_new");
    check(
        X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char*>(common_name), -1, -1, 0) == 1,
        "X509_NAME_add_entry_by_txt");
    check(X509_set_subject_name(cert.get(), name.get()) == 1, "X509_set_subject_name");
    X509* signer = issuer == nullptr ? cert.get() : issuer;
    check(X509_set_issuer_name(cert.get(), X509_get_subject_name(signer)) == 1, "X509_set_issuer_name");
    if (authority) {
        add_extension(cert.get(), signer, NID_basic_constraints, "critical,CA:TRUE");
        add_extension(cert.get(), signer, NID_key_usage, "critical,keyCertSign,cRLSign");
    } else {
        add_extension(cert.get(), signer, NID_basic_constraints, "critical,CA:FALSE");
        add_extension(cert.get(), signer, NID_key_usage, "critical,digitalSignature");
        add_extension(cert.get(), signer, NID_ext_key_usage, usage);
        if (names != nullptr) {
            add_extension(cert.get(), signer, NID_subject_alt_name, names);
        }
    }
    add_extension(cert.get(), signer, NID_subject_key_identifier, "hash");
    check(X509_sign(cert.get(), issuer_key == nullptr ? key : issuer_key, EVP_sha256()) > 0,
          "X509_sign");
    return cert;
}

void write_certificate(const std::string& path, X509* cert) {
    FILE* file = std::fopen(path.c_str(), "wb");
    check(file != nullptr, "fopen");
    const int written = PEM_write_X509(file, cert);
    std::fclose(file);
    check(written == 1, "PEM_write_X509");
}

void write_key(const std::string& path, EVP_PKEY* key) {
    FILE* file = std::fopen(path.c_str(), "wb");
    check(file != nullptr, "fopen");
    const int written = PEM_write_PrivateKey(file, key, nullptr, nullptr, 0, nullptr, nullptr);
    std::fclose(file);
    check(written == 1, "PEM_write_PrivateKey");
    std::filesystem::permissions(
        path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
}

}  // namespace

TestPki make_test_pki(const std::string& directory) {
    std::filesystem::create_directories(directory);
    const auto path = [&directory](const char* name) {
        return (std::filesystem::path(directory) / name).string();
    };
    TestPki pki{path("ca.pem"),     path("server.pem"),     path("server-key.pem"),
                path("client.pem"), path("client-key.pem"), path("other-ca.pem")};

    const Key ca_key = make_key();
    const Cert ca =
        make_certificate(ca_key.get(), "junction test CA", nullptr, nullptr, 1, true, nullptr, nullptr);
    const Key server_key = make_key();
    const Cert server = make_certificate(server_key.get(), "localhost", ca.get(), ca_key.get(), 2,
                                         false, "serverAuth", "DNS:localhost,IP:127.0.0.1");
    const Key client_key = make_key();
    const Cert client = make_certificate(client_key.get(), "junction test client", ca.get(),
                                         ca_key.get(), 3, false, "clientAuth", nullptr);
    const Key other_key = make_key();
    const Cert other = make_certificate(other_key.get(), "junction other CA", nullptr, nullptr, 4, true,
                                        nullptr, nullptr);

    write_certificate(pki.ca_file, ca.get());
    write_certificate(pki.server_certificate, server.get());
    write_key(pki.server_key, server_key.get());
    write_certificate(pki.client_certificate, client.get());
    write_key(pki.client_key, client_key.get());
    write_certificate(pki.other_ca_file, other.get());
    return pki;
}

}  // namespace junction::test
