#pragma once

#include <string>

namespace junction::test {

/// Certificates for TLS tests, written as PEM files: a certificate authority, a server
/// certificate it signed for `localhost` and 127.0.0.1, a client certificate it signed, and a
/// second authority that signed nothing here.
struct TestPki {
    std::string ca_file;
    std::string server_certificate;
    std::string server_key;
    std::string client_certificate;
    std::string client_key;
    std::string other_ca_file;
};

/// Makes a fresh TestPki in @p directory, which is created when missing.
TestPki make_test_pki(const std::string& directory);

}  // namespace junction::test
